#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>
#include "bf1_hal.h"
#include "bf1_config.h"
#include "bf1_perf_lod.h"
#include "bf1_nav_dump.h"
#include "bf1_hpa_nav.h"
#include "bf1_flow_nav.h"
#include "bf1_nav_router.h"
#include "bf1_portals.h"
#include "bf1_zone_map.h"
#include "bf1_suppress.h"
#include "hpa_nav_core.h"

static int g_detour_hits = 0;

static int __fastcall fake_detour(int x) {
  g_detour_hits++;
  return x + 100;
}

static void test_eia_hashes(void) {
  assert(bf1_eia_hash("EIAThrottle")           == BF1_EIA_THROTTLE);
  assert(bf1_eia_hash("EIAStrafe")             == BF1_EIA_STRAFE);
  assert(bf1_eia_hash("EIAYaw")                == BF1_EIA_YAW);
  assert(bf1_eia_hash("EIAPitch")              == BF1_EIA_PITCH);
  assert(bf1_eia_hash("EIARoll")               == BF1_EIA_ROLL);
  assert(bf1_eia_hash("EIABrake")              == BF1_EIA_BRAKE);
  assert(bf1_eia_hash("EIAFire")               == BF1_EIA_FIRE);
  assert(bf1_eia_hash("EIAZoom")               == BF1_EIA_ZOOM);
  assert(bf1_eia_hash("EIAReload")             == BF1_EIA_RELOAD);
  assert(bf1_eia_hash("EIASprint")             == BF1_EIA_SPRINT);
  assert(bf1_eia_hash("EIAJump")               == BF1_EIA_JUMP);
  assert(bf1_eia_hash("EIASelectWeapon1")      == BF1_EIA_SELECT_WEAPON_1);
  assert(bf1_eia_hash("EIASelectWeapon2")      == BF1_EIA_SELECT_WEAPON_2);
  assert(bf1_eia_hash("EIAThrowGrenade")       == BF1_EIA_THROW_GRENADE);
  assert(bf1_eia_hash("EIAMeleeAttack")        == BF1_EIA_MELEE_ATTACK);
  assert(bf1_eia_hash("EIABayonetCharge")      == BF1_EIA_BAYONET_CHARGE);
  assert(bf1_eia_hash("EIAInteract")           == BF1_EIA_INTERACT);
  assert(bf1_eia_hash("EIAChangeVehicle")      == BF1_EIA_CHANGE_VEHICLE);
  assert(bf1_eia_hash("EIAClutch")             == BF1_EIA_CLUTCH);
  assert(bf1_eia_hash("EIAHandBrake")          == BF1_EIA_HAND_BRAKE);
  assert(bf1_eia_hash("EIAFireCountermeasure") == BF1_EIA_FIRE_COUNTERMEASURE);
  printf("[PASS] test_eia_hashes (21/21 verified)\n");
}

static void test_hook_engine_live_rel32(void) {
  unsigned char *code = (unsigned char *)VirtualAlloc(
      NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
  assert(code != NULL);
  memset(code, 0x90, 4096);

  const uint32_t callsite_rva = 0x004u;
  const uint32_t target_rva   = 0x100u;
  int32_t rel = (int32_t)(target_rva - (callsite_rva + 5u));
  unsigned char caller_bytes[] = { 0x48, 0x83, 0xEC, 0x28, 0xE8, 0, 0, 0, 0, 0x48, 0x83, 0xC4, 0x28, 0xC3 };
  memcpy(caller_bytes + 5, &rel, 4);
  memcpy(code, caller_bytes, sizeof(caller_bytes));

  unsigned char target_bytes[] = { 0x89, 0xC8, 0x83, 0xC0, 0x01, 0xC3 };
  memcpy(code + target_rva, target_bytes, sizeof(target_bytes));
  FlushInstructionCache(GetCurrentProcess(), code, 4096);

  typedef int (__fastcall *PFN_Caller)(int);
  PFN_Caller caller = (PFN_Caller)code;
  assert(caller(7) == 8);

  Bf1HookTable tbl;
  bf1_hook_table_init(&tbl, (Bf1Addr)code);
  assert(bf1_hook_table_add_callsite(&tbl, "TEST_CALL", callsite_rva, target_rva, (Bf1Addr)&fake_detour));
  assert(bf1_hook_table_install_all(&tbl));
  assert(bf1_hook_table_verify_intact(&tbl) == 1);

  assert(caller(7) == 107);
  assert(g_detour_hits == 1);

  bf1_hook_table_uninstall_all(&tbl);
  assert(caller(7) == 8);
  VirtualFree(code, 0, MEM_RELEASE);
  printf("[PASS] test_hook_engine_live_rel32\n");
}

static void test_config_and_ray_cache(void) {
  Bf1ProBotConfig cfg;
  bf1_config_defaults(&cfg);
  assert(cfg.enable_multibot_lod && cfg.enable_ray_cache && cfg.enable_hpa_nav);
  bf1_perf_init(&cfg);

  Bf1Vec3 a = { 10.0f, 1.5f, 20.0f };
  Bf1Vec3 b = { 45.0f, 2.0f, 60.0f };
  uint64_t key = 0;
  bool clear = false;

  /* Miss -> Store -> Hit */
  assert(!bf1_perf_ray_lookup(&a, &b, 0x1000, 0x2000, &key, &clear));
  assert(key != 0);
  bf1_perf_ray_store(key, true);

  uint64_t key2 = 0;
  bool clear2 = false;
  assert(bf1_perf_ray_lookup(&a, &b, 0x1000, 0x2000, &key2, &clear2));
  assert(key2 == key && clear2 == true);

  Bf1PerfMetrics m;
  bf1_perf_drain_metrics(&m);
  assert(m.ray_misses == 1 && m.ray_hits == 1);
  printf("[PASS] test_config_and_ray_cache\n");
}

static void test_hpa_core_synthetic_grid(void) {
  /* Build a 64x64 flat walkable 2.5D grid and solve a cross-grid path via HPA* */
  const int W = 64, H = 64, N = W * H * HPA_LAYERS;
  float   *node_y     = (float *)calloc((size_t)N, sizeof(float));
  uint8_t *node_flags = (uint8_t *)calloc((size_t)N, 1);
  uint8_t *walk_mask  = (uint8_t *)calloc((size_t)N, 1);
  uint8_t *climb_mask = (uint8_t *)calloc((size_t)N, 1);
  assert(node_y && node_flags && walk_mask && climb_mask);

  for (int z = 0; z < H; ++z) {
    for (int x = 0; x < W; ++x) {
      int nid = (z * W + x) * HPA_LAYERS; /* layer 0 */
      node_y[nid] = 10.0f;
      node_flags[nid] = 1u;
      uint8_t mask = 0;
      for (int d = 0; d < 8; ++d) {
        int nx = x + HPA_DX[d], nz = z + HPA_DZ[d];
        if (nx >= 0 && nx < W && nz >= 0 && nz < H) mask |= (uint8_t)(1u << d);
      }
      walk_mask[nid] = mask;
    }
  }

  HpaGridView gv;
  memset(&gv, 0, sizeof(gv));
  gv.origin_x = 0.0f; gv.origin_z = 0.0f; gv.cell_size = 1.0f;
  gv.width = W; gv.height = H; gv.total_nodes = N;
  gv.node_y = node_y; gv.node_flags = node_flags;
  gv.walk_mask = walk_mask; gv.climb_mask = climb_mask;

  HpaIndex idx;
  memset(&idx, 0, sizeof(idx));
  assert(hpa_index_build(&idx, &gv, UINT64_C(0x12345678)));
  assert(idx.num_chunks == 4 && idx.num_portals > 0);

  HpaScratch sc;
  assert(hpa_scratch_init(&sc));
  int32_t out[HPA_MAX_PATH_NODES];
  HpaQueryParams qp;
  memset(&qp, 0, sizeof(qp));
  qp.enable_smoothing = true;
  qp.max_local_expansions = 4096;

  int32_t start = (2 * W + 2) * HPA_LAYERS;
  int32_t goal  = (60 * W + 60) * HPA_LAYERS;
  HpaQueryStats st;
  assert(hpa_find_path(&idx, &sc, start, &goal, 1, &qp, out, &st));
  assert(st.smoothed_len > 1 && out[0] == start && out[st.smoothed_len - 1] == goal);

  uint32_t chunks = (uint32_t)idx.num_chunks;
  uint32_t portals = idx.num_portals;
  hpa_scratch_free(&sc);
  hpa_index_free(&idx);
  free(node_y); free(node_flags); free(walk_mask); free(climb_mask);
  printf("[PASS] test_hpa_core_synthetic_grid (chunks=%u portals=%u len=%d)\n",
         chunks, portals, st.smoothed_len);
}

static void test_flow_field_with_wall_detour(void) {
  const int W = 64, H = 64, N = W * H * HPA_LAYERS;
  float   *node_y     = (float *)calloc((size_t)N, sizeof(float));
  uint8_t *node_flags = (uint8_t *)calloc((size_t)N, 1);
  uint8_t *walk_mask  = (uint8_t *)calloc((size_t)N, 1);
  uint8_t *climb_mask = (uint8_t *)calloc((size_t)N, 1);
  assert(node_y && node_flags && walk_mask && climb_mask);

  /* Vertical wall at x=32 for z=0..45 (must detour around z >= 46) */
  for (int z = 0; z < H; ++z) {
    for (int x = 0; x < W; ++x) {
      if (x == 32 && z <= 45) continue;
      int nid = (z * W + x) * HPA_LAYERS;
      node_y[nid] = 10.0f;
      node_flags[nid] = 1u;
      uint8_t mask = 0;
      for (int d = 0; d < 8; ++d) {
        int nx = x + HPA_DX[d], nz = z + HPA_DZ[d];
        if (nx >= 0 && nx < W && nz >= 0 && nz < H && !(nx == 32 && nz <= 45)) {
          mask |= (uint8_t)(1u << d);
        }
      }
      walk_mask[nid] = mask;
    }
  }

  Bf1NavGridView gv;
  memset(&gv, 0, sizeof(gv));
  gv.origin_x = 0.0f; gv.origin_z = 0.0f; gv.cell_size = 1.0f;
  gv.width = W; gv.height = H;
  gv.node_y = node_y; gv.node_flags = node_flags;
  gv.walk_edge_mask = walk_mask; gv.climb_mask = climb_mask;

  int32_t path[4096];
  int32_t plen = 0;
  int32_t start = (5 * W + 10) * HPA_LAYERS;
  int32_t goal  = (5 * W + 54) * HPA_LAYERS;
  assert(bf1_flow_nav_solve_grid(&gv, start, goal, path, 4096, &plen));
  assert(plen > 50 && path[0] == start && path[plen - 1] == goal);

  /* Verify no path node crosses the wall */
  for (int i = 0; i < plen; ++i) {
    int cell = path[i] / HPA_LAYERS;
    int px = cell % W, pz = cell / W;
    assert(!(px == 32 && pz <= 45));
  }

  /* Also test Hybrid Router intent dispatch:
   * MACRO_OBJECTIVE -> Flow Field, FLANK/REVIVE -> HPA* */
  Bf1ProBotConfig rcfg;
  bf1_config_defaults(&rcfg);
  assert(rcfg.nav_mode == BF1_NAV_MODE_HYBRID);
  bf1_nav_router_init(&rcfg);

  Bf1NavPathResult macro_res = { .nodes = path, .capacity = 4096 };
  assert(bf1_nav_router_solve_point_to_point(&gv, start, goal, BF1_NAV_INTENT_MACRO_OBJECTIVE, &macro_res));
  assert(macro_res.ok && macro_res.backend == BF1_NAV_BACKEND_FLOWFIELD);

  Bf1NavPathResult flank_res = { .nodes = path, .capacity = 4096 };
  assert(bf1_nav_router_solve_point_to_point(&gv, start, goal, BF1_NAV_INTENT_FLANK, &flank_res));
  assert(flank_res.ok && flank_res.backend == BF1_NAV_BACKEND_HPA);

  Bf1NavPathResult revive_res = { .nodes = path, .capacity = 4096 };
  assert(bf1_nav_router_solve_point_to_point(&gv, start, goal, BF1_NAV_INTENT_REVIVE, &revive_res));
  assert(revive_res.ok && revive_res.backend == BF1_NAV_BACKEND_HPA);

  free(node_y); free(node_flags); free(walk_mask); free(climb_mask);
  printf("[PASS] test_flow_field_with_wall_detour + hybrid_router (flow=%d, hpa_flank=%d)\n",
         macro_res.length, flank_res.length);
}

static void test_suppress_and_nav_modes(void) {
  Bf1ProBotConfig cfg;
  bf1_config_defaults(&cfg);
  assert(strcmp(bf1_nav_mode_name(BF1_NAV_MODE_HPA), "hpa") == 0);
  assert(strcmp(bf1_nav_mode_name(BF1_NAV_MODE_FLOWFIELD), "flowfield") == 0);
  assert(strcmp(bf1_nav_mode_name(BF1_NAV_MODE_NATIVE), "native") == 0);

  cfg.suppress_combat_scan = true;
  cfg.suppress_supply      = true;
  bf1_suppress_init(&cfg);
  assert(bf1_suppress_is_set(BF1_SUPPRESS_COMBAT_SCAN));
  assert(bf1_suppress_is_set(BF1_SUPPRESS_SUPPLY));
  assert(!bf1_suppress_is_set(BF1_SUPPRESS_INFANTRY_NAV));

  bf1_suppress_enable(BF1_SUPPRESS_INFANTRY_NAV);
  assert(bf1_suppress_is_set(BF1_SUPPRESS_INFANTRY_NAV));
  bf1_suppress_disable(BF1_SUPPRESS_COMBAT_SCAN);
  assert(!bf1_suppress_is_set(BF1_SUPPRESS_COMBAT_SCAN));

  cfg.suppress_all = true;
  bf1_suppress_init(&cfg);
  assert(bf1_suppress_get_mask() == BF1_SUPPRESS_ALL);
  bf1_suppress_set_mask(BF1_SUPPRESS_NONE);
  assert(bf1_suppress_get_mask() == 0u);
  printf("[PASS] test_suppress_and_nav_modes\n");
}

static void test_flow_rle_disk_roundtrip(void) {
  const int32_t N = 64 * 64 * HPA_LAYERS;
  uint8_t *orig = (uint8_t *)malloc((size_t)N);
  uint8_t *load = (uint8_t *)calloc((size_t)N, 1);
  assert(orig && load);
  memset(orig, 0xFF, (size_t)N);
  for (int32_t i = 0; i < N; i += 6) orig[i] = (uint8_t)(i & 7);
  orig[120] = 0xFE; /* goal */
  orig[240] = 0x80; /* portal 0 */

  const wchar_t *tmp_ff = L"build\\test_roundtrip.bf1ff";
  assert(bf1_flow_save_rle_file(tmp_ff, orig, N, 64, 64, 120, UINT64_C(0xABCD1234), UINT64_C(0x55), 3u));
  /* Wrong portal_version must reject stale disk cache */
  assert(!bf1_flow_load_rle_file(tmp_ff, load, N, 64, 64, 120, UINT64_C(0xABCD1234), 4u));
  /* Matching header must load bit-exact */
  assert(bf1_flow_load_rle_file(tmp_ff, load, N, 64, 64, 120, UINT64_C(0xABCD1234), 3u));
  assert(memcmp(orig, load, (size_t)N) == 0);
  DeleteFileW(tmp_ff);
  free(orig);
  free(load);
  printf("[PASS] test_flow_rle_disk_roundtrip\n");
}

static void test_custom_portal_breaks_solid_wall(void) {
  /* Completely split 64x64 grid with an impenetrable wall at x=32 (z=0..63) */
  const int W = 64, H = 64, N = W * H * HPA_LAYERS;
  float   *node_y     = (float *)calloc((size_t)N, sizeof(float));
  uint8_t *node_flags = (uint8_t *)calloc((size_t)N, 1);
  uint8_t *walk_mask  = (uint8_t *)calloc((size_t)N, 1);
  uint8_t *climb_mask = (uint8_t *)calloc((size_t)N, 1);
  assert(node_y && node_flags && walk_mask && climb_mask);

  for (int z = 0; z < H; ++z) {
    for (int x = 0; x < W; ++x) {
      if (x == 32) continue; /* solid wall across entire map */
      int nid = (z * W + x) * HPA_LAYERS;
      node_y[nid] = 10.0f;
      node_flags[nid] = 1u;
      uint8_t mask = 0;
      for (int d = 0; d < 8; ++d) {
        int nx = x + HPA_DX[d], nz = z + HPA_DZ[d];
        if (nx >= 0 && nx < W && nz >= 0 && nz < H && nx != 32) mask |= (uint8_t)(1u << d);
      }
      walk_mask[nid] = mask;
    }
  }

  Bf1NavGridView gv;
  memset(&gv, 0, sizeof(gv));
  gv.origin_x = 0.0f; gv.origin_z = 0.0f; gv.cell_size = 1.0f;
  gv.width = W; gv.height = H;
  gv.node_y = node_y; gv.node_flags = node_flags;
  gv.walk_edge_mask = walk_mask; gv.climb_mask = climb_mask;

  int32_t path[4096];
  int32_t plen = 0;
  int32_t start = (10 * W + 10) * HPA_LAYERS;
  int32_t goal  = (10 * W + 50) * HPA_LAYERS;

  /* Without portal: impossible to cross solid wall */
  assert(!bf1_flow_nav_solve_grid_with_portals(&gv, NULL, start, goal, path, 4096, &plen));

  /* Add custom doorway portal (31,10,10) <-> (33,10,10), save CSV, reload CSV, and solve! */
  bf1_portals_init(NULL);
  Bf1Vec3 out_p = { 31.0f, 10.0f, 10.0f };
  Bf1Vec3 in_p  = { 33.0f, 10.0f, 10.0f };
  assert(bf1_portals_add(&gv, out_p, in_p, true));

  const wchar_t *tmp_csv = L"build\\test_portals.csv";
  assert(bf1_portals_save_csv(tmp_csv));
  assert(bf1_portals_load_csv(tmp_csv, &gv));
  DeleteFileW(tmp_csv);

  Bf1PortalTable pt;
  bf1_portals_get_snapshot(&pt);
  assert(pt.count == 1 && pt.links[0].out_node >= 0 && pt.links[0].in_node >= 0);

  /* With portal: Flow Field crosses cleanly through the doorway! */
  assert(bf1_flow_nav_solve_grid_with_portals(&gv, &pt, start, goal, path, 4096, &plen));
  assert(plen > 20 && path[0] == start && path[plen - 1] == goal);

  free(node_y); free(node_flags); free(walk_mask); free(climb_mask);
  printf("[PASS] test_custom_portal_breaks_solid_wall (len=%d)\n", plen);
}

static void test_zone_map_indoor_outdoor_and_rle(void) {
  const int W = 32, H = 32, N = W * H * HPA_LAYERS;
  float   *node_y     = (float *)calloc((size_t)N, sizeof(float));
  uint8_t *node_flags = (uint8_t *)calloc((size_t)N, 1);
  uint8_t *walk_mask  = (uint8_t *)calloc((size_t)N, 1);
  uint8_t *climb_mask = (uint8_t *)calloc((size_t)N, 1);
  assert(node_y && node_flags && walk_mask && climb_mask);

  /* Ground layer 0 everywhere at y=10.0; add roof layer 1 at y=14.0 over x=10..20, z=10..20 */
  for (int z = 0; z < H; ++z) {
    for (int x = 0; x < W; ++x) {
      int n0 = (z * W + x) * HPA_LAYERS + 0;
      node_y[n0] = 10.0f;
      node_flags[n0] = 1u;
      walk_mask[n0] = 0xFFu;
      if (x >= 10 && x <= 20 && z >= 10 && z <= 20) {
        int n1 = (z * W + x) * HPA_LAYERS + 1;
        node_y[n1] = 14.0f;
        node_flags[n1] = 1u;
        walk_mask[n1] = 0xFFu;
      }
    }
  }

  Bf1NavGridView gv;
  memset(&gv, 0, sizeof(gv));
  gv.origin_x = 0.0f; gv.origin_z = 0.0f; gv.cell_size = 1.0f;
  gv.width = W; gv.height = H;
  gv.node_y = node_y; gv.node_flags = node_flags;
  gv.walk_edge_mask = walk_mask; gv.climb_mask = climb_mask;

  uint8_t *zones = (uint8_t *)calloc((size_t)N, 1);
  uint8_t *loaded = (uint8_t *)calloc((size_t)N, 1);
  Bf1ZoneStats st;
  assert(bf1_zone_build_from_grid(&gv, NULL, zones, &st));
  assert(st.indoor_nodes == 121u);   /* 11x11 under-roof ground cells */
  assert(st.roof_nodes   == 121u);   /* 11x11 roof cells */
  assert(st.doorway_nodes > 0u);     /* perimeter bridging indoor <-> outdoor */
  assert((zones[(15 * W + 15) * HPA_LAYERS + 0] & BF1_ZONE_KIND_MASK) == BF1_ZONE_INDOOR);
  assert((zones[(15 * W + 15) * HPA_LAYERS + 0] & BF1_ZONE_FLAG_HAS_CEILING) != 0);
  assert((zones[(15 * W + 15) * HPA_LAYERS + 1] & BF1_ZONE_KIND_MASK) == BF1_ZONE_ROOF);
  assert((zones[(2 * W + 2)   * HPA_LAYERS + 0] & BF1_ZONE_KIND_MASK) == BF1_ZONE_OUTDOOR);

  const wchar_t *tmp_io = L"build\\test_zones.bf1io";
  uint64_t mh = bf1_nav_compute_map_hash(&gv);
  assert(bf1_zone_save_rle_file(tmp_io, zones, N, (uint32_t)W, (uint32_t)H, mh, 1u));
  assert(!bf1_zone_load_rle_file(tmp_io, loaded, N, (uint32_t)W, (uint32_t)H, mh, 2u));
  assert(bf1_zone_load_rle_file(tmp_io, loaded, N, (uint32_t)W, (uint32_t)H, mh, 1u));
  assert(memcmp(zones, loaded, (size_t)N) == 0);
  DeleteFileW(tmp_io);

  free(zones); free(loaded);
  free(node_y); free(node_flags); free(walk_mask); free(climb_mask);
  printf("[PASS] test_zone_map_indoor_outdoor_and_rle (in=%u roof=%u door=%u)\n",
         st.indoor_nodes, st.roof_nodes, st.doorway_nodes);
}

int main(void) {
  test_eia_hashes();
  test_hook_engine_live_rel32();
  test_config_and_ray_cache();
  test_hpa_core_synthetic_grid();
  test_flow_field_with_wall_detour();
  test_suppress_and_nav_modes();
  test_flow_rle_disk_roundtrip();
  test_custom_portal_breaks_solid_wall();
  test_zone_map_indoor_outdoor_and_rle();
  printf("ALL BF1 PRO BOT FOUNDATION TESTS PASSED\n");
  return 0;
}
