#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include "bf1_flow_nav.h"
#include "bf1_hal.h"
#include "hpa_nav_core.h"

enum {
  BF1_FLOW_CACHE_SLOTS     = 8,
  BF1_FLOW_FIELD_TTL_MS    = 60000, /* Disk-backed fields stay valid longer; dynamic obstacles checked at trace */
  BF1_FLOW_MAX_TRACE_STEPS = 4096,
  BF1_FLOW_DIR_PORTAL_BASE = 0x80u, /* 0x80..0xFD = custom portal index 0..125 */
  BF1_FLOW_DIR_GOAL        = 0xFEu,
  BF1_FLOW_DIR_NONE        = 0xFFu
};

#pragma pack(push, 1)
typedef struct {
  char     magic[8];        /* "BF1FF01\0" */
  uint32_t version;         /* 1 */
  uint32_t width;
  uint32_t height;
  uint32_t layers;          /* 6 */
  int32_t  goal_node;
  uint64_t map_hash;
  uint64_t goal_key;
  uint32_t portal_version;
  uint32_t rle_bytes;
} Bf1FlowFileHeader;
#pragma pack(pop)

/* Packed 1-byte downhill pointer (bit 7 == 0):
 * bits 0..2: dir (0..7, forward direction from current node to next node)
 * bit  3   : is_climb (1 = 4-dir climb edge)
 * bits 4..6: next_layer (0..5)
 */
static inline uint8_t flow_pack_dir(uint8_t dir, bool is_climb, uint8_t next_layer) {
  return (uint8_t)((dir & 7u) | (is_climb ? 8u : 0u) | ((next_layer & 7u) << 4));
}

typedef struct {
  bool     valid;
  uint64_t goal_key;
  int32_t  goal_node;
  uint32_t portal_version;
  uint64_t built_ms;
  uint64_t last_used_ms;
  uint8_t *best_dir; /* [total_nodes] */
} Bf1FlowField;

typedef struct {
  int32_t node;
  float   dist;
} Bf1FlowHeapItem;

typedef struct {
  Bf1Addr  grid_ptr;
  uint32_t serial;
  int32_t  goal_node;
  uint64_t goal_key;
  bool     avoid_forbidden;
} Bf1FlowBuildJob;

static bool          g_flow_crowd_spread = true;
static bool          g_flow_disk_cache   = true;
static SRWLOCK       g_flow_lock         = SRWLOCK_INIT;
static Bf1Addr       g_flow_grid_ptr     = 0;
static uint32_t      g_flow_serial       = 0;
static int32_t       g_flow_total_nodes  = 0;
static Bf1FlowField  g_flow_cache[BF1_FLOW_CACHE_SLOTS];
static volatile LONG g_flow_build_busy   = 0;

static volatile LONG   g_stat_hits       = 0;
static volatile LONG   g_stat_builds     = 0;
static volatile LONG   g_stat_cache_hits = 0;
static volatile LONG   g_stat_disk_hits  = 0;
static volatile LONG   g_stat_disk_saves = 0;
static volatile LONG   g_stat_fallbacks  = 0;
static volatile LONG64 g_stat_total_us   = 0;

/* ================= RLE Persistent Disk Cache (.bf1ff) ================= */

bool bf1_flow_save_rle_file(const wchar_t *path, const uint8_t *best_dir, int32_t total_nodes,
                            uint32_t width, uint32_t height, int32_t goal_node,
                            uint64_t map_hash, uint64_t goal_key, uint32_t portal_version) {
  if (!path || !best_dir || total_nodes <= 0) return false;

  /* Worst-case RLE size is 2 * total_nodes; typically compresses 8x-15x */
  size_t cap = (size_t)total_nodes * 2u;
  uint8_t *rle = (uint8_t *)malloc(cap);
  if (!rle) return false;

  size_t out_n = 0;
  int32_t i = 0;
  while (i < total_nodes) {
    uint8_t val = best_dir[i];
    uint32_t run = 1u;
    while (i + (int32_t)run < total_nodes && best_dir[i + (int32_t)run] == val && run < 256u) {
      ++run;
    }
    rle[out_n++] = (uint8_t)(run - 1u);
    rle[out_n++] = val;
    i += (int32_t)run;
  }

  wchar_t tmp_path[4096];
  _snwprintf(tmp_path, 4096, L"%ls.tmp", path);
  tmp_path[4095] = 0;

  HANDLE f = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) {
    free(rle);
    return false;
  }

  Bf1FlowFileHeader hdr;
  memset(&hdr, 0, sizeof(hdr));
  memcpy(hdr.magic, "BF1FF01", 8);
  hdr.version        = 1u;
  hdr.width          = width;
  hdr.height         = height;
  hdr.layers         = HPA_LAYERS;
  hdr.goal_node      = goal_node;
  hdr.map_hash       = map_hash;
  hdr.goal_key       = goal_key;
  hdr.portal_version = portal_version;
  hdr.rle_bytes      = (uint32_t)out_n;

  DWORD written = 0;
  bool ok = WriteFile(f, &hdr, (DWORD)sizeof(hdr), &written, NULL) && written == sizeof(hdr) &&
            WriteFile(f, rle, (DWORD)out_n, &written, NULL) && written == (DWORD)out_n;
  CloseHandle(f);
  free(rle);

  if (ok) {
    MoveFileExW(tmp_path, path, MOVEFILE_REPLACE_EXISTING);
  } else {
    DeleteFileW(tmp_path);
  }
  return ok;
}

bool bf1_flow_load_rle_file(const wchar_t *path, uint8_t *out_best_dir, int32_t total_nodes,
                            uint32_t width, uint32_t height, int32_t expected_goal_node,
                            uint64_t expected_map_hash, uint32_t expected_portal_version) {
  if (!path || !out_best_dir || total_nodes <= 0) return false;
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) return false;

  Bf1FlowFileHeader hdr;
  DWORD got = 0;
  bool hdr_ok = ReadFile(f, &hdr, (DWORD)sizeof(hdr), &got, NULL) && got == sizeof(hdr) &&
                memcmp(hdr.magic, "BF1FF01", 8) == 0 && hdr.version == 1u &&
                hdr.width == width && hdr.height == height && hdr.layers == HPA_LAYERS &&
                hdr.goal_node == expected_goal_node &&
                hdr.map_hash == expected_map_hash &&
                hdr.portal_version == expected_portal_version &&
                hdr.rle_bytes > 0 && (hdr.rle_bytes & 1u) == 0 &&
                hdr.rle_bytes <= (uint32_t)total_nodes * 2u;
  if (!hdr_ok) {
    CloseHandle(f);
    return false;
  }

  uint8_t *rle = (uint8_t *)malloc(hdr.rle_bytes);
  if (!rle) {
    CloseHandle(f);
    return false;
  }
  bool read_ok = ReadFile(f, rle, hdr.rle_bytes, &got, NULL) && got == hdr.rle_bytes;
  CloseHandle(f);
  if (!read_ok) {
    free(rle);
    return false;
  }

  int32_t pos = 0;
  for (uint32_t i = 0; i < hdr.rle_bytes; i += 2u) {
    int32_t run = (int32_t)rle[i] + 1;
    uint8_t val = rle[i + 1u];
    if (pos + run > total_nodes) {
      free(rle);
      return false;
    }
    memset(out_best_dir + pos, val, (size_t)run);
    pos += run;
  }
  free(rle);
  return pos == total_nodes;
}

static bool build_flow_cache_path(uint64_t map_hash, uint64_t goal_key, wchar_t *out, size_t cap) {
  const wchar_t *data_dir = bf1_hal_data_dir();
  if (!data_dir || !data_dir[0] || !map_hash) return false;
  wchar_t fdir[4096];
  _snwprintf(fdir, 4096, L"%lsflowcache\\", data_dir);
  fdir[4095] = 0;
  CreateDirectoryW(data_dir, NULL);
  CreateDirectoryW(fdir, NULL);
  _snwprintf(out, cap, L"%lsff_%08llx_%016llx.bf1ff", fdir,
             (unsigned long long)(map_hash & 0xffffffffULL),
             (unsigned long long)goal_key);
  out[cap - 1] = 0;
  return true;
}

/* ================= 2.5D NavGrid Edge Helpers ================= */

static inline bool flow_node_walkable(const Bf1NavGridView *gv, int32_t nid, bool avoid_forbidden) {
  uint8_t f = gv->node_flags[nid];
  if ((f & 1u) == 0) return false;
  if (avoid_forbidden && (f & 2u) != 0) return false;
  return true;
}

static int32_t flow_step_walk(const Bf1NavGridView *gv, int32_t u, uint8_t dir, bool avoid_forbidden) {
  uint8_t wm = gv->walk_edge_mask[u];
  uint8_t bit = (uint8_t)(1u << dir);
  if ((wm & bit) == 0) return -1;
  if (gv->edge_block_mask && (gv->edge_block_mask[u] & bit) != 0) return -1;

  if (dir & 1u) {
    uint8_t b1 = (uint8_t)(1u << ((dir + 7u) & 7u));
    uint8_t b2 = (uint8_t)(1u << ((dir + 1u) & 7u));
    uint8_t blk = gv->edge_block_mask ? gv->edge_block_mask[u] : 0u;
    if ((((wm & ~blk) & b1) == 0) && (((wm & ~blk) & b2) == 0)) return -1;
  }

  int32_t cell = u / HPA_LAYERS;
  int32_t gx = cell % gv->width + HPA_DX[dir];
  int32_t gz = cell / gv->width + HPA_DZ[dir];
  if (gx < 0 || gx >= gv->width || gz < 0 || gz >= gv->height) return -1;

  float uy = gv->node_y[u];
  int32_t base = (gz * gv->width + gx) * HPA_LAYERS;
  int32_t best = -1;
  float best_dy = 1.65f;
  for (int32_t l = 0; l < HPA_LAYERS; ++l) {
    int32_t v = base + l;
    if (!flow_node_walkable(gv, v, avoid_forbidden)) continue;
    float dy = fabsf(gv->node_y[v] - uy);
    if (dy < best_dy) {
      best_dy = dy;
      best = v;
    }
  }
  return best;
}

static int32_t flow_step_climb(const Bf1NavGridView *gv, int32_t u, uint8_t cidx, bool avoid_forbidden) {
  if (!gv->climb_mask) return -1;
  if ((gv->climb_mask[u] & HPA_CLIMB_MASK[cidx]) == 0) return -1;
  uint8_t dir = HPA_CLIMB_DIR[cidx];
  int32_t cell = u / HPA_LAYERS;
  int32_t gx = cell % gv->width + HPA_DX[dir];
  int32_t gz = cell / gv->width + HPA_DZ[dir];
  if (gx < 0 || gx >= gv->width || gz < 0 || gz >= gv->height) return -1;

  float uy = gv->node_y[u];
  int32_t base = (gz * gv->width + gx) * HPA_LAYERS;
  int32_t best = -1;
  float best_dy = 3.2f;
  for (int32_t l = 0; l < HPA_LAYERS; ++l) {
    int32_t v = base + l;
    if (!flow_node_walkable(gv, v, avoid_forbidden)) continue;
    float dy = fabsf(gv->node_y[v] - uy);
    if (dy < best_dy) {
      best_dy = dy;
      best = v;
    }
  }
  return best;
}

static inline void heap_push(Bf1FlowHeapItem *heap, int32_t *size, int32_t cap, int32_t node, float dist) {
  if (*size >= cap) return;
  int32_t i = (*size)++;
  while (i > 0) {
    int32_t p = (i - 1) >> 1;
    if (heap[p].dist <= dist) break;
    heap[i] = heap[p];
    i = p;
  }
  heap[i].node = node;
  heap[i].dist = dist;
}

static inline Bf1FlowHeapItem heap_pop(Bf1FlowHeapItem *heap, int32_t *size) {
  Bf1FlowHeapItem top = heap[0];
  Bf1FlowHeapItem last = heap[--(*size)];
  int32_t i = 0;
  int32_t n = *size;
  for (;;) {
    int32_t l = (i << 1) + 1;
    if (l >= n) break;
    int32_t r = l + 1;
    int32_t s = (r < n && heap[r].dist < heap[l].dist) ? r : l;
    if (last.dist <= heap[s].dist) break;
    heap[i] = heap[s];
    i = s;
  }
  if (n > 0) heap[i] = last;
  return top;
}

static bool flow_build_field(const Bf1NavGridView *gv, const Bf1PortalTable *portals,
                             int32_t goal_node, bool avoid_forbidden,
                             uint8_t *out_best_dir, float *dist_buf,
                             Bf1FlowHeapItem *heap, int32_t heap_cap) {
  int32_t total = gv->width * gv->height * HPA_LAYERS;
  if (goal_node < 0 || goal_node >= total || !flow_node_walkable(gv, goal_node, avoid_forbidden)) {
    return false;
  }

  for (int32_t i = 0; i < total; ++i) {
    dist_buf[i]     = FLT_MAX;
    out_best_dir[i] = BF1_FLOW_DIR_NONE;
  }

  int32_t heap_sz = 0;
  dist_buf[goal_node]     = 0.0f;
  out_best_dir[goal_node] = BF1_FLOW_DIR_GOAL;
  heap_push(heap, &heap_sz, heap_cap, goal_node, 0.0f);

  const float cs        = gv->cell_size;
  const float climb_pen = 8.0f;

  while (heap_sz > 0) {
    Bf1FlowHeapItem cur = heap_pop(heap, &heap_sz);
    int32_t u = cur.node;
    if (cur.dist > dist_buf[u]) continue;

    int32_t ucell = u / HPA_LAYERS;
    int32_t ux = ucell % gv->width;
    int32_t uz = ucell / gv->width;
    uint8_t ulayer = (uint8_t)(u % HPA_LAYERS);

    /* 1. Standard 8-direction walk + 4-direction climb reverse edges */
    for (uint8_t rev_dir = 0; rev_dir < 8u; ++rev_dir) {
      int32_t vx = ux + HPA_DX[rev_dir];
      int32_t vz = uz + HPA_DZ[rev_dir];
      if (vx < 0 || vx >= gv->width || vz < 0 || vz >= gv->height) continue;

      uint8_t fwd_dir = (uint8_t)((rev_dir + 4u) & 7u);
      int32_t vbase = (vz * gv->width + vx) * HPA_LAYERS;
      float step_cost = HPA_DCOST[fwd_dir] * cs;

      for (int32_t vl = 0; vl < HPA_LAYERS; ++vl) {
        int32_t v = vbase + vl;
        if (!flow_node_walkable(gv, v, avoid_forbidden)) continue;

        float nd = cur.dist + step_cost;
        if (nd < dist_buf[v] && flow_step_walk(gv, v, fwd_dir, avoid_forbidden) == u) {
          dist_buf[v]     = nd;
          out_best_dir[v] = flow_pack_dir(fwd_dir, false, ulayer);
          heap_push(heap, &heap_sz, heap_cap, v, nd);
          continue;
        }

        if ((fwd_dir & 1u) == 0 && gv->climb_mask) {
          uint8_t cidx = (uint8_t)(fwd_dir >> 1);
          float cd = cur.dist + step_cost + climb_pen;
          if (cd < dist_buf[v] && flow_step_climb(gv, v, cidx, avoid_forbidden) == u) {
            dist_buf[v]     = cd;
            out_best_dir[v] = flow_pack_dir(fwd_dir, true, ulayer);
            heap_push(heap, &heap_sz, heap_cap, v, cd);
          }
        }
      }
    }

    /* 2. Custom Indoor/Outdoor Portal reverse edges (0x80 + portal_idx) */
    if (portals && portals->count > 0) {
      for (uint32_t pi = 0; pi < portals->count && pi < BF1_MAX_CUSTOM_PORTALS; ++pi) {
        const Bf1PortalLink *p = &portals->links[pi];
        if (p->out_node < 0 || p->in_node < 0 || p->out_node >= total || p->in_node >= total) continue;

        /* Forward out -> in (reverse from u == in_node to v == out_node) */
        if (p->in_node == u && flow_node_walkable(gv, p->out_node, avoid_forbidden)) {
          float pd = cur.dist + p->cost;
          if (pd < dist_buf[p->out_node]) {
            dist_buf[p->out_node]     = pd;
            out_best_dir[p->out_node] = (uint8_t)(BF1_FLOW_DIR_PORTAL_BASE + pi);
            heap_push(heap, &heap_sz, heap_cap, p->out_node, pd);
          }
        }
        /* Forward in -> out when bidirectional (reverse from u == out_node to v == in_node) */
        if (p->bidirectional && p->out_node == u && flow_node_walkable(gv, p->in_node, avoid_forbidden)) {
          float pd = cur.dist + p->cost;
          if (pd < dist_buf[p->in_node]) {
            dist_buf[p->in_node]     = pd;
            out_best_dir[p->in_node] = (uint8_t)(BF1_FLOW_DIR_PORTAL_BASE + pi);
            heap_push(heap, &heap_sz, heap_cap, p->in_node, pd);
          }
        }
      }
    }
  }
  return true;
}

static bool flow_trace_path(const Bf1NavGridView *gv, const Bf1PortalTable *portals,
                            const uint8_t *best_dir, int32_t start_node, int32_t goal_node,
                            bool avoid_forbidden, uint32_t bot_seed,
                            int32_t *out_path, int32_t max_out, int32_t *out_len) {
  int32_t total = gv->width * gv->height * HPA_LAYERS;
  if (start_node < 0 || start_node >= total || best_dir[start_node] == BF1_FLOW_DIR_NONE) {
    return false;
  }

  int32_t len = 0;
  int32_t cur = start_node;
  int32_t limit = max_out < BF1_FLOW_MAX_TRACE_STEPS ? max_out : BF1_FLOW_MAX_TRACE_STEPS;

  while (len < limit) {
    out_path[len++] = cur;
    if (cur == goal_node || best_dir[cur] == BF1_FLOW_DIR_GOAL) {
      *out_len = len;
      return true;
    }
    uint8_t packed = best_dir[cur];
    if (packed == BF1_FLOW_DIR_NONE) return false;

    int32_t next = -1;

    /* Custom portal jump (0x80..0xFD) */
    if (packed >= BF1_FLOW_DIR_PORTAL_BASE && packed < BF1_FLOW_DIR_GOAL) {
      uint32_t pi = (uint32_t)(packed - BF1_FLOW_DIR_PORTAL_BASE);
      if (!portals || pi >= portals->count) return false;
      const Bf1PortalLink *p = &portals->links[pi];
      if (cur == p->out_node) next = p->in_node;
      else if (p->bidirectional && cur == p->in_node) next = p->out_node;
      if (next < 0 || next >= total || next == cur) return false;
      cur = next;
      continue;
    }

    uint8_t dir = packed & 7u;
    bool is_climb = (packed & 8u) != 0;
    uint8_t target_layer = (packed >> 4) & 7u;

    if (g_flow_crowd_spread && !is_climb && len > 2 && ((len + (int32_t)bot_seed) & 7) == 0) {
      uint8_t alt_dir = (uint8_t)((dir + (((bot_seed >> 3) & 1u) ? 1u : 7u)) & 7u);
      int32_t cand = flow_step_walk(gv, cur, alt_dir, avoid_forbidden);
      if (cand >= 0 && best_dir[cand] < BF1_FLOW_DIR_PORTAL_BASE) {
        uint8_t cdir = best_dir[cand] & 7u;
        if (((cdir + 4u) & 7u) != alt_dir) {
          next = cand;
        }
      }
    }

    if (next < 0) {
      if (is_climb) {
        next = flow_step_climb(gv, cur, (uint8_t)(dir >> 1), avoid_forbidden);
      } else {
        int32_t cell = cur / HPA_LAYERS;
        int32_t nx = cell % gv->width + HPA_DX[dir];
        int32_t nz = cell / gv->width + HPA_DZ[dir];
        if (nx >= 0 && nx < gv->width && nz >= 0 && nz < gv->height && target_layer < HPA_LAYERS) {
          int32_t cand = (nz * gv->width + nx) * HPA_LAYERS + (int32_t)target_layer;
          if (flow_step_walk(gv, cur, dir, avoid_forbidden) == cand) {
            next = cand;
          }
        }
        if (next < 0) next = flow_step_walk(gv, cur, dir, avoid_forbidden);
      }
    }

    if (next < 0 || next == cur) return false;
    cur = next;
  }
  return false;
}

static void flow_reset_cache_locked(int32_t new_total_nodes) {
  for (int i = 0; i < BF1_FLOW_CACHE_SLOTS; ++i) {
    if (g_flow_cache[i].best_dir) {
      free(g_flow_cache[i].best_dir);
      g_flow_cache[i].best_dir = NULL;
    }
    g_flow_cache[i].valid = false;
  }
  g_flow_total_nodes = new_total_nodes;
}

static DWORD WINAPI flow_build_worker(LPVOID arg) {
  Bf1FlowBuildJob job = *(Bf1FlowBuildJob *)arg;
  HeapFree(GetProcessHeap(), 0, arg);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

  Bf1NavGridView gv;
  if (!bf1_hal_read_navgrid(job.grid_ptr, &gv) || !gv.node_y || !gv.node_flags ||
      !gv.walk_edge_mask || gv.serial != job.serial) {
    InterlockedExchange(&g_flow_build_busy, 0);
    return 0;
  }
  int32_t total = gv.width * gv.height * HPA_LAYERS;
  if (total <= 0 || total > 16777216) {
    InterlockedExchange(&g_flow_build_busy, 0);
    return 0;
  }

  /* Ensure custom portals for this map are synced & snapped */
  bf1_portals_sync_grid(&gv);
  Bf1PortalTable portals;
  bf1_portals_get_snapshot(&portals);
  uint64_t map_hash = bf1_nav_compute_map_hash(&gv);

  uint8_t *best_dir = (uint8_t *)malloc((size_t)total);
  bool ok = false;
  bool from_disk = false;

  wchar_t disk_path[4096];
  bool has_disk_path = g_flow_disk_cache && build_flow_cache_path(map_hash, job.goal_key, disk_path, 4096);

  /* 1. Try fast RLE persistent disk cache (~1 ms) before running Dijkstra */
  if (best_dir && has_disk_path &&
      bf1_flow_load_rle_file(disk_path, best_dir, total,
                             (uint32_t)gv.width, (uint32_t)gv.height,
                             job.goal_node, map_hash, portals.version)) {
    ok = true;
    from_disk = true;
    InterlockedIncrement(&g_stat_disk_hits);
  }

  /* 2. Cache miss: run reverse Dijkstra off the simulation thread & persist to disk */
  if (!ok && best_dir) {
    float           *dist_buf = (float *)malloc((size_t)total * sizeof(float));
    Bf1FlowHeapItem *heap     = (Bf1FlowHeapItem *)malloc((size_t)total * sizeof(Bf1FlowHeapItem));
    if (dist_buf && heap) {
      ok = flow_build_field(&gv, &portals, job.goal_node, job.avoid_forbidden,
                            best_dir, dist_buf, heap, total);
    }
    free(heap);
    free(dist_buf);

    if (ok && has_disk_path) {
      if (bf1_flow_save_rle_file(disk_path, best_dir, total,
                                 (uint32_t)gv.width, (uint32_t)gv.height,
                                 job.goal_node, map_hash, job.goal_key, portals.version)) {
        InterlockedIncrement(&g_stat_disk_saves);
      }
    }
  }

  if (ok) {
    uint64_t now = GetTickCount64();
    AcquireSRWLockExclusive(&g_flow_lock);
    if (g_flow_grid_ptr != job.grid_ptr || g_flow_serial != job.serial || g_flow_total_nodes != total) {
      flow_reset_cache_locked(total);
      g_flow_grid_ptr = job.grid_ptr;
      g_flow_serial   = job.serial;
    }
    int slot = -1;
    int lru  = 0;
    for (int i = 0; i < BF1_FLOW_CACHE_SLOTS; ++i) {
      if (g_flow_cache[i].valid && g_flow_cache[i].goal_key == job.goal_key) {
        slot = i;
        break;
      }
      if (!g_flow_cache[i].valid) {
        lru = i;
      } else if (g_flow_cache[i].last_used_ms < g_flow_cache[lru].last_used_ms) {
        lru = i;
      }
    }
    if (slot < 0) slot = lru;
    Bf1FlowField *f = &g_flow_cache[slot];
    if (f->best_dir) free(f->best_dir);
    f->best_dir       = best_dir;
    f->valid          = true;
    f->goal_key       = job.goal_key;
    f->goal_node      = job.goal_node;
    f->portal_version = portals.version;
    f->built_ms       = now;
    f->last_used_ms   = now;
    best_dir = NULL;
    ReleaseSRWLockExclusive(&g_flow_lock);
    if (!from_disk) InterlockedIncrement(&g_stat_builds);
  }
  free(best_dir);
  InterlockedExchange(&g_flow_build_busy, 0);
  return 0;
}

static void flow_request_build_async(Bf1Addr grid_ptr, uint32_t serial,
                                     int32_t goal_node, uint64_t goal_key,
                                     bool avoid_forbidden) {
  if (InterlockedCompareExchange(&g_flow_build_busy, 1, 0) != 0) return;
  Bf1FlowBuildJob *job = (Bf1FlowBuildJob *)HeapAlloc(GetProcessHeap(), 0, sizeof(*job));
  if (!job) {
    InterlockedExchange(&g_flow_build_busy, 0);
    return;
  }
  job->grid_ptr        = grid_ptr;
  job->serial          = serial;
  job->goal_node       = goal_node;
  job->goal_key        = goal_key;
  job->avoid_forbidden = avoid_forbidden;
  HANDLE h = CreateThread(NULL, 0, flow_build_worker, job, 0, NULL);
  if (h) CloseHandle(h);
  else {
    HeapFree(GetProcessHeap(), 0, job);
    InterlockedExchange(&g_flow_build_busy, 0);
  }
}

void bf1_flow_nav_init(const Bf1ProBotConfig *cfg) {
  g_flow_crowd_spread = cfg ? cfg->hpa_nav_crowd_spread : true;
  g_flow_disk_cache   = cfg ? cfg->flow_disk_cache      : true;
}

void bf1_flow_nav_invalidate_cache(void) {
  AcquireSRWLockExclusive(&g_flow_lock);
  for (int i = 0; i < BF1_FLOW_CACHE_SLOTS; ++i) {
    g_flow_cache[i].valid = false;
  }
  ReleaseSRWLockExclusive(&g_flow_lock);
}

void bf1_flow_nav_shutdown(void) {
  AcquireSRWLockExclusive(&g_flow_lock);
  flow_reset_cache_locked(0);
  g_flow_grid_ptr = 0;
  g_flow_serial   = 0;
  ReleaseSRWLockExclusive(&g_flow_lock);
}

bool bf1_flow_nav_solve_grid_with_portals(const Bf1NavGridView *gv,
                                          const Bf1PortalTable *portals,
                                          int32_t start_node, int32_t goal_node,
                                          int32_t *out_path, int32_t max_out, int32_t *out_len) {
  if (!gv || !out_path || !out_len || max_out <= 0) return false;
  int32_t total = gv->width * gv->height * HPA_LAYERS;
  if (total <= 0) return false;

  uint8_t         *best_dir = (uint8_t *)malloc((size_t)total);
  float           *dist_buf = (float *)malloc((size_t)total * sizeof(float));
  Bf1FlowHeapItem *heap     = (Bf1FlowHeapItem *)malloc((size_t)total * sizeof(Bf1FlowHeapItem));
  bool ok = false;
  if (best_dir && dist_buf && heap) {
    if (flow_build_field(gv, portals, goal_node, false, best_dir, dist_buf, heap, total)) {
      ok = flow_trace_path(gv, portals, best_dir, start_node, goal_node, false, 0u, out_path, max_out, out_len);
    }
  }
  free(heap);
  free(dist_buf);
  free(best_dir);
  return ok;
}

bool bf1_flow_nav_solve_grid(const Bf1NavGridView *gv,
                             int32_t start_node, int32_t goal_node,
                             int32_t *out_path, int32_t max_out, int32_t *out_len) {
  return bf1_flow_nav_solve_grid_with_portals(gv, NULL, start_node, goal_node, out_path, max_out, out_len);
}

bool bf1_flow_nav_try_step(Bf1Addr query, int32_t *out_state) {
  if (!query || !out_state) return false;

  bool vehicle_mode = (*(const int32_t *)(uintptr_t)(query + 0x80u) != 0);
  if (vehicle_mode) {
    InterlockedIncrement(&g_stat_fallbacks);
    return false;
  }

  Bf1Addr grid = bf1_hal_read_ptr(query);
  if (!grid) return false;

  Bf1NavGridView gv;
  if (!bf1_hal_read_navgrid(grid, &gv) || !gv.node_y || !gv.node_flags || !gv.walk_edge_mask) {
    return false;
  }
  int32_t total = gv.width * gv.height * HPA_LAYERS;
  if (total <= 0 || total > 16777216) return false;

  int32_t start_node = *(const int32_t *)(uintptr_t)(query + 0x20u);
  int32_t multi_n    = *(const int32_t *)(uintptr_t)(query + 0x910u);
  int32_t goal_node  = (multi_n > 0)
                           ? *(const int32_t *)(uintptr_t)(query + 0x710u)
                           : *(const int32_t *)(uintptr_t)(query + 0x24u);
  int32_t *parent_arr = (int32_t *)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x50u));
  if (!parent_arr || start_node < 0 || start_node >= total || goal_node < 0 || goal_node >= total) {
    InterlockedIncrement(&g_stat_fallbacks);
    return false;
  }

  bool avoid_forbidden = (*(const int32_t *)(uintptr_t)(query + 0x3a4u) != 0);
  int32_t gcell = goal_node / HPA_LAYERS;
  uint64_t gkey = ((uint64_t)(uint32_t)((gcell % gv.width) >> 2) << 24) |
                  ((uint64_t)(uint32_t)((gcell / gv.width) >> 2) << 4) |
                  (uint64_t)(uint32_t)(goal_node % HPA_LAYERS) |
                  (avoid_forbidden ? (UINT64_C(1) << 63) : 0ULL);

  LARGE_INTEGER qpc0, qpc1, qpf;
  QueryPerformanceCounter(&qpc0);
  uint64_t now = GetTickCount64();
  uint32_t cur_pver = bf1_portals_version();

  AcquireSRWLockShared(&g_flow_lock);
  if (g_flow_grid_ptr != grid || g_flow_serial != gv.serial || g_flow_total_nodes != total) {
    ReleaseSRWLockShared(&g_flow_lock);
    flow_request_build_async(grid, gv.serial, goal_node, gkey, avoid_forbidden);
    InterlockedIncrement(&g_stat_fallbacks);
    return false;
  }

  int slot = -1;
  for (int i = 0; i < BF1_FLOW_CACHE_SLOTS; ++i) {
    if (g_flow_cache[i].valid && g_flow_cache[i].goal_key == gkey &&
        g_flow_cache[i].portal_version == cur_pver &&
        (now - g_flow_cache[i].built_ms) <= BF1_FLOW_FIELD_TTL_MS) {
      slot = i;
      break;
    }
  }

  if (slot < 0) {
    ReleaseSRWLockShared(&g_flow_lock);
    flow_request_build_async(grid, gv.serial, goal_node, gkey, avoid_forbidden);
    InterlockedIncrement(&g_stat_fallbacks);
    return false;
  }

  g_flow_cache[slot].last_used_ms = now;
  InterlockedIncrement(&g_stat_cache_hits);

  Bf1PortalTable portals;
  bf1_portals_get_snapshot(&portals);

  static _Thread_local int32_t trace_buf[BF1_FLOW_MAX_TRACE_STEPS];
  int32_t trace_len = 0;
  uint32_t bot_seed = (uint32_t)(start_node ^ (int32_t)(query >> 4));
  bool ok = flow_trace_path(&gv, &portals, g_flow_cache[slot].best_dir,
                            start_node, g_flow_cache[slot].goal_node,
                            avoid_forbidden, bot_seed,
                            trace_buf, BF1_FLOW_MAX_TRACE_STEPS, &trace_len);
  ReleaseSRWLockShared(&g_flow_lock);

  /* Validate traced steps against native closed-door edge filter if present */
  HpaEdgeFilterFn edge_cb = (HpaEdgeFilterFn)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x70u));
  void           *edge_ctx = (void *)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x78u));
  if (ok && edge_cb && trace_len > 1) {
    for (int32_t i = 1; i < trace_len; ++i) {
      int32_t u = trace_buf[i - 1], v = trace_buf[i];
      int32_t uc = u / HPA_LAYERS, vc = v / HPA_LAYERS;
      float p0[3] = { gv.origin_x + (float)(uc % gv.width) * gv.cell_size, gv.node_y[u],
                      gv.origin_z + (float)(uc / gv.width) * gv.cell_size };
      float p1[3] = { gv.origin_x + (float)(vc % gv.width) * gv.cell_size, gv.node_y[v],
                      gv.origin_z + (float)(vc / gv.width) * gv.cell_size };
      if (edge_cb(p0, p1, edge_ctx) == 0) {
        ok = false;
        break;
      }
    }
  }

  QueryPerformanceCounter(&qpc1);
  QueryPerformanceFrequency(&qpf);
  LONG64 us = (qpf.QuadPart > 0) ? ((qpc1.QuadPart - qpc0.QuadPart) * 1000000LL / qpf.QuadPart) : 0;

  if (ok && trace_len > 0) {
    parent_arr[trace_buf[0]] = -1;
    for (int32_t i = 1; i < trace_len; ++i) {
      parent_arr[trace_buf[i]] = trace_buf[i - 1];
    }
    *(int32_t *)(uintptr_t)(query + 0x24u) = trace_buf[trace_len - 1];
    *(int32_t *)(uintptr_t)(query + 0x38u) = trace_len;
    *(int32_t *)(uintptr_t)(query + 0x3cu) = 1;

    InterlockedIncrement(&g_stat_hits);
    InterlockedAdd64(&g_stat_total_us, us);
    *out_state = 1;
    return true;
  }

  InterlockedIncrement(&g_stat_fallbacks);
  return false;
}

void bf1_flow_nav_get_stats(Bf1FlowNavStats *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->hits         = (int32_t)InterlockedCompareExchange(&g_stat_hits, 0, 0);
  out->cache_builds = (int32_t)InterlockedCompareExchange(&g_stat_builds, 0, 0);
  out->cache_hits   = (int32_t)InterlockedCompareExchange(&g_stat_cache_hits, 0, 0);
  out->disk_hits    = (int32_t)InterlockedCompareExchange(&g_stat_disk_hits, 0, 0);
  out->disk_saves   = (int32_t)InterlockedCompareExchange(&g_stat_disk_saves, 0, 0);
  out->fallbacks    = (int32_t)InterlockedCompareExchange(&g_stat_fallbacks, 0, 0);
  out->total_us     = (int64_t)__atomic_load_n(&g_stat_total_us, __ATOMIC_RELAXED);
  AcquireSRWLockShared(&g_flow_lock);
  for (int i = 0; i < BF1_FLOW_CACHE_SLOTS; ++i) {
    if (g_flow_cache[i].valid) out->active_fields++;
  }
  ReleaseSRWLockShared(&g_flow_lock);
}
