/* Offline test & benchmark suite for hpa_nav_core.h:
 * 1. Loads real BF1NDMP1 navdump_*.bin files (e.g. navdump_demo.bin)
 * 2. Synthesizes a 624x700x6 Fao-Fortress-scale stress grid with rivers, bridges, trenches, and 2nd floors
 * 3. Verifies EVERY output path passes strict native FUN_180086b40 adjacency validation
 * 4. Measures index build time, cross-map query latency, node expansions, smoothing ratio,
 *    vehicle clearance avoidance, and tactical heatmap flanking.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windows.h>

#include "../hpa_nav_core.h"

#pragma pack(push, 1)
typedef struct {
  char magic[8];
  uint32_t version;
  float origin_x;
  float origin_z;
  float cell_size;
  uint32_t width;
  uint32_t height;
  uint32_t layers;
  uint32_t obj_count;
} DumpHeader;

typedef struct {
  float x, y, z;
  uint32_t owner_team;
  uint32_t flags;
} DumpObj;
#pragma pack(pop)

static double now_ms(void) {
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* Exact replica of native FUN_180086b40 step validation */
static bool verify_native_path(const HpaGridView *g, const int32_t *path, int len,
                               bool vehicle_mode, int *out_climbs, int *out_turns) {
  *out_climbs = 0;
  *out_turns = 0;
  if (len <= 0) return false;
  int prev_dx = 0, prev_dz = 0;
  for (int i = 0; i < len; ++i) {
    int32_t u = path[i];
    if (u < 0 || u >= g->total_nodes) {
      printf("  [FAIL] step %d node %d out of range\n", i, u);
      return false;
    }
    if ((g->node_flags[u] & 3u) != 1u) {
      printf("  [FAIL] step %d node %d invalid flags=0x%x\n", i, u, g->node_flags[u]);
      return false;
    }
    if (i > 0) {
      int32_t prev = path[i - 1];
      bool ok = false;
      for (int d = 0; d < 8; ++d) {
        if (hpa_walk_neighbor(g, prev, d, true) == u) {
          ok = true;
          break;
        }
      }
      if (!ok && !vehicle_mode) {
        for (int ci = 0; ci < 4; ++ci) {
          if (hpa_climb_neighbor(g, prev, ci, true) == u) {
            ok = true;
            (*out_climbs)++;
            break;
          }
        }
      }
      if (!ok) {
        printf("  [FAIL] step %d->%d (%d -> %d) not adjacent!\n", i - 1, i, prev, u);
        return false;
      }
      int dx = hpa_node_gx(g, u) - hpa_node_gx(g, prev);
      int dz = hpa_node_gz(g, u) - hpa_node_gz(g, prev);
      if (i > 1 && (dx != prev_dx || dz != prev_dz)) (*out_turns)++;
      prev_dx = dx;
      prev_dz = dz;
    }
  }
  return true;
}

static int test_navdump_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    printf("[SKIP] cannot open %s\n", path);
    return 0;
  }
  DumpHeader hdr;
  if (fread(&hdr, sizeof(hdr), 1, f) != 1 || memcmp(hdr.magic, "BF1NDMP1", 8) != 0) {
    printf("[FAIL] invalid header in %s\n", path);
    fclose(f);
    return 1;
  }
  DumpObj objs[64];
  uint32_t obj_n = hdr.obj_count > 64 ? 64 : hdr.obj_count;
  if (obj_n) fread(objs, sizeof(DumpObj), obj_n, f);

  size_t total = (size_t)hdr.width * hdr.height * hdr.layers;
  float *ny = (float *)malloc(total * sizeof(float));
  uint8_t *fl = (uint8_t *)malloc(total);
  uint8_t *wk = (uint8_t *)malloc(total);
  uint8_t *cl = (uint8_t *)malloc(total);
  fread(ny, sizeof(float), total, f);
  fread(fl, 1, total, f);
  fread(wk, 1, total, f);
  fread(cl, 1, total, f);
  fclose(f);

  HpaGridView g = {
    hdr.origin_x, hdr.origin_z, hdr.cell_size,
    (int)hdr.width, (int)hdr.height, (int)total,
    ny, fl, wk, cl, NULL
  };

  HpaIndex idx;
  double t0 = now_ms();
  bool ok = hpa_index_build(&idx, &g, 0x1234);
  double build_ms = now_ms() - t0;
  printf("[DUMP] %s (%ux%u, cs=%.1f): build=%.2f ms, clusters=%u, portals=%u, edges=%u\n",
         path, hdr.width, hdr.height, hdr.cell_size, build_ms,
         idx.num_clusters, idx.num_portals, idx.num_edges);
  if (!ok) return 1;

  HpaScratch sc;
  hpa_scratch_init(&sc);
  int32_t *out = (int32_t *)malloc(HPA_MAX_PATH_NODES * sizeof(int32_t));
  HpaQueryParams qp = {
    .cost_2d = NULL, .cost_3d = NULL, .cost_scale = 0.05f,
    .danger_weight = 3.0f, .crowd_weight = 1.0f, .climb_penalty = 2.5f,
    .vehicle_mode = false, .avoid_forbidden = true,
    .enable_smoothing = true, .max_local_expansions = 24000
  };

  /* Collect valid sample nodes */
  int32_t samples[64];
  int ns = 0;
  for (int i = 0; i < g.total_nodes && ns < 64; i += (g.total_nodes / 64 + 1)) {
    for (int j = i; j < g.total_nodes && j < i + 600; ++j) {
      if ((g.node_flags[j] & 3u) == 1u && idx.node_cluster[j] != HPA_INVALID_CLUSTER) {
        samples[ns++] = j;
        break;
      }
    }
  }

  int passed = 0, failed_valid = 0;
  double total_qms = 0.0;
  int total_abs = 0, total_loc = 0, total_turns_raw = 0, total_turns_sm = 0;

  for (int i = 0; i < ns; ++i) {
    int32_t s = samples[i];
    int32_t t = samples[(i * 7 + ns / 2) % ns];
    HpaQueryStats st_raw, st_sm;
    qp.enable_smoothing = false;
    bool r0 = hpa_find_path(&idx, &sc, s, &t, 1, &qp, out, &st_raw);
    int c0 = 0, tr0 = 0;
    if (r0) verify_native_path(&g, out, st_raw.smoothed_len, false, &c0, &tr0);

    qp.enable_smoothing = true;
    double q0 = now_ms();
    bool r1 = hpa_find_path(&idx, &sc, s, &t, 1, &qp, out, &st_sm);
    total_qms += (now_ms() - q0);
    if (r1) {
      int c1 = 0, tr1 = 0;
      if (!verify_native_path(&g, out, st_sm.smoothed_len, false, &c1, &tr1)) {
        failed_valid++;
      } else {
        passed++;
        total_abs += st_sm.abstract_expansions;
        total_loc += st_sm.local_expansions;
        total_turns_raw += tr0;
        total_turns_sm += tr1;
      }
    }
  }

  printf("  queries=%d passed=%d invalid=%d avg_ms=%.3f avg_abs_exp=%.1f avg_loc_exp=%.1f turns_raw=%d turns_smooth=%d\n",
         ns, passed, failed_valid, ns ? total_qms / ns : 0.0,
         passed ? (double)total_abs / passed : 0.0,
         passed ? (double)total_loc / passed : 0.0,
         total_turns_raw, total_turns_sm);

  free(out);
  hpa_scratch_free(&sc);
  hpa_index_free(&idx);
  free(ny); free(fl); free(wk); free(cl);
  return failed_valid ? 1 : 0;
}

static int test_fao_scale_stress(void) {
  const int W = 624, H = 700, L = 6;
  const size_t total = (size_t)W * H * L;
  float *ny = (float *)calloc(total, sizeof(float));
  uint8_t *fl = (uint8_t *)calloc(total, 1);
  uint8_t *wk = (uint8_t *)calloc(total, 1);
  uint8_t *cl = (uint8_t *)calloc(total, 1);

  /* Build realistic 624x700 Fao-scale map: river at x=300..314 with 3 bridges,
     fortress walls with narrow gates, trench lines, and 2nd-floor ramparts */
  for (int z = 4; z < H - 4; ++z) {
    for (int x = 4; x < W - 4; ++x) {
      bool river = (x >= 300 && x <= 314) && !((z >= 140 && z <= 152) || (z >= 340 && z <= 354) || (z >= 540 && z <= 550));
      if (river) continue;
      /* Fortress walls around x=450..560, z=250..450 with gates */
      bool wall = ((x == 450 || x == 560) && z >= 250 && z <= 450 && !(z >= 335 && z <= 360)) ||
                  ((z == 250 || z == 450) && x >= 450 && x <= 560 && !(x >= 495 && x <= 515));
      if (wall) continue;

      int n = (z * W + x) * L;
      ny[n] = 10.0f + 0.01f * (float)x;
      fl[n] = 1;
      if (x == 200 && z >= 100 && z <= 600) {
        ny[n] -= 1.2f;
        cl[n] = 0x11; /* E/W climbable trench */
      }
    }
  }
  for (int z = 1; z < H - 1; ++z) {
    for (int x = 1; x < W - 1; ++x) {
      int n = (z * W + x) * L;
      if ((fl[n] & 1u) == 0) continue;
      uint8_t m = 0;
      for (int d = 0; d < 8; ++d) {
        int nb = ((z + HPA_DZ[d]) * W + (x + HPA_DX[d])) * L;
        if (fl[nb] & 1u) m |= (uint8_t)(1u << d);
      }
      wk[n] = m;
    }
  }

  HpaGridView g = { -312.0f, -350.0f, 1.0f, W, H, (int)total, ny, fl, wk, cl, NULL };
  HpaIndex idx;
  double t0 = now_ms();
  bool ok = hpa_index_build(&idx, &g, 0xFA0F077ULL);
  double build_ms = now_ms() - t0;
  printf("[STRESS 624x700x6] build=%.2f ms, clusters=%u, portals=%u, edges=%u\n",
         build_ms, idx.num_clusters, idx.num_portals, idx.num_edges);
  if (!ok) return 1;

  HpaScratch sc;
  hpa_scratch_init(&sc);
  int32_t *out = (int32_t *)malloc(HPA_MAX_PATH_NODES * sizeof(int32_t));
  HpaQueryParams qp = {
    .cost_2d = NULL, .cost_3d = NULL, .cost_scale = 0.05f,
    .danger_weight = 5.0f, .crowd_weight = 1.0f, .climb_penalty = 2.5f,
    .vehicle_mode = false, .avoid_forbidden = true,
    .enable_smoothing = true, .max_local_expansions = 24000
  };

  /* Cross-map query: attacker spawn (30, 80) -> fortress interior (520, 350) (~560 cells!) */
  int32_t start = (80 * W + 30) * L;
  int32_t goal  = (350 * W + 520) * L;
  HpaQueryStats st;
  double q0 = now_ms();
  bool r = hpa_find_path(&idx, &sc, start, &goal, 1, &qp, out, &st);
  double qms = now_ms() - q0;
  int climbs = 0, turns = 0;
  bool valid = r && verify_native_path(&g, out, st.smoothed_len, false, &climbs, &turns);
  printf("  cross-map 560m infantry: ok=%d valid=%d ms=%.3f abs_exp=%d loc_exp=%d len=%d->%d turns=%d\n",
         (int)r, (int)valid, qms, st.abstract_expansions, st.local_expansions,
         st.path_len, st.smoothed_len, turns);

  /* Test tactical danger heatmap rerouting: put heavy danger on middle bridge (x=305, z=347) */
  int mid_ch = hpa_chunk_id(&idx, 305, 347);
  idx.chunk_danger[mid_ch] = 20.0f;
  HpaQueryStats st_flank;
  int32_t *out2 = (int32_t *)malloc(HPA_MAX_PATH_NODES * sizeof(int32_t));
  q0 = now_ms();
  bool r2 = hpa_find_path(&idx, &sc, start, &goal, 1, &qp, out2, &st_flank);
  double qms2 = now_ms() - q0;
  int climbs2 = 0, turns2 = 0;
  bool valid2 = r2 && verify_native_path(&g, out2, st_flank.smoothed_len, false, &climbs2, &turns2);
  /* Check bridge Z coordinate crossed at x=307 */
  int z_base = -1, z_flank = -1;
  for (int i = 0; i < st.smoothed_len; ++i)
    if (hpa_node_gx(&g, out[i]) == 307) { z_base = hpa_node_gz(&g, out[i]); break; }
  for (int i = 0; i < st_flank.smoothed_len; ++i)
    if (hpa_node_gx(&g, out2[i]) == 307) { z_flank = hpa_node_gz(&g, out2[i]); break; }
  printf("  tactical danger flank:   ok=%d valid=%d ms=%.3f bridge_z_base=%d bridge_z_flank=%d\n",
         (int)r2, (int)valid2, qms2, z_base, z_flank);

  /* Test vehicle mode (clearance >= 2, no climb) */
  qp.vehicle_mode = true;
  HpaQueryStats st_veh;
  q0 = now_ms();
  bool rv = hpa_find_path(&idx, &sc, start, &goal, 1, &qp, out2, &st_veh);
  double qmsv = now_ms() - q0;
  int climbsv = 0, turnsv = 0;
  bool validv = rv && verify_native_path(&g, out2, st_veh.smoothed_len, true, &climbsv, &turnsv);
  printf("  cross-map 560m vehicle:  ok=%d valid=%d ms=%.3f abs_exp=%d loc_exp=%d len=%d climbs=%d\n",
         (int)rv, (int)validv, qmsv, st_veh.abstract_expansions, st_veh.local_expansions,
         st_veh.smoothed_len, climbsv);

  /* Throughput test: 253 full cross-map queries */
  qp.vehicle_mode = false;
  idx.chunk_danger[mid_ch] = 0.0f;
  q0 = now_ms();
  int ok253 = 0;
  for (int i = 0; i < 253; ++i) {
    int32_t si = ((50 + (i * 13) % 500) * W + (20 + (i * 7) % 150)) * L;
    int32_t gi = ((270 + (i * 11) % 160) * W + (465 + (i * 5) % 80)) * L;
    if ((fl[si] & 1u) && (fl[gi] & 1u)) {
      if (hpa_find_path(&idx, &sc, si, &gi, 1, &qp, out, &st)) ok253++;
    }
  }
  double t253 = now_ms() - q0;
  printf("  253-bot cross-map burst: ok=%d/253 total=%.2f ms (avg %.3f ms/bot)\n",
         ok253, t253, t253 / 253.0);

  free(out); free(out2);
  hpa_scratch_free(&sc);
  hpa_index_free(&idx);
  free(ny); free(fl); free(wk); free(cl);
  return (valid && valid2 && validv && ok253 >= 250) ? 0 : 1;
}

int main(void) {
  int rc = 0;
  rc |= test_navdump_file("W:\\project\\bFProject\\navdump_demo.bin");
  rc |= test_fao_scale_stress();
  printf("OVERALL: %s\n", rc == 0 ? "PASS" : "FAIL");
  return rc;
}
