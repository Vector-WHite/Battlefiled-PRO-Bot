#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include "bf1_flow_nav.h"
#include "bf1_hal.h"
#include "hpa_nav_core.h"

enum {
  BF1_FLOW_CACHE_SLOTS = 8,
  BF1_FLOW_FIELD_TTL_MS = 20000,
  BF1_FLOW_MAX_TRACE_STEPS = 4096,
  BF1_FLOW_DIR_NONE = 0xFFu,
  BF1_FLOW_DIR_GOAL = 0xFEu
};

/* Packed 1-byte downhill pointer:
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
  uint64_t built_ms;
  uint64_t last_used_ms;
  uint8_t *best_dir; /* [total_nodes] */
} Bf1FlowField;

typedef struct {
  int32_t node;
  float   dist;
} Bf1FlowHeapItem;

static bool          g_flow_crowd_spread = true;
static SRWLOCK       g_flow_lock         = SRWLOCK_INIT;
static Bf1Addr       g_flow_grid_ptr     = 0;
static uint32_t      g_flow_serial       = 0;
static int32_t       g_flow_total_nodes  = 0;
static Bf1FlowField  g_flow_cache[BF1_FLOW_CACHE_SLOTS];

/* Shared scratch buffers for reverse Dijkstra (guarded by exclusive g_flow_lock) */
static float           *g_build_dist     = NULL;
static Bf1FlowHeapItem *g_build_heap     = NULL;
static int32_t          g_build_heap_cap = 0;

static volatile LONG   g_stat_hits       = 0;
static volatile LONG   g_stat_builds     = 0;
static volatile LONG   g_stat_cache_hits = 0;
static volatile LONG   g_stat_fallbacks  = 0;
static volatile LONG64 g_stat_total_us   = 0;

static inline bool flow_node_walkable(const Bf1NavGridView *gv, int32_t nid, bool avoid_forbidden) {
  uint8_t f = gv->node_flags[nid];
  if ((f & 1u) == 0) return false;
  if (avoid_forbidden && (f & 2u) != 0) return false;
  return true;
}

/* Native-parity forward neighbor lookup from u along direction dir (0..7),
 * matching hpa_nav_core.h / FUN_18001bae0 + FUN_180019270. */
static int32_t flow_step_walk(const Bf1NavGridView *gv, int32_t u, uint8_t dir, bool avoid_forbidden) {
  uint8_t wm = gv->walk_edge_mask[u];
  uint8_t bit = (uint8_t)(1u << dir);
  if ((wm & bit) == 0) return -1;
  if (gv->edge_block_mask && (gv->edge_block_mask[u] & bit) != 0) return -1;

  /* Anti-corner-cutting for diagonal directions (1, 3, 5, 7) */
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
  float best_dy = 1.65f; /* native step height tolerance */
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

static bool flow_build_field(const Bf1NavGridView *gv, int32_t goal_node,
                             bool avoid_forbidden, uint8_t *out_best_dir,
                             float *dist_buf, Bf1FlowHeapItem *heap, int32_t heap_cap) {
  int32_t total = gv->width * gv->height * HPA_LAYERS;
  if (goal_node < 0 || goal_node >= total || !flow_node_walkable(gv, goal_node, avoid_forbidden)) {
    return false;
  }

  for (int32_t i = 0; i < total; ++i) {
    dist_buf[i] = FLT_MAX;
    out_best_dir[i] = BF1_FLOW_DIR_NONE;
  }

  int32_t heap_sz = 0;
  dist_buf[goal_node] = 0.0f;
  out_best_dir[goal_node] = BF1_FLOW_DIR_GOAL;
  heap_push(heap, &heap_sz, heap_cap, goal_node, 0.0f);

  const float cs = gv->cell_size;
  const float climb_pen = 8.0f;

  while (heap_sz > 0) {
    Bf1FlowHeapItem cur = heap_pop(heap, &heap_sz);
    int32_t u = cur.node;
    if (cur.dist > dist_buf[u]) continue;

    int32_t ucell = u / HPA_LAYERS;
    int32_t ux = ucell % gv->width;
    int32_t uz = ucell / gv->width;
    uint8_t ulayer = (uint8_t)(u % HPA_LAYERS);

    /* Expand to all 8 neighboring 2D cells and check reverse forward-validity (v -> u) */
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

        /* Check normal walk v -> u */
        float nd = cur.dist + step_cost;
        if (nd < dist_buf[v] && flow_step_walk(gv, v, fwd_dir, avoid_forbidden) == u) {
          dist_buf[v] = nd;
          out_best_dir[v] = flow_pack_dir(fwd_dir, false, ulayer);
          heap_push(heap, &heap_sz, heap_cap, v, nd);
          continue;
        }

        /* Check 4-dir climb v -> u for orthogonal directions (0,2,4,6) */
        if ((fwd_dir & 1u) == 0 && gv->climb_mask) {
          uint8_t cidx = (uint8_t)(fwd_dir >> 1);
          float cd = cur.dist + step_cost + climb_pen;
          if (cd < dist_buf[v] && flow_step_climb(gv, v, cidx, avoid_forbidden) == u) {
            dist_buf[v] = cd;
            out_best_dir[v] = flow_pack_dir(fwd_dir, true, ulayer);
            heap_push(heap, &heap_sz, heap_cap, v, cd);
          }
        }
      }
    }
  }
  return true;
}

static bool flow_trace_path(const Bf1NavGridView *gv, const uint8_t *best_dir,
                            int32_t start_node, int32_t goal_node,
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

    uint8_t dir = packed & 7u;
    bool is_climb = (packed & 8u) != 0;
    uint8_t target_layer = (packed >> 4) & 7u;

    /* Optional slight lateral dispersion for skirmish-line spread on wide open ground */
    int32_t next = -1;
    if (g_flow_crowd_spread && !is_climb && len > 2 && ((len + (int32_t)bot_seed) & 7) == 0) {
      uint8_t alt_dir = (uint8_t)((dir + (((bot_seed >> 3) & 1u) ? 1u : 7u)) & 7u);
      int32_t cand = flow_step_walk(gv, cur, alt_dir, avoid_forbidden);
      if (cand >= 0 && best_dir[cand] != BF1_FLOW_DIR_NONE && best_dir[cand] != BF1_FLOW_DIR_GOAL) {
        /* Only accept lateral step if its own downhill doesn't immediately bounce back */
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
  free(g_build_dist);
  free(g_build_heap);
  g_build_dist = NULL;
  g_build_heap = NULL;
  g_build_heap_cap = 0;
  g_flow_total_nodes = new_total_nodes;

  if (new_total_nodes > 0) {
    g_build_dist = (float *)malloc((size_t)new_total_nodes * sizeof(float));
    g_build_heap_cap = new_total_nodes;
    g_build_heap = (Bf1FlowHeapItem *)malloc((size_t)g_build_heap_cap * sizeof(Bf1FlowHeapItem));
  }
}

void bf1_flow_nav_init(const Bf1ProBotConfig *cfg) {
  g_flow_crowd_spread = cfg ? cfg->hpa_nav_crowd_spread : true;
}

void bf1_flow_nav_shutdown(void) {
  AcquireSRWLockExclusive(&g_flow_lock);
  flow_reset_cache_locked(0);
  g_flow_grid_ptr = 0;
  g_flow_serial = 0;
  ReleaseSRWLockExclusive(&g_flow_lock);
}

bool bf1_flow_nav_solve_grid(const Bf1NavGridView *gv,
                             int32_t start_node, int32_t goal_node,
                             int32_t *out_path, int32_t max_out, int32_t *out_len) {
  if (!gv || !out_path || !out_len || max_out <= 0) return false;
  int32_t total = gv->width * gv->height * HPA_LAYERS;
  if (total <= 0) return false;

  uint8_t *best_dir = (uint8_t *)malloc((size_t)total);
  float   *dist_buf = (float *)malloc((size_t)total * sizeof(float));
  Bf1FlowHeapItem *heap = (Bf1FlowHeapItem *)malloc((size_t)total * sizeof(Bf1FlowHeapItem));
  bool ok = false;
  if (best_dir && dist_buf && heap) {
    if (flow_build_field(gv, goal_node, false, best_dir, dist_buf, heap, total)) {
      ok = flow_trace_path(gv, best_dir, start_node, goal_node, false, 0u, out_path, max_out, out_len);
    }
  }
  free(heap);
  free(dist_buf);
  free(best_dir);
  return ok;
}

bool bf1_flow_nav_try_step(Bf1Addr query, int32_t *out_state) {
  if (!query || !out_state) return false;

  /* Vehicle queries and custom edge filters fall back cleanly to HPA* / native */
  bool vehicle_mode = (*(const int32_t *)(uintptr_t)(query + 0x80u) != 0);
  Bf1Addr edge_cb   = *(const Bf1Addr *)(uintptr_t)(query + 0x70u);
  if (vehicle_mode || edge_cb != 0) {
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

  AcquireSRWLockExclusive(&g_flow_lock);
  if (g_flow_grid_ptr != grid || g_flow_serial != gv.serial || g_flow_total_nodes != total) {
    flow_reset_cache_locked(total);
    g_flow_grid_ptr = grid;
    g_flow_serial   = gv.serial;
  }

  int slot = -1;
  int lru  = 0;
  for (int i = 0; i < BF1_FLOW_CACHE_SLOTS; ++i) {
    if (g_flow_cache[i].valid && g_flow_cache[i].goal_key == gkey &&
        (now - g_flow_cache[i].built_ms) <= BF1_FLOW_FIELD_TTL_MS) {
      slot = i;
      break;
    }
    if (!g_flow_cache[i].valid) {
      lru = i;
    } else if (g_flow_cache[i].last_used_ms < g_flow_cache[lru].last_used_ms) {
      lru = i;
    }
  }

  if (slot >= 0) {
    g_flow_cache[slot].last_used_ms = now;
    InterlockedIncrement(&g_stat_cache_hits);
  } else {
    slot = lru;
    Bf1FlowField *f = &g_flow_cache[slot];
    if (!f->best_dir) {
      f->best_dir = (uint8_t *)malloc((size_t)total);
    }
    if (!f->best_dir || !g_build_dist || !g_build_heap ||
        !flow_build_field(&gv, goal_node, avoid_forbidden, f->best_dir,
                          g_build_dist, g_build_heap, g_build_heap_cap)) {
      f->valid = false;
      ReleaseSRWLockExclusive(&g_flow_lock);
      InterlockedIncrement(&g_stat_fallbacks);
      return false;
    }
    f->valid        = true;
    f->goal_key     = gkey;
    f->goal_node    = goal_node;
    f->built_ms     = now;
    f->last_used_ms = now;
    InterlockedIncrement(&g_stat_builds);
  }

  static _Thread_local int32_t trace_buf[BF1_FLOW_MAX_TRACE_STEPS];
  int32_t trace_len = 0;
  uint32_t bot_seed = (uint32_t)(start_node ^ (int32_t)(query >> 4));
  bool ok = flow_trace_path(&gv, g_flow_cache[slot].best_dir,
                            start_node, g_flow_cache[slot].goal_node,
                            avoid_forbidden, bot_seed,
                            trace_buf, BF1_FLOW_MAX_TRACE_STEPS, &trace_len);
  ReleaseSRWLockExclusive(&g_flow_lock);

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
  out->fallbacks    = (int32_t)InterlockedCompareExchange(&g_stat_fallbacks, 0, 0);
  out->total_us     = (int64_t)__atomic_load_n(&g_stat_total_us, __ATOMIC_RELAXED);
  AcquireSRWLockShared(&g_flow_lock);
  for (int i = 0; i < BF1_FLOW_CACHE_SLOTS; ++i) {
    if (g_flow_cache[i].valid) out->active_fields++;
  }
  ReleaseSRWLockShared(&g_flow_lock);
}
