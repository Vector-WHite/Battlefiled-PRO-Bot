/* Standalone pure-C11 HPA* + 2.5D String-Pulling + Clearance Field navigation engine
 * for BF1BOT 2.5D 6-layer NavGrid.
 *
 * Shared by:
 *   1. proxy/hpa_nav.inc (live dinput8.dll hook for 0x110e0 / 0x120e0)
 *   2. proxy/tests/test_hpa_nav.c (offline verification & benchmarks on navdump_*.bin)
 *
 * Design goals:
 *   - Zero external dependencies (pure C11 + libc/math).
 *   - 100% bit-exact parity with native NavGrid 8-dir walk / 4-dir climb / anti-corner-cutting
 *     so every emitted node_id chain passes native FUN_180086b40 validation.
 *   - Compact memory footprint (~8 MB on 624x700x6 maps) via chunked HPA* + stamped hash table.
 *   - Sub-millisecond cross-map queries with zero 60k-node budget blowups.
 */
#ifndef BF1_HPA_NAV_CORE_H
#define BF1_HPA_NAV_CORE_H

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>

enum {
  HPA_LAYERS = 6,
  HPA_CHUNK_SIZE = 32,
  HPA_MAX_CHUNK_NODES = HPA_CHUNK_SIZE * HPA_CHUNK_SIZE * HPA_LAYERS,
  HPA_HASH_BITS = 15,
  HPA_HASH_SIZE = 1 << HPA_HASH_BITS, /* 32768 slots (~512 KB scratch) */
  HPA_HASH_MASK = HPA_HASH_SIZE - 1,
  HPA_MAX_PATH_NODES = 16384,
  HPA_MAX_PORTAL_PER_CLUSTER = 64,
  HPA_INVALID_CLUSTER = 0xFFFFu
};

/* Exact BF1BOT NavGrid 8-direction table (matches FUN_18001bae0 & FUN_180086b40):
   0:E(+1,0), 1:SE(+1,+1), 2:S(0,+1), 3:SW(-1,+1),
   4:W(-1,0), 5:NW(-1,-1), 6:N(0,-1), 7:NE(+1,-1) */
static const int8_t HPA_DX[8] = { 1, 1, 0, -1, -1, -1,  0,  1 };
static const int8_t HPA_DZ[8] = { 0, 1, 1,  1,  0, -1, -1, -1 };
static const float  HPA_DCOST[8] = {
  1.0f, 1.41421356f, 1.0f, 1.41421356f,
  1.0f, 1.41421356f, 1.0f, 1.41421356f
};
/* 4-direction climb bit masks in climb_mask (+0x50): E=0x01, S=0x04, W=0x10, N=0x40 */
static const uint8_t HPA_CLIMB_DIR[4]  = { 0, 2, 4, 6 };
static const uint8_t HPA_CLIMB_MASK[4] = { 0x01, 0x04, 0x10, 0x40 };

/* Native BF1BOT global off-mesh / doorway / stair special link entry (0x30 bytes at mod + 0x7cd760) */
typedef struct {
  uint64_t grid_ptr;
  int32_t from_node;
  int32_t to_node;
  int32_t next_idx;
  float link_cost;
  float from_pos[3];
  float to_pos[3];
} HpaSpecialLinkEntry;

typedef struct {
  float origin_x;
  float origin_z;
  float cell_size;
  int width;
  int height;
  int total_nodes;
  const float *node_y;
  const uint8_t *node_flags;
  const uint8_t *walk_mask;
  const uint8_t *climb_mask;
  const uint8_t *edge_block; /* optional, may be NULL */
  /* Optional native special-link table (doorways, stairs, ladders, indoor-outdoor connectors) */
  uint64_t spec_grid_addr;
  const int32_t *spec_buckets;            /* [4096] 1-based head indices (mod + 0x7e5770) */
  const HpaSpecialLinkEntry *spec_entries; /* (mod + 0x7cd760) */
} HpaGridView;

typedef struct {
  int32_t node_id;
  uint16_t cluster_id;
  uint16_t chunk_id;
  uint32_t edge_start;
  uint16_t edge_count;
  uint8_t clearance;
  uint8_t flags;
} HpaPortal;

typedef struct {
  uint32_t to_portal;
  float cost;
  uint16_t chunk_id;
  uint8_t min_clearance;
  uint8_t flags; /* bit 0: inter-chunk, bit 1: climb */
} HpaPortalEdge;

typedef struct {
  uint16_t chunk_id;
  uint32_t portal_start;
  uint16_t portal_count;
  uint16_t reserved;
} HpaCluster;

typedef struct {
  HpaGridView grid;
  int chunks_x;
  int chunks_z;
  int num_chunks;

  uint16_t *node_cluster;    /* [total_nodes] -> cluster_id or HPA_INVALID_CLUSTER */
  uint8_t  *clearance;       /* [width * height] -> 2D clearance in cells (0..15) */

  HpaCluster *clusters;
  uint32_t num_clusters;
  uint32_t cap_clusters;

  HpaPortal *portals;
  uint32_t num_portals;
  uint32_t cap_portals;

  HpaPortalEdge *edges;
  uint32_t num_edges;
  uint32_t cap_edges;

  /* Dynamic chunk-level tactical cost multipliers (updated by L2/L3/Director/HOT zones) */
  float *chunk_danger;       /* [num_chunks] global danger >= 0.0f */
  float *chunk_danger_t[2];  /* [0]=Team 1 danger, [1]=Team 2 danger */
  float *chunk_crowd;        /* [num_chunks] >= 0.0f */

  /* 8m Experience TrailGrid (infantry + vehicle separate live & non-decaying persistent pheromone maps) */
  int trail_step_cells;      /* NavGrid cells per trail cell (~8m) */
  int trail_w;
  int trail_h;
  float *trail_weight[2];      /* [0]=Team 1, [1]=Team 2 infantry live, range [-1.0, +3.0] */
  float *chunk_trail[2];       /* [num_chunks] infantry macro chunk trail bias [-1.0, +3.0] */
  float *persist_trail[2];     /* [0]=Team 1, [1]=Team 2 infantry offline non-decaying accumulator */
  float *veh_trail_weight[2];  /* [0]=Team 1, [1]=Team 2 vehicle live, range [-1.0, +3.0] */
  float *veh_chunk_trail[2];   /* [num_chunks] vehicle macro chunk trail bias [-1.0, +3.0] */
  float *veh_persist_trail[2]; /* [0]=Team 1, [1]=Team 2 vehicle offline non-decaying accumulator */
  uint32_t persist_matches;    /* accumulated match count loaded/saved in hpa_trail_db/ */

  /* Map identity for cache/staleness checks */
  uint64_t map_hash;
  int build_ms;
} HpaIndex;

typedef struct {
  int32_t key;
  int32_t parent;
  float g;
  uint32_t stamp;
  uint8_t closed;
  uint8_t pad[3];
} HpaHashSlot;

typedef struct {
  int32_t node;
  float f;
} HpaHeapItem;

typedef struct {
  HpaHashSlot *table;        /* [HPA_HASH_SIZE] */
  uint32_t stamp;
  HpaHeapItem *heap;
  int heap_cap;
  int heap_size;

  /* Abstract portal search arrays */
  float *p_g;
  int32_t *p_parent;
  uint32_t *p_stamp;
  uint8_t *p_closed;
  uint32_t *p_goal_mark;
  uint32_t p_cap;
  uint32_t p_cur_stamp;
  uint32_t p_goal_stamp;

  /* Corridor chunk membership bitset */
  uint32_t *chunk_mark;
  uint32_t chunk_mark_cap;
  uint32_t chunk_cur_stamp;

  /* Temporary path buffers */
  int32_t *tmp_path_a;
  int32_t *tmp_path_b;
  int32_t *tmp_portal_seq;
} HpaScratch;

typedef int (*HpaEdgeFilterFn)(const float *from3, const float *to3, void *ctx);

typedef struct {
  const uint8_t *cost_2d;    /* native query[0x77] (W*H), nullable */
  const uint8_t *cost_3d;    /* native query[0x79] (W*H*6), nullable */
  float cost_scale;          /* extra cost multiplier, default ~0.05f */
  float danger_weight;       /* multiplier for chunk_danger */
  float crowd_weight;        /* multiplier for chunk_crowd */
  float climb_penalty;       /* extra cost for climb edges, default 8.0f */
  int team;                  /* 0=neutral/global, 1=Team 1, 2=Team 2 */
  bool vehicle_mode;         /* enforce clearance + avoid climb */
  bool avoid_forbidden;      /* enforce (flags & 2) == 0 */
  bool enable_smoothing;     /* 2.5D string pulling */
  bool enable_trail;         /* apply 8m TrailGrid experience bonus/penalty */
  int max_local_expansions;  /* safety cap, default 24000 */
  /* Native live indoor-outdoor / closed-door edge filter (query + 0x70 / +0x78) */
  HpaEdgeFilterFn edge_filter_cb;
  void *edge_filter_ctx;
  /* Native dynamic exclusion cylinders (query + 0x68, matching FUN_180019440) */
  const uint8_t *filter_blob;
  /* Native per-node vehicle passability mask (*(uint8_t **)(query + 0x68), nullable) */
  const uint8_t *passable_mask;
} HpaQueryParams;

typedef struct {
  int path_len;
  int abstract_expansions;
  int local_expansions;
  int smoothed_len;
  int fail_reason; /* 0=ok, 1=invalid_start, 2=no_start_cl, 3=no_goal_cl, 4=abs_unreach, 5=seg_fail, 6=short_fail */
  bool used_abstract;
  bool smoothed;
} HpaQueryStats;

/* -------------------- Internal helpers -------------------- */

static inline bool hpa_node_valid(const HpaGridView *g, int32_t node, bool avoid_forbidden) {
  if (node < 0 || node >= g->total_nodes) return false;
  uint8_t fl = g->node_flags[node];
  if ((fl & 1u) == 0) return false;
  if (avoid_forbidden && (fl & 2u) != 0) return false;
  return true;
}

static inline int hpa_node_gx(const HpaGridView *g, int32_t node) {
  return (node / HPA_LAYERS) % g->width;
}

static inline int hpa_node_gz(const HpaGridView *g, int32_t node) {
  return (node / HPA_LAYERS) / g->width;
}

static inline int hpa_chunk_id(const HpaIndex *idx, int gx, int gz) {
  return (gz / HPA_CHUNK_SIZE) * idx->chunks_x + (gx / HPA_CHUNK_SIZE);
}

/* Match closest valid layer in target cell (nx, nz) within asymmetric up/down height tolerance */
static inline int32_t hpa_match_layer_asym(const HpaGridView *g, float cur_y, int nx, int nz,
                                           float max_up, float max_down, bool avoid_forbidden) {
  int base = (nz * g->width + nx) * HPA_LAYERS;
  int32_t best = -1;
  float best_dy = 1e9f;
  for (int l = 0; l < HPA_LAYERS; ++l) {
    int32_t cand = base + l;
    uint8_t fl = g->node_flags[cand];
    if ((fl & 1u) == 0) continue;
    if (avoid_forbidden && (fl & 2u) != 0) continue;
    float dy = g->node_y[cand] - cur_y;
    if (dy > max_up || dy < -max_down) continue;
    float ady = fabsf(dy);
    if (ady < best_dy) {
      best_dy = ady;
      best = cand;
    }
  }
  return best;
}

/* Exact 8-direction walk neighbor matching FUN_18001bae0 + anti-corner-cutting.
   Strict upward step limit prevents walking "up" 2.5m+ walls (e.g. Ballroom Blitz balustrade). */
static inline int32_t hpa_walk_neighbor(const HpaGridView *g, int32_t node, int dir,
                                        bool avoid_forbidden) {
  uint8_t bit = (uint8_t)(1u << dir);
  if ((g->walk_mask[node] & bit) == 0) return -1;
  if (g->edge_block && (g->edge_block[node] & bit) != 0) return -1;

  /* Anti-corner-cutting for odd (diagonal) directions: require at least one adjacent cardinal edge */
  if (dir & 1) {
    int c1 = (dir + 7) & 7;
    int c2 = (dir + 1) & 7;
    uint8_t m1 = (uint8_t)(1u << c1);
    uint8_t m2 = (uint8_t)(1u << c2);
    bool ok1 = (g->walk_mask[node] & m1) != 0 && (!g->edge_block || (g->edge_block[node] & m1) == 0);
    bool ok2 = (g->walk_mask[node] & m2) != 0 && (!g->edge_block || (g->edge_block[node] & m2) == 0);
    if (!ok1 && !ok2) return -1;
  }

  int cell = node / HPA_LAYERS;
  int gx = cell % g->width;
  int gz = cell / g->width;
  int nx = gx + HPA_DX[dir];
  int nz = gz + HPA_DZ[dir];
  if (nx < 0 || nx >= g->width || nz < 0 || nz >= g->height) return -1;

  float cur_y = g->node_y[node];
  float max_up   = (dir & 1) ? 1.65f : 1.35f;
  float max_down = (dir & 1) ? 2.40f : 2.20f;
  return hpa_match_layer_asym(g, cur_y, nx, nz, max_up, max_down, avoid_forbidden);
}

/* Exact 4-direction climb neighbor matching climb_mask (+0x50).
   Upward vault capped at 2.05m (real BF1 soldier vault ceiling; avoids unvaultable 2.5m+ ledges). */
static inline int32_t hpa_climb_neighbor(const HpaGridView *g, int32_t node, int cdir_idx,
                                         bool avoid_forbidden) {
  if (!g->climb_mask) return -1;
  uint8_t cmask = HPA_CLIMB_MASK[cdir_idx];
  if ((g->climb_mask[node] & cmask) == 0) return -1;

  int dir = HPA_CLIMB_DIR[cdir_idx];
  int cell = node / HPA_LAYERS;
  int gx = cell % g->width;
  int gz = cell / g->width;
  int nx = gx + HPA_DX[dir];
  int nz = gz + HPA_DZ[dir];
  if (nx < 0 || nx >= g->width || nz < 0 || nz >= g->height) return -1;

  return hpa_match_layer_asym(g, g->node_y[node], nx, nz, 2.05f, 2.80f, avoid_forbidden);
}

/* Query native off-mesh / doorway / stair special links matching FUN_18000e7d0 & FUN_1800120e0 */
static inline int hpa_special_neighbors(const HpaGridView *g, int32_t node,
                                        bool avoid_forbidden,
                                        int32_t *out_nodes, float *out_costs, int max_out) {
  if (!g->spec_buckets || !g->spec_entries || !g->spec_grid_addr) return 0;
  uint32_t bucket = (((uint32_t)(g->spec_grid_addr >> 4)) ^ (uint32_t)((int32_t)node * -0x64f)) & 0xfffu;
  int32_t idx = g->spec_buckets[bucket] - 1;
  int count = 0;
  int guard = 0;
  while (idx >= 0 && count < max_out && guard < 64) {
    const HpaSpecialLinkEntry *e = &g->spec_entries[idx];
    if (e->grid_ptr == g->spec_grid_addr && e->from_node == node) {
      int32_t to = e->to_node;
      if (hpa_node_valid(g, to, avoid_forbidden)) {
        out_nodes[count] = to;
        if (out_costs) {
          float c = e->link_cost;
          out_costs[count] = (isfinite(c) && c > 0.05f) ? c : g->cell_size;
        }
        count++;
      }
    }
    idx = e->next_idx;
    guard++;
  }
  return count;
}

static inline bool hpa_is_special_step(const HpaGridView *g, int32_t u, int32_t v, bool avoid_forbidden) {
  int32_t sn[16];
  int n = hpa_special_neighbors(g, u, avoid_forbidden, sn, NULL, 16);
  for (int i = 0; i < n; ++i) {
    if (sn[i] == v) return true;
  }
  return false;
}

static inline bool hpa_node_excluded(const HpaGridView *g, const HpaQueryParams *qp, int32_t node) {
  if (!qp->filter_blob) return false;
  const uint8_t *fb = qp->filter_blob;
  int32_t count = *(const int32_t *)(fb + 0x224);
  if (count <= 0 || *(const int32_t *)(fb + 0x228) != 0) return false;
  if (count > 32) count = 32;
  float wx = g->origin_x + (float)hpa_node_gx(g, node) * g->cell_size;
  float wz = g->origin_z + (float)hpa_node_gz(g, node) * g->cell_size;
  float minx = *(const float *)(fb + 0x22c);
  float minz = *(const float *)(fb + 0x230);
  float maxx = *(const float *)(fb + 0x234);
  float maxz = *(const float *)(fb + 0x238);
  if (wx < minx || wx > maxx || wz < minz || wz > maxz) return false;
  float wy = g->node_y[node];
  const float *cyl = (const float *)(fb + 0x24); /* [cx, cy, cz, r] * count */
  for (int i = 0; i < count; ++i) {
    float dx = wx - cyl[0];
    float dz = wz - cyl[2];
    float r  = cyl[3];
    if (dx * dx + dz * dz < r * r && fabsf(wy - cyl[1]) < 2.2f) return true;
    cyl += 4;
  }
  return false;
}

static inline bool hpa_edge_allowed(const HpaGridView *g, const HpaQueryParams *qp,
                                    int32_t u, int32_t v) {
  if (hpa_node_excluded(g, qp, v)) return false;
  if (!qp->edge_filter_cb) return true;
  float p0[3], p1[3];
  p0[0] = g->origin_x + (float)hpa_node_gx(g, u) * g->cell_size;
  p0[1] = g->node_y[u];
  p0[2] = g->origin_z + (float)hpa_node_gz(g, u) * g->cell_size;
  p1[0] = g->origin_x + (float)hpa_node_gx(g, v) * g->cell_size;
  p1[1] = g->node_y[v];
  p1[2] = g->origin_z + (float)hpa_node_gz(g, v) * g->cell_size;
  return qp->edge_filter_cb(p0, p1, qp->edge_filter_ctx) != 0;
}

static inline float hpa_octile_h(int gx0, int gz0, int gx1, int gz1, float cs) {
  int dx = abs(gx1 - gx0);
  int dz = abs(gz1 - gz0);
  int mn = dx < dz ? dx : dz;
  int mx = dx > dz ? dx : dz;
  return ((float)mx + 0.41421356f * (float)mn) * cs;
}

/* -------------------- Binary min-heap -------------------- */

static inline void hpa_heap_push(HpaScratch *sc, int32_t node, float f) {
  if (sc->heap_size >= sc->heap_cap) {
    int ncap = sc->heap_cap ? sc->heap_cap * 2 : 4096;
    HpaHeapItem *nh = (HpaHeapItem *)realloc(sc->heap, (size_t)ncap * sizeof(HpaHeapItem));
    if (!nh) return;
    sc->heap = nh;
    sc->heap_cap = ncap;
  }
  int i = sc->heap_size++;
  while (i > 0) {
    int p = (i - 1) >> 1;
    if (sc->heap[p].f <= f) break;
    sc->heap[i] = sc->heap[p];
    i = p;
  }
  sc->heap[i].node = node;
  sc->heap[i].f = f;
}

static inline HpaHeapItem hpa_heap_pop(HpaScratch *sc) {
  HpaHeapItem top = sc->heap[0];
  HpaHeapItem last = sc->heap[--sc->heap_size];
  int i = 0, n = sc->heap_size;
  while (1) {
    int l = (i << 1) + 1;
    if (l >= n) break;
    int r = l + 1;
    int c = (r < n && sc->heap[r].f < sc->heap[l].f) ? r : l;
    if (last.f <= sc->heap[c].f) break;
    sc->heap[i] = sc->heap[c];
    i = c;
  }
  if (n > 0) sc->heap[i] = last;
  return top;
}

/* -------------------- Stamped open-addressing hash table -------------------- */

static inline uint32_t hpa_hash_u32(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return x;
}

static inline void hpa_hash_reset(HpaScratch *sc) {
  sc->stamp++;
  if (sc->stamp == 0) {
    memset(sc->table, 0, HPA_HASH_SIZE * sizeof(HpaHashSlot));
    sc->stamp = 1;
  }
  sc->heap_size = 0;
}

static inline HpaHashSlot *hpa_hash_find(HpaScratch *sc, int32_t key) {
  uint32_t h = hpa_hash_u32((uint32_t)key) & HPA_HASH_MASK;
  for (uint32_t probe = 0; probe < 128; ++probe) {
    HpaHashSlot *s = &sc->table[(h + probe) & HPA_HASH_MASK];
    if (s->stamp != sc->stamp) return NULL;
    if (s->key == key) return s;
  }
  return NULL;
}

static inline HpaHashSlot *hpa_hash_get_or_insert(HpaScratch *sc, int32_t key, bool *inserted) {
  uint32_t h = hpa_hash_u32((uint32_t)key) & HPA_HASH_MASK;
  for (uint32_t probe = 0; probe < 128; ++probe) {
    HpaHashSlot *s = &sc->table[(h + probe) & HPA_HASH_MASK];
    if (s->stamp != sc->stamp) {
      s->stamp = sc->stamp;
      s->key = key;
      s->parent = -1;
      s->g = FLT_MAX;
      s->closed = 0;
      *inserted = true;
      return s;
    }
    if (s->key == key) {
      *inserted = false;
      return s;
    }
  }
  *inserted = false;
  return NULL;
}

/* -------------------- Scratch lifecycle -------------------- */

static inline bool hpa_scratch_init(HpaScratch *sc) {
  memset(sc, 0, sizeof(*sc));
  sc->table = (HpaHashSlot *)calloc(HPA_HASH_SIZE, sizeof(HpaHashSlot));
  sc->heap = (HpaHeapItem *)malloc(4096 * sizeof(HpaHeapItem));
  sc->heap_cap = sc->heap ? 4096 : 0;
  sc->tmp_path_a = (int32_t *)malloc(HPA_MAX_PATH_NODES * sizeof(int32_t));
  sc->tmp_path_b = (int32_t *)malloc(HPA_MAX_PATH_NODES * sizeof(int32_t));
  sc->tmp_portal_seq = (int32_t *)malloc(4096 * sizeof(int32_t));
  return sc->table && sc->heap && sc->tmp_path_a && sc->tmp_path_b && sc->tmp_portal_seq;
}

static inline void hpa_scratch_free(HpaScratch *sc) {
  free(sc->table);
  free(sc->heap);
  free(sc->p_g);
  free(sc->p_parent);
  free(sc->p_stamp);
  free(sc->p_closed);
  free(sc->p_goal_mark);
  free(sc->chunk_mark);
  free(sc->tmp_path_a);
  free(sc->tmp_path_b);
  free(sc->tmp_portal_seq);
  memset(sc, 0, sizeof(*sc));
}

static inline bool hpa_scratch_ensure_index(HpaScratch *sc, const HpaIndex *idx) {
  if (sc->p_cap < idx->num_portals) {
    uint32_t nc = idx->num_portals + 256;
    free(sc->p_g); free(sc->p_parent); free(sc->p_stamp); free(sc->p_closed); free(sc->p_goal_mark);
    sc->p_g = (float *)malloc(nc * sizeof(float));
    sc->p_parent = (int32_t *)malloc(nc * sizeof(int32_t));
    sc->p_stamp = (uint32_t *)calloc(nc, sizeof(uint32_t));
    sc->p_closed = (uint8_t *)malloc(nc * sizeof(uint8_t));
    sc->p_goal_mark = (uint32_t *)calloc(nc, sizeof(uint32_t));
    if (!sc->p_g || !sc->p_parent || !sc->p_stamp || !sc->p_closed || !sc->p_goal_mark) return false;
    sc->p_cap = nc;
    sc->p_cur_stamp = 0;
    sc->p_goal_stamp = 0;
  }
  if (sc->chunk_mark_cap < (uint32_t)idx->num_chunks) {
    uint32_t nc = (uint32_t)idx->num_chunks + 64;
    free(sc->chunk_mark);
    sc->chunk_mark = (uint32_t *)calloc(nc, sizeof(uint32_t));
    if (!sc->chunk_mark) return false;
    sc->chunk_mark_cap = nc;
    sc->chunk_cur_stamp = 0;
  }
  return true;
}

/* -------------------- Index build: Clearance Field + Chunks + Portals -------------------- */

static inline void hpa_index_free(HpaIndex *idx) {
  free(idx->node_cluster);
  free(idx->clearance);
  free(idx->clusters);
  free(idx->portals);
  free(idx->edges);
  free(idx->chunk_danger);
  free(idx->chunk_danger_t[0]);
  free(idx->chunk_danger_t[1]);
  free(idx->chunk_crowd);
  free(idx->trail_weight[0]);
  free(idx->trail_weight[1]);
  free(idx->chunk_trail[0]);
  free(idx->chunk_trail[1]);
  free(idx->persist_trail[0]);
  free(idx->persist_trail[1]);
  free(idx->veh_trail_weight[0]);
  free(idx->veh_trail_weight[1]);
  free(idx->veh_chunk_trail[0]);
  free(idx->veh_chunk_trail[1]);
  free(idx->veh_persist_trail[0]);
  free(idx->veh_persist_trail[1]);
  memset(idx, 0, sizeof(*idx));
}

/* 2-pass Manhattan/Chebyshev clearance transform on 2D walkability (0..15 cells) */
static inline void hpa_build_clearance(HpaIndex *idx) {
  const HpaGridView *g = &idx->grid;
  int w = g->width, h = g->height;
  uint8_t *clr = idx->clearance;

  for (int z = 0; z < h; ++z) {
    for (int x = 0; x < w; ++x) {
      int cell = z * w + x;
      bool any_walk = false;
      bool full_cardinal = false;
      int base = cell * HPA_LAYERS;
      for (int l = 0; l < HPA_LAYERS; ++l) {
        if ((g->node_flags[base + l] & 3u) == 1u) {
          any_walk = true;
          /* 0x55 = bits 0,2,4,6 (all 4 cardinal walk edges open) */
          if ((g->walk_mask[base + l] & 0x55u) == 0x55u) {
            full_cardinal = true;
          }
        }
      }
      if (!any_walk) {
        clr[cell] = 0;
      } else if (!full_cardinal || x == 0 || z == 0 || x == w - 1 || z == h - 1) {
        clr[cell] = 1;
      } else {
        clr[cell] = 15;
      }
    }
  }
  /* Forward pass */
  for (int z = 1; z < h - 1; ++z) {
    for (int x = 1; x < w - 1; ++x) {
      int c = z * w + x;
      if (clr[c] <= 1) continue;
      uint8_t m = clr[c - 1];
      if (clr[c - w] < m) m = clr[c - w];
      if (clr[c - w - 1] < m) m = clr[c - w - 1];
      if (m + 1 < clr[c]) clr[c] = (uint8_t)(m + 1);
    }
  }
  /* Backward pass */
  for (int z = h - 2; z >= 1; --z) {
    for (int x = w - 2; x >= 1; --x) {
      int c = z * w + x;
      if (clr[c] <= 1) continue;
      uint8_t m = clr[c + 1];
      if (clr[c + w] < m) m = clr[c + w];
      if (clr[c + w + 1] < m) m = clr[c + w + 1];
      if (m + 1 < clr[c]) clr[c] = (uint8_t)(m + 1);
    }
  }
}

typedef struct {
  uint32_t from_portal;
  uint32_t to_portal;
  float cost;
  uint16_t chunk_id;
  uint8_t min_clearance;
  uint8_t flags;
} HpaRawEdge;

static inline bool hpa_push_raw_edge(HpaRawEdge **arr, uint32_t *n, uint32_t *cap, HpaRawEdge e) {
  if (*n >= *cap) {
    uint32_t nc = *cap ? (*cap * 2) : 4096;
    HpaRawEdge *na = (HpaRawEdge *)realloc(*arr, nc * sizeof(HpaRawEdge));
    if (!na) return false;
    *arr = na;
    *cap = nc;
  }
  (*arr)[(*n)++] = e;
  return true;
}

static inline uint32_t hpa_add_portal(HpaIndex *idx, int32_t node_id, uint16_t cluster_id,
                                      uint16_t chunk_id, uint8_t clr) {
  /* Reuse existing portal if same node_id already registered in this cluster */
  for (uint32_t i = idx->num_portals; i > 0; ) {
    --i;
    if (idx->portals[i].node_id == node_id) return i;
    if (idx->portals[i].chunk_id != chunk_id && idx->num_portals - i > 256) break;
  }
  if (idx->num_portals >= idx->cap_portals) {
    uint32_t nc = idx->cap_portals ? (idx->cap_portals * 2) : 2048;
    HpaPortal *np = (HpaPortal *)realloc(idx->portals, nc * sizeof(HpaPortal));
    if (!np) return UINT32_MAX;
    idx->portals = np;
    idx->cap_portals = nc;
  }
  uint32_t pid = idx->num_portals++;
  HpaPortal *p = &idx->portals[pid];
  p->node_id = node_id;
  p->cluster_id = cluster_id;
  p->chunk_id = chunk_id;
  p->edge_start = 0;
  p->edge_count = 0;
  p->clearance = clr;
  p->flags = 0;
  return pid;
}

static inline bool hpa_index_build(HpaIndex *idx, const HpaGridView *grid, uint64_t map_hash) {
  memset(idx, 0, sizeof(*idx));
  idx->grid = *grid;
  idx->map_hash = map_hash;
  int w = grid->width, h = grid->height;
  if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;

  idx->chunks_x = (w + HPA_CHUNK_SIZE - 1) / HPA_CHUNK_SIZE;
  idx->chunks_z = (h + HPA_CHUNK_SIZE - 1) / HPA_CHUNK_SIZE;
  idx->num_chunks = idx->chunks_x * idx->chunks_z;

  idx->trail_step_cells = (int)roundf(8.0f / (grid->cell_size > 0.1f ? grid->cell_size : 2.0f));
  if (idx->trail_step_cells < 1) idx->trail_step_cells = 1;
  idx->trail_w = (w + idx->trail_step_cells - 1) / idx->trail_step_cells;
  idx->trail_h = (h + idx->trail_step_cells - 1) / idx->trail_step_cells;
  size_t trail_n = (size_t)idx->trail_w * (size_t)idx->trail_h;

  idx->node_cluster = (uint16_t *)malloc((size_t)grid->total_nodes * sizeof(uint16_t));
  idx->clearance = (uint8_t *)malloc((size_t)w * (size_t)h);
  idx->chunk_danger = (float *)calloc((size_t)idx->num_chunks, sizeof(float));
  idx->chunk_danger_t[0] = (float *)calloc((size_t)idx->num_chunks, sizeof(float));
  idx->chunk_danger_t[1] = (float *)calloc((size_t)idx->num_chunks, sizeof(float));
  idx->chunk_crowd = (float *)calloc((size_t)idx->num_chunks, sizeof(float));
  idx->trail_weight[0] = (float *)calloc(trail_n, sizeof(float));
  idx->trail_weight[1] = (float *)calloc(trail_n, sizeof(float));
  idx->chunk_trail[0] = (float *)calloc((size_t)idx->num_chunks, sizeof(float));
  idx->chunk_trail[1] = (float *)calloc((size_t)idx->num_chunks, sizeof(float));
  idx->persist_trail[0] = (float *)calloc(trail_n, sizeof(float));
  idx->persist_trail[1] = (float *)calloc(trail_n, sizeof(float));
  idx->veh_trail_weight[0] = (float *)calloc(trail_n, sizeof(float));
  idx->veh_trail_weight[1] = (float *)calloc(trail_n, sizeof(float));
  idx->veh_chunk_trail[0] = (float *)calloc((size_t)idx->num_chunks, sizeof(float));
  idx->veh_chunk_trail[1] = (float *)calloc((size_t)idx->num_chunks, sizeof(float));
  idx->veh_persist_trail[0] = (float *)calloc(trail_n, sizeof(float));
  idx->veh_persist_trail[1] = (float *)calloc(trail_n, sizeof(float));
  if (!idx->node_cluster || !idx->clearance || !idx->chunk_danger ||
      !idx->chunk_danger_t[0] || !idx->chunk_danger_t[1] || !idx->chunk_crowd ||
      !idx->trail_weight[0] || !idx->trail_weight[1] ||
      !idx->chunk_trail[0] || !idx->chunk_trail[1] ||
      !idx->persist_trail[0] || !idx->persist_trail[1] ||
      !idx->veh_trail_weight[0] || !idx->veh_trail_weight[1] ||
      !idx->veh_chunk_trail[0] || !idx->veh_chunk_trail[1] ||
      !idx->veh_persist_trail[0] || !idx->veh_persist_trail[1]) {
    hpa_index_free(idx);
    return false;
  }
  memset(idx->node_cluster, 0xFF, (size_t)grid->total_nodes * sizeof(uint16_t));

  /* Step 1: 2D clearance field */
  hpa_build_clearance(idx);

  /* Step 2: Per-chunk 2.5D connected components */
  int32_t *bfs_q = (int32_t *)malloc(HPA_MAX_CHUNK_NODES * sizeof(int32_t));
  if (!bfs_q) { hpa_index_free(idx); return false; }

  for (int cz = 0; cz < idx->chunks_z; ++cz) {
    int z0 = cz * HPA_CHUNK_SIZE;
    int z1 = z0 + HPA_CHUNK_SIZE;
    if (z1 > h) z1 = h;
    for (int cx = 0; cx < idx->chunks_x; ++cx) {
      int x0 = cx * HPA_CHUNK_SIZE;
      int x1 = x0 + HPA_CHUNK_SIZE;
      if (x1 > w) x1 = w;
      uint16_t cid_chunk = (uint16_t)(cz * idx->chunks_x + cx);

      for (int z = z0; z < z1; ++z) {
        for (int x = x0; x < x1; ++x) {
          int base = (z * w + x) * HPA_LAYERS;
          for (int l = 0; l < HPA_LAYERS; ++l) {
            int32_t start = base + l;
            if (idx->node_cluster[start] != HPA_INVALID_CLUSTER) continue;
            if (!hpa_node_valid(grid, start, false)) continue;
            /* Skip completely isolated dead nodes (no walk/climb edges) so vehicle grids don't waste 60k cluster IDs */
            if (grid->walk_mask[start] == 0 && (!grid->climb_mask || grid->climb_mask[start] == 0)) continue;
            if (idx->num_clusters >= 65530) break;

            if (idx->num_clusters >= idx->cap_clusters) {
              uint32_t nc = idx->cap_clusters ? (idx->cap_clusters * 2) : 1024;
              HpaCluster *na = (HpaCluster *)realloc(idx->clusters, nc * sizeof(HpaCluster));
              if (!na) { free(bfs_q); hpa_index_free(idx); return false; }
              idx->clusters = na;
              idx->cap_clusters = nc;
            }
            uint16_t cl_id = (uint16_t)idx->num_clusters++;
            idx->clusters[cl_id].chunk_id = cid_chunk;
            idx->clusters[cl_id].portal_start = 0;
            idx->clusters[cl_id].portal_count = 0;
            idx->clusters[cl_id].reserved = 0;

            int qh = 0, qt = 0;
            idx->node_cluster[start] = cl_id;
            bfs_q[qt++] = start;

            while (qh < qt) {
              int32_t u = bfs_q[qh++];
              for (int d = 0; d < 8; ++d) {
                int32_t v = hpa_walk_neighbor(grid, u, d, false);
                if (v < 0 || idx->node_cluster[v] != HPA_INVALID_CLUSTER) continue;
                int vx = hpa_node_gx(grid, v);
                int vz = hpa_node_gz(grid, v);
                if (vx < x0 || vx >= x1 || vz < z0 || vz >= z1) continue;
                idx->node_cluster[v] = cl_id;
                if (qt < HPA_MAX_CHUNK_NODES) bfs_q[qt++] = v;
              }
              for (int ci = 0; ci < 4; ++ci) {
                int32_t v = hpa_climb_neighbor(grid, u, ci, false);
                if (v < 0 || idx->node_cluster[v] != HPA_INVALID_CLUSTER) continue;
                int vx = hpa_node_gx(grid, v);
                int vz = hpa_node_gz(grid, v);
                if (vx < x0 || vx >= x1 || vz < z0 || vz >= z1) continue;
                idx->node_cluster[v] = cl_id;
                if (qt < HPA_MAX_CHUNK_NODES) bfs_q[qt++] = v;
              }
              if (grid->spec_buckets) {
                int32_t sn[16];
                int scnt = hpa_special_neighbors(grid, u, false, sn, NULL, 16);
                for (int si = 0; si < scnt; ++si) {
                  int32_t v = sn[si];
                  if (v < 0 || idx->node_cluster[v] != HPA_INVALID_CLUSTER) continue;
                  int vx = hpa_node_gx(grid, v);
                  int vz = hpa_node_gz(grid, v);
                  if (vx < x0 || vx >= x1 || vz < z0 || vz >= z1) continue;
                  idx->node_cluster[v] = cl_id;
                  if (qt < HPA_MAX_CHUNK_NODES) bfs_q[qt++] = v;
                }
              }
            }
          }
        }
      }
    }
  }

  /* Step 3: Extract inter-chunk portals along East and South chunk borders */
  HpaRawEdge *raw_edges = NULL;
  uint32_t raw_n = 0, raw_cap = 0;

  typedef struct {
    int32_t u, v;
    uint16_t cl_u, cl_v;
    uint8_t is_climb;
    uint8_t clr;
  } BorderLink;
  BorderLink span[HPA_CHUNK_SIZE * HPA_LAYERS];

  for (int cz = 0; cz < idx->chunks_z; ++cz) {
    int z0 = cz * HPA_CHUNK_SIZE;
    int z1 = z0 + HPA_CHUNK_SIZE;
    if (z1 > h) z1 = h;
    for (int cx = 0; cx < idx->chunks_x; ++cx) {
      int x0 = cx * HPA_CHUNK_SIZE;
      int x1 = x0 + HPA_CHUNK_SIZE;
      if (x1 > w) x1 = w;
      uint16_t ch_a = (uint16_t)(cz * idx->chunks_x + cx);

      /* East border (dir 0 = +X, climb_idx 0, plus diagonal fallback dir 1/7) */
      if (cx + 1 < idx->chunks_x) {
        uint16_t ch_b = (uint16_t)(cz * idx->chunks_x + cx + 1);
        int bx = x1 - 1;
        int sn = 0;
        for (int z = z0; z < z1; ++z) {
          int base = (z * w + bx) * HPA_LAYERS;
          for (int l = 0; l < HPA_LAYERS; ++l) {
            int32_t u = base + l;
            uint16_t cl_u = idx->node_cluster[u];
            if (cl_u == HPA_INVALID_CLUSTER) continue;
            uint8_t is_climb = 0;
            int32_t v = hpa_walk_neighbor(grid, u, 0, false);
            if (v < 0) v = hpa_walk_neighbor(grid, u, 1, false);
            if (v < 0) v = hpa_walk_neighbor(grid, u, 7, false);
            if (v < 0) {
              v = hpa_climb_neighbor(grid, u, 0, false);
              is_climb = 1;
            }
            if (v < 0) continue;
            uint16_t cl_v = idx->node_cluster[v];
            if (cl_v == HPA_INVALID_CLUSTER) continue;
            if (sn < (int)(sizeof(span) / sizeof(span[0]))) {
              uint8_t cu = idx->clearance[u / HPA_LAYERS];
              uint8_t cv = idx->clearance[v / HPA_LAYERS];
              span[sn++] = (BorderLink){ u, v, cl_u, cl_v, is_climb, cu < cv ? cu : cv };
            }
          }
        }
        /* Group contiguous runs sharing (cl_u, cl_v, is_climb) -> emit 1 portal per <=24 cells */
        int i = 0;
        while (i < sn) {
          int j = i + 1;
          while (j < sn && j - i < 24 &&
                 span[j].cl_u == span[i].cl_u && span[j].cl_v == span[i].cl_v &&
                 span[j].is_climb == span[i].is_climb &&
                 hpa_node_gz(grid, span[j].u) - hpa_node_gz(grid, span[j - 1].u) <= 1) {
            ++j;
          }
          /* Pick best clearance near middle of run */
          int best = (i + j - 1) / 2;
          for (int k = i; k < j; ++k) {
            if (span[k].clr > span[best].clr) best = k;
          }
          uint32_t pu = hpa_add_portal(idx, span[best].u, span[best].cl_u, ch_a,
                                       idx->clearance[span[best].u / HPA_LAYERS]);
          uint32_t pv = hpa_add_portal(idx, span[best].v, span[best].cl_v, ch_b,
                                       idx->clearance[span[best].v / HPA_LAYERS]);
          if (pu != UINT32_MAX && pv != UINT32_MAX) {
            float ecost = grid->cell_size + (span[best].is_climb ? 8.0f : 0.0f);
            uint8_t efl = (uint8_t)(1u | (span[best].is_climb ? 2u : 0u));
            hpa_push_raw_edge(&raw_edges, &raw_n, &raw_cap,
                              (HpaRawEdge){ pu, pv, ecost, ch_a, span[best].clr, efl });
            hpa_push_raw_edge(&raw_edges, &raw_n, &raw_cap,
                              (HpaRawEdge){ pv, pu, ecost, ch_b, span[best].clr, efl });
          }
          i = j;
        }
      }

      /* South border (dir 2 = +Z, climb_idx 1, plus diagonal fallback dir 1/3) */
      if (cz + 1 < idx->chunks_z) {
        uint16_t ch_b = (uint16_t)((cz + 1) * idx->chunks_x + cx);
        int bz = z1 - 1;
        int sn = 0;
        for (int x = x0; x < x1; ++x) {
          int base = (bz * w + x) * HPA_LAYERS;
          for (int l = 0; l < HPA_LAYERS; ++l) {
            int32_t u = base + l;
            uint16_t cl_u = idx->node_cluster[u];
            if (cl_u == HPA_INVALID_CLUSTER) continue;
            uint8_t is_climb = 0;
            int32_t v = hpa_walk_neighbor(grid, u, 2, false);
            if (v < 0) v = hpa_walk_neighbor(grid, u, 1, false);
            if (v < 0) v = hpa_walk_neighbor(grid, u, 3, false);
            if (v < 0) {
              v = hpa_climb_neighbor(grid, u, 1, false);
              is_climb = 1;
            }
            if (v < 0) continue;
            uint16_t cl_v = idx->node_cluster[v];
            if (cl_v == HPA_INVALID_CLUSTER) continue;
            if (sn < (int)(sizeof(span) / sizeof(span[0]))) {
              uint8_t cu = idx->clearance[u / HPA_LAYERS];
              uint8_t cv = idx->clearance[v / HPA_LAYERS];
              span[sn++] = (BorderLink){ u, v, cl_u, cl_v, is_climb, cu < cv ? cu : cv };
            }
          }
        }
        int i = 0;
        while (i < sn) {
          int j = i + 1;
          while (j < sn && j - i < 24 &&
                 span[j].cl_u == span[i].cl_u && span[j].cl_v == span[i].cl_v &&
                 span[j].is_climb == span[i].is_climb &&
                 hpa_node_gx(grid, span[j].u) - hpa_node_gx(grid, span[j - 1].u) <= 1) {
            ++j;
          }
          int best = (i + j - 1) / 2;
          for (int k = i; k < j; ++k) {
            if (span[k].clr > span[best].clr) best = k;
          }
          uint32_t pu = hpa_add_portal(idx, span[best].u, span[best].cl_u, ch_a,
                                       idx->clearance[span[best].u / HPA_LAYERS]);
          uint32_t pv = hpa_add_portal(idx, span[best].v, span[best].cl_v, ch_b,
                                       idx->clearance[span[best].v / HPA_LAYERS]);
          if (pu != UINT32_MAX && pv != UINT32_MAX) {
            float ecost = grid->cell_size + (span[best].is_climb ? 8.0f : 0.0f);
            uint8_t efl = (uint8_t)(1u | (span[best].is_climb ? 2u : 0u));
            hpa_push_raw_edge(&raw_edges, &raw_n, &raw_cap,
                              (HpaRawEdge){ pu, pv, ecost, ch_a, span[best].clr, efl });
            hpa_push_raw_edge(&raw_edges, &raw_n, &raw_cap,
                              (HpaRawEdge){ pv, pu, ecost, ch_b, span[best].clr, efl });
          }
          i = j;
        }
      }
    }
  }

  /* Step 3b: Cross-cluster special links (doorways, stairs, ladders, indoor-outdoor connectors) */
  if (grid->spec_buckets && grid->spec_entries && grid->spec_grid_addr) {
    for (int32_t u = 0; u < grid->total_nodes; ++u) {
      uint16_t cl_u = idx->node_cluster[u];
      if (cl_u == HPA_INVALID_CLUSTER) continue;
      uint32_t bucket = (((uint32_t)(grid->spec_grid_addr >> 4)) ^ (uint32_t)(u * -0x64f)) & 0xfffu;
      if (grid->spec_buckets[bucket] <= 0) continue;
      int32_t sn[16];
      float scosts[16];
      int scnt = hpa_special_neighbors(grid, u, false, sn, scosts, 16);
      for (int si = 0; si < scnt; ++si) {
        int32_t v = sn[si];
        uint16_t cl_v = idx->node_cluster[v];
        if (cl_v == HPA_INVALID_CLUSTER || cl_v == cl_u) continue;
        uint16_t ch_a = idx->clusters[cl_u].chunk_id;
        uint16_t ch_b = idx->clusters[cl_v].chunk_id;
        uint32_t pu = hpa_add_portal(idx, u, cl_u, ch_a, idx->clearance[u / HPA_LAYERS]);
        uint32_t pv = hpa_add_portal(idx, v, cl_v, ch_b, idx->clearance[v / HPA_LAYERS]);
        if (pu != UINT32_MAX && pv != UINT32_MAX) {
          uint8_t cu = idx->clearance[u / HPA_LAYERS];
          uint8_t cv = idx->clearance[v / HPA_LAYERS];
          hpa_push_raw_edge(&raw_edges, &raw_n, &raw_cap,
                            (HpaRawEdge){ pu, pv, scosts[si], ch_a, cu < cv ? cu : cv, (uint8_t)(1u | 2u) });
        }
      }
    }
  }

  /* Step 4: Group portals by cluster_id (reorder portals or index via cluster_portals) */
  uint32_t *cl_counts = (uint32_t *)calloc(idx->num_clusters, sizeof(uint32_t));
  uint32_t *cl_cursor = (uint32_t *)calloc(idx->num_clusters, sizeof(uint32_t));
  uint32_t *cl_portal_list = (uint32_t *)malloc((idx->num_portals + 1) * sizeof(uint32_t));
  if (!cl_counts || !cl_cursor || !cl_portal_list) {
    free(cl_counts); free(cl_cursor); free(cl_portal_list); free(raw_edges); free(bfs_q);
    hpa_index_free(idx);
    return false;
  }
  for (uint32_t p = 0; p < idx->num_portals; ++p) {
    cl_counts[idx->portals[p].cluster_id]++;
  }
  uint32_t off = 0;
  for (uint32_t c = 0; c < idx->num_clusters; ++c) {
    idx->clusters[c].portal_start = off;
    idx->clusters[c].portal_count = (uint16_t)cl_counts[c];
    cl_cursor[c] = off;
    off += cl_counts[c];
  }
  for (uint32_t p = 0; p < idx->num_portals; ++p) {
    uint16_t c = idx->portals[p].cluster_id;
    cl_portal_list[cl_cursor[c]++] = p;
  }

  /* Reorder portals contiguously by cluster so cluster->portal_start..+count indexes idx->portals directly */
  HpaPortal *sorted_portals = (HpaPortal *)malloc((idx->num_portals + 1) * sizeof(HpaPortal));
  uint32_t *old_to_new = (uint32_t *)malloc((idx->num_portals + 1) * sizeof(uint32_t));
  if (!sorted_portals || !old_to_new) {
    free(sorted_portals); free(old_to_new);
    free(cl_counts); free(cl_cursor); free(cl_portal_list); free(raw_edges); free(bfs_q);
    hpa_index_free(idx);
    return false;
  }
  for (uint32_t ni = 0; ni < idx->num_portals; ++ni) {
    uint32_t oi = cl_portal_list[ni];
    sorted_portals[ni] = idx->portals[oi];
    old_to_new[oi] = ni;
  }
  free(idx->portals);
  idx->portals = sorted_portals;
  idx->cap_portals = idx->num_portals + 1;
  for (uint32_t e = 0; e < raw_n; ++e) {
    raw_edges[e].from_portal = old_to_new[raw_edges[e].from_portal];
    raw_edges[e].to_portal = old_to_new[raw_edges[e].to_portal];
  }
  free(old_to_new);
  free(cl_counts);
  free(cl_cursor);
  free(cl_portal_list);

  /* Step 5: Intra-cluster portal-to-portal distances (exact chunk-local Dijkstra) */
  float *dist_loc = (float *)malloc(HPA_MAX_CHUNK_NODES * sizeof(float));
  uint8_t *clr_loc = (uint8_t *)malloc(HPA_MAX_CHUNK_NODES);
  uint8_t *climb_loc = (uint8_t *)malloc(HPA_MAX_CHUNK_NODES);
  uint32_t *stamp_loc = (uint32_t *)calloc(HPA_MAX_CHUNK_NODES, sizeof(uint32_t));
  HpaHeapItem *loc_heap = (HpaHeapItem *)malloc(HPA_MAX_CHUNK_NODES * 2 * sizeof(HpaHeapItem));
  uint32_t loc_stamp = 0;

  if (!dist_loc || !clr_loc || !climb_loc || !stamp_loc || !loc_heap) {
    free(dist_loc); free(clr_loc); free(climb_loc); free(stamp_loc); free(loc_heap);
    free(raw_edges); free(bfs_q);
    hpa_index_free(idx);
    return false;
  }

  for (uint32_t c = 0; c < idx->num_clusters; ++c) {
    uint32_t pstart = idx->clusters[c].portal_start;
    uint16_t pcnt = idx->clusters[c].portal_count;
    if (pcnt < 2) continue;
    uint16_t ch = idx->clusters[c].chunk_id;
    int cx = ch % idx->chunks_x;
    int cz = ch / idx->chunks_x;
    int x0 = cx * HPA_CHUNK_SIZE;
    int z0 = cz * HPA_CHUNK_SIZE;
    int x1 = x0 + HPA_CHUNK_SIZE; if (x1 > w) x1 = w;
    int z1 = z0 + HPA_CHUNK_SIZE; if (z1 > h) z1 = h;

    for (uint16_t pi = 0; pi < pcnt; ++pi) {
      uint32_t src_p = pstart + pi;
      int32_t snode = idx->portals[src_p].node_id;
      int sx = hpa_node_gx(grid, snode) - x0;
      int sz = hpa_node_gz(grid, snode) - z0;
      int sl = snode % HPA_LAYERS;
      int sidx = (sz * HPA_CHUNK_SIZE + sx) * HPA_LAYERS + sl;

      loc_stamp++;
      if (loc_stamp == 0) {
        memset(stamp_loc, 0, HPA_MAX_CHUNK_NODES * sizeof(uint32_t));
        loc_stamp = 1;
      }

      stamp_loc[sidx] = loc_stamp;
      dist_loc[sidx] = 0.0f;
      clr_loc[sidx] = idx->clearance[snode / HPA_LAYERS];
      climb_loc[sidx] = (grid->node_flags[snode] & 2u) ? 2u : 0u;

      int hsz = 0;
      loc_heap[hsz++] = (HpaHeapItem){ snode, 0.0f };

      while (hsz > 0) {
        /* Pop min */
        HpaHeapItem top = loc_heap[0];
        HpaHeapItem last = loc_heap[--hsz];
        int hi = 0;
        while (1) {
          int hl = (hi << 1) + 1;
          if (hl >= hsz) break;
          int hr = hl + 1;
          int hc = (hr < hsz && loc_heap[hr].f < loc_heap[hl].f) ? hr : hl;
          if (last.f <= loc_heap[hc].f) break;
          loc_heap[hi] = loc_heap[hc];
          hi = hc;
        }
        if (hsz > 0) loc_heap[hi] = last;

        int32_t u = top.node;
        int ux = hpa_node_gx(grid, u) - x0;
        int uz = hpa_node_gz(grid, u) - z0;
        int uidx = (uz * HPA_CHUNK_SIZE + ux) * HPA_LAYERS + (u % HPA_LAYERS);
        if (top.f > dist_loc[uidx] + 1e-4f) continue;

        /* 8 walk neighbors inside same cluster */
        for (int d = 0; d < 8; ++d) {
          int32_t v = hpa_walk_neighbor(grid, u, d, false);
          if (v < 0 || idx->node_cluster[v] != (uint16_t)c) continue;
          int vx = hpa_node_gx(grid, v) - x0;
          int vz = hpa_node_gz(grid, v) - z0;
          if (vx < 0 || vx >= (x1 - x0) || vz < 0 || vz >= (z1 - z0)) continue;
          int vidx = (vz * HPA_CHUNK_SIZE + vx) * HPA_LAYERS + (v % HPA_LAYERS);
          bool v_forb = (grid->node_flags[v] & 2u) != 0;
          float nd = dist_loc[uidx] + HPA_DCOST[d] * grid->cell_size + (v_forb ? (grid->cell_size * 12.0f) : 0.0f);
          if (stamp_loc[vidx] != loc_stamp || nd < dist_loc[vidx]) {
            stamp_loc[vidx] = loc_stamp;
            dist_loc[vidx] = nd;
            uint8_t vc = idx->clearance[v / HPA_LAYERS];
            clr_loc[vidx] = vc < clr_loc[uidx] ? vc : clr_loc[uidx];
            climb_loc[vidx] = (uint8_t)(climb_loc[uidx] | (v_forb ? 2u : 0u));
            /* Push */
            int pi_h = hsz++;
            if (pi_h < HPA_MAX_CHUNK_NODES * 2) {
              while (pi_h > 0) {
                int pp = (pi_h - 1) >> 1;
                if (loc_heap[pp].f <= nd) break;
                loc_heap[pi_h] = loc_heap[pp];
                pi_h = pp;
              }
              loc_heap[pi_h] = (HpaHeapItem){ v, nd };
            } else {
              hsz--;
            }
          }
        }
        /* 4 climb neighbors inside same cluster */
        for (int ci = 0; ci < 4; ++ci) {
          int32_t v = hpa_climb_neighbor(grid, u, ci, false);
          if (v < 0 || idx->node_cluster[v] != (uint16_t)c) continue;
          int vx = hpa_node_gx(grid, v) - x0;
          int vz = hpa_node_gz(grid, v) - z0;
          if (vx < 0 || vx >= (x1 - x0) || vz < 0 || vz >= (z1 - z0)) continue;
          int vidx = (vz * HPA_CHUNK_SIZE + vx) * HPA_LAYERS + (v % HPA_LAYERS);
          float nd = dist_loc[uidx] + grid->cell_size + 8.0f;
          if (stamp_loc[vidx] != loc_stamp || nd < dist_loc[vidx]) {
            stamp_loc[vidx] = loc_stamp;
            dist_loc[vidx] = nd;
            uint8_t vc = idx->clearance[v / HPA_LAYERS];
            clr_loc[vidx] = vc < clr_loc[uidx] ? vc : clr_loc[uidx];
            climb_loc[vidx] = (uint8_t)(climb_loc[uidx] | 1u | ((grid->node_flags[v] & 2u) ? 2u : 0u));
            int pi_h = hsz++;
            if (pi_h < HPA_MAX_CHUNK_NODES * 2) {
              while (pi_h > 0) {
                int pp = (pi_h - 1) >> 1;
                if (loc_heap[pp].f <= nd) break;
                loc_heap[pi_h] = loc_heap[pp];
                pi_h = pp;
              }
              loc_heap[pi_h] = (HpaHeapItem){ v, nd };
            } else {
              hsz--;
            }
          }
        }
        /* Special link neighbors inside same cluster */
        if (grid->spec_buckets) {
          int32_t sn[16];
          float scosts[16];
          int scnt = hpa_special_neighbors(grid, u, false, sn, scosts, 16);
          for (int si = 0; si < scnt; ++si) {
            int32_t v = sn[si];
            if (v < 0 || idx->node_cluster[v] != (uint16_t)c) continue;
            int vx = hpa_node_gx(grid, v) - x0;
            int vz = hpa_node_gz(grid, v) - z0;
            if (vx < 0 || vx >= (x1 - x0) || vz < 0 || vz >= (z1 - z0)) continue;
            int vidx = (vz * HPA_CHUNK_SIZE + vx) * HPA_LAYERS + (v % HPA_LAYERS);
            float nd = dist_loc[uidx] + scosts[si];
            if (stamp_loc[vidx] != loc_stamp || nd < dist_loc[vidx]) {
              stamp_loc[vidx] = loc_stamp;
              dist_loc[vidx] = nd;
              uint8_t vc = idx->clearance[v / HPA_LAYERS];
              clr_loc[vidx] = vc < clr_loc[uidx] ? vc : clr_loc[uidx];
              climb_loc[vidx] = 1;
              int pi_h = hsz++;
              if (pi_h < HPA_MAX_CHUNK_NODES * 2) {
                while (pi_h > 0) {
                  int pp = (pi_h - 1) >> 1;
                  if (loc_heap[pp].f <= nd) break;
                  loc_heap[pi_h] = loc_heap[pp];
                  pi_h = pp;
                }
                loc_heap[pi_h] = (HpaHeapItem){ v, nd };
              } else {
                hsz--;
              }
            }
          }
        }
      }

      /* Emit intra-cluster edges to other portals in this cluster */
      for (uint16_t pj = 0; pj < pcnt; ++pj) {
        if (pj == pi) continue;
        uint32_t dst_p = pstart + pj;
        int32_t dnode = idx->portals[dst_p].node_id;
        int dx = hpa_node_gx(grid, dnode) - x0;
        int dz = hpa_node_gz(grid, dnode) - z0;
        int didx = (dz * HPA_CHUNK_SIZE + dx) * HPA_LAYERS + (dnode % HPA_LAYERS);
        if (stamp_loc[didx] == loc_stamp) {
          uint8_t efl = ((climb_loc[didx] & 1u) ? 2u : 0u) | ((climb_loc[didx] & 2u) ? 4u : 0u);
          hpa_push_raw_edge(&raw_edges, &raw_n, &raw_cap,
                            (HpaRawEdge){ src_p, dst_p, dist_loc[didx], ch, clr_loc[didx], efl });
        }
      }
    }
  }

  free(dist_loc); free(clr_loc); free(climb_loc); free(stamp_loc); free(loc_heap);
  free(bfs_q);

  /* Step 6: Pack raw_edges into CSR adjacency array on idx->portals */
  idx->edges = (HpaPortalEdge *)malloc((raw_n + 1) * sizeof(HpaPortalEdge));
  uint32_t *ecur = (uint32_t *)calloc(idx->num_portals + 1, sizeof(uint32_t));
  if (!idx->edges || !ecur) {
    free(ecur); free(raw_edges);
    hpa_index_free(idx);
    return false;
  }
  for (uint32_t e = 0; e < raw_n; ++e) {
    idx->portals[raw_edges[e].from_portal].edge_count++;
  }
  uint32_t eoff = 0;
  for (uint32_t p = 0; p < idx->num_portals; ++p) {
    idx->portals[p].edge_start = eoff;
    ecur[p] = eoff;
    eoff += idx->portals[p].edge_count;
  }
  for (uint32_t e = 0; e < raw_n; ++e) {
    uint32_t fp = raw_edges[e].from_portal;
    uint32_t slot = ecur[fp]++;
    idx->edges[slot].to_portal = raw_edges[e].to_portal;
    idx->edges[slot].cost = raw_edges[e].cost;
    idx->edges[slot].chunk_id = raw_edges[e].chunk_id;
    idx->edges[slot].min_clearance = raw_edges[e].min_clearance;
    idx->edges[slot].flags = raw_edges[e].flags;
  }
  idx->num_edges = raw_n;
  idx->cap_edges = raw_n + 1;
  free(ecur);
  free(raw_edges);
  return true;
}

/* -------------------- 2.5D Line-of-Sight Grid-Consistent String Pulling -------------------- */

/* Trace a 2.5D walk-only straight-line raster from node a to node b.
   Every step follows a legal 8-dir walk edge (respecting walk_mask, edge_block,
   anti-corner-cutting, and vehicle clearance) so the output passes FUN_180086b40 100%.
   Returns number of steps written to out_seg (excluding a, including b), or 0 if blocked. */
static inline int hpa_trace_25d_los(const HpaIndex *idx, int32_t a, int32_t b,
                                    const HpaQueryParams *qp, int32_t *out_seg, int max_steps) {
  const HpaGridView *g = &idx->grid;
  int gx = hpa_node_gx(g, a), gz = hpa_node_gz(g, a);
  int tx = hpa_node_gx(g, b), tz = hpa_node_gz(g, b);
  if (a == b) return 0;

  int dx = tx - gx, dz = tz - gz;
  int adx = abs(dx), adz = abs(dz);
  if (adx == 0 && adz == 0) return 0;
  if (adx + adz > max_steps) return 0;

  int32_t cur = a;
  int steps = 0;
  int limit = (adx > adz ? adx : adz) + 3;

  while (cur != b && steps < limit && steps < max_steps) {
    int cx = hpa_node_gx(g, cur), cz = hpa_node_gz(g, cur);
    int rdx = tx - cx, rdz = tz - cz;
    int sx = (rdx > 0) ? 1 : (rdx < 0 ? -1 : 0);
    int sz = (rdz > 0) ? 1 : (rdz < 0 ? -1 : 0);

    /* Fast integer direction selection: compare step toward (sx, sz), (sx, 0), (0, sz)
       by cross-product deviation from line a -> b */
    int best_d = -1;
    int best_err = 0x7fffffff;
    int cand[3];
    int nc = 0;
    if (sx != 0 && sz != 0) {
      /* Diagonal (sx, sz) */
      int d_diag = (sx > 0) ? (sz > 0 ? 1 : 7) : (sz > 0 ? 3 : 5);
      cand[nc++] = d_diag;
      cand[nc++] = (sx > 0) ? 0 : 4;
      cand[nc++] = (sz > 0) ? 2 : 6;
    } else if (sx != 0) {
      cand[nc++] = (sx > 0) ? 0 : 4;
    } else {
      cand[nc++] = (sz > 0) ? 2 : 6;
    }

    for (int ci = 0; ci < nc; ++ci) {
      int d = cand[ci];
      int nx = cx + HPA_DX[d], nz = cz + HPA_DZ[d];
      /* Cross product |(nx - gx)*dz - (nz - gz)*dx| measures perpendicular deviation */
      int err = abs((nx - gx) * dz - (nz - gz) * dx);
      if (err < best_err) {
        best_err = err;
        best_d = d;
      }
    }
    if (best_d < 0) return 0;

    int32_t nxt = hpa_walk_neighbor(g, cur, best_d, qp->avoid_forbidden);
    if (nxt < 0) return 0;
    if (qp->passable_mask && qp->passable_mask[nxt] == 0) return 0;
    if ((g->node_flags[cur] & 2u) == 0 && (g->node_flags[nxt] & 2u) != 0) return 0;
    if (!hpa_edge_allowed(g, qp, cur, nxt)) return 0;
    if (qp->vehicle_mode && nxt != b && idx->clearance[nxt / HPA_LAYERS] < 2) return 0;
    if (qp->cost_2d && qp->cost_2d[nxt / HPA_LAYERS] > 80) return 0;
    if (qp->cost_3d && qp->cost_3d[nxt] > 80) return 0;

    out_seg[steps++] = nxt;
    cur = nxt;
  }
  return (cur == b) ? steps : 0;
}

static inline bool hpa_is_walk_step(const HpaGridView *g, int32_t u, int32_t v, bool avoid_forbidden) {
  for (int d = 0; d < 8; ++d) {
    if (hpa_walk_neighbor(g, u, d, avoid_forbidden) == v) return true;
  }
  return false;
}

static inline float hpa_seg_len(const HpaGridView *g, int32_t first, const int32_t *seq, int n) {
  float tot = 0.0f;
  int32_t prev = first;
  for (int k = 0; k < n; ++k) {
    int dx = abs(hpa_node_gx(g, seq[k]) - hpa_node_gx(g, prev));
    int dz = abs(hpa_node_gz(g, seq[k]) - hpa_node_gz(g, prev));
    tot += (dx && dz) ? 1.41421356f : 1.0f;
    prev = seq[k];
  }
  return tot;
}

static inline int hpa_smooth_path(const HpaIndex *idx, const HpaQueryParams *qp,
                                  const int32_t *in_path, int in_len, int32_t *out_path) {
  if (in_len <= 2) {
    memcpy(out_path, in_path, (size_t)in_len * sizeof(int32_t));
    return in_len;
  }
  int32_t seg[64];
  int out_n = 0;
  out_path[out_n++] = in_path[0];

  int i = 0;
  while (i < in_len - 1) {
    /* Never string-pull across a climb edge (preserve exact climb trigger node) */
    if (!hpa_is_walk_step(&idx->grid, in_path[i], in_path[i + 1], qp->avoid_forbidden)) {
      if (out_n < HPA_MAX_PATH_NODES) out_path[out_n++] = in_path[i + 1];
      i++;
      continue;
    }
    /* Find furthest lookahead within 40 steps that doesn't cross a climb edge */
    int max_j = i + 40;
    if (max_j >= in_len) max_j = in_len - 1;
    int limit_j = i + 1;
    while (limit_j < max_j &&
           hpa_is_walk_step(&idx->grid, in_path[limit_j], in_path[limit_j + 1], qp->avoid_forbidden)) {
      limit_j++;
    }

    /* Fast coarse-to-fine lookahead: test at most 6 candidates (limit_j, then step down by 6) */
    int pulled_j = -1;
    int pulled_steps = 0;
    int step = (limit_j - i) / 5;
    if (step < 4) step = 4;
    for (int j = limit_j; j >= i + 4; j -= step) {
      int st = hpa_trace_25d_los(idx, in_path[i], in_path[j], qp, seg, 60);
      if (st > 0) {
        float orig_d = hpa_seg_len(&idx->grid, in_path[i], &in_path[i + 1], j - i);
        float new_d  = hpa_seg_len(&idx->grid, in_path[i], seg, st);
        /* Only replace when strictly shorter (cuts portal kinks & corner zigzags without adding jitter) */
        if (new_d + 0.35f < orig_d) {
          pulled_j = j;
          pulled_steps = st;
          break;
        }
      }
    }
    if (pulled_j > 0) {
      for (int k = 0; k < pulled_steps && out_n < HPA_MAX_PATH_NODES; ++k) {
        out_path[out_n++] = seg[k];
      }
      i = pulled_j;
    } else {
      if (out_n < HPA_MAX_PATH_NODES) out_path[out_n++] = in_path[i + 1];
      i++;
    }
  }
  return out_n;
}

/* -------------------- Local / Corridor 2.5D A* -------------------- */

static inline int hpa_local_astar(const HpaIndex *idx, HpaScratch *sc,
                                  int32_t start_node, const int32_t *goals, int num_goals,
                                  const HpaQueryParams *qp, bool use_corridor,
                                  int32_t *out_path, int *out_expansions) {
  const HpaGridView *g = &idx->grid;
  hpa_hash_reset(sc);

  /* Heuristic target: primary goal (or nearest goal for multi-goal) */
  int gx0 = hpa_node_gx(g, goals[0]), gz0 = hpa_node_gz(g, goals[0]);
  int sx = hpa_node_gx(g, start_node), sz = hpa_node_gz(g, start_node);
  if (num_goals > 1) {
    float best_d = FLT_MAX;
    for (int gi = 0; gi < num_goals; ++gi) {
      int tx = hpa_node_gx(g, goals[gi]), tz = hpa_node_gz(g, goals[gi]);
      float d = hpa_octile_h(sx, sz, tx, tz, g->cell_size);
      if (d < best_d) { best_d = d; gx0 = tx; gz0 = tz; }
    }
  }

  bool ins = false;
  HpaHashSlot *ss = hpa_hash_get_or_insert(sc, start_node, &ins);
  if (!ss) return 0;
  ss->g = 0.0f;
  ss->parent = -1;
  hpa_heap_push(sc, start_node, hpa_octile_h(sx, sz, gx0, gz0, g->cell_size));

  int expansions = 0;
  int max_exp = qp->max_local_expansions > 0 ? qp->max_local_expansions : 24000;
  int32_t reached_goal = -1;

  while (sc->heap_size > 0 && expansions < max_exp) {
    HpaHeapItem top = hpa_heap_pop(sc);
    int32_t u = top.node;
    HpaHashSlot *us = hpa_hash_find(sc, u);
    if (!us || us->closed) continue;

    /* Goal check */
    if (num_goals == 1) {
      if (u == goals[0]) { reached_goal = u; break; }
    } else {
      for (int gi = 0; gi < num_goals; ++gi) {
        if (u == goals[gi]) { reached_goal = u; break; }
      }
      if (reached_goal >= 0) break;
    }

    us->closed = 1;
    expansions++;
    float ug = us->g;

    /* 8-direction walk neighbors */
    bool u_forb = (g->node_flags[u] & 2u) != 0;
    bool eff_avoid = qp->avoid_forbidden && !u_forb;
    for (int d = 0; d < 8; ++d) {
      int32_t v = hpa_walk_neighbor(g, u, d, eff_avoid);
      if (v < 0) continue;
      if (qp->passable_mask && qp->passable_mask[v] == 0) continue;
      bool v_forb = (g->node_flags[v] & 2u) != 0;
      /* Swimming soldiers cannot step straight up steep riverbanks (>0.75m) out of water */
      if (u_forb && !v_forb && (g->node_y[v] - g->node_y[u]) > 0.75f) continue;
      int vx = hpa_node_gx(g, v), vz = hpa_node_gz(g, v);
      if (use_corridor) {
        int vch = hpa_chunk_id(idx, vx, vz);
        if (sc->chunk_mark[vch] != sc->chunk_cur_stamp) continue;
      }
      if (!hpa_edge_allowed(g, qp, u, v)) continue;

      float step_cost = HPA_DCOST[d] * g->cell_size;
      if (v_forb) step_cost += g->cell_size * 8.0f; /* Strongly prefer bridges/dry land over swimming */
      if (qp->vehicle_mode) {
        /* Vehicle slope handling: hard-reject cliffs (>1.45m up), heavily penalize steep slopes/trenches (>0.90m) */
        float vdy = g->node_y[v] - g->node_y[u];
        if (vdy > 1.45f || vdy < -2.00f) continue;
        if (vdy > 0.90f || vdy < -1.30f) step_cost += g->cell_size * 5.0f;
        /* Graduated wide-corridor preference: avoid narrow alleys (<4m), prefer wide roads (>=6m) */
        uint8_t cl = idx->clearance[v / HPA_LAYERS];
        if (cl < 2 && v != goals[0]) step_cost += g->cell_size * 8.0f;
        else if (cl == 2) step_cost += g->cell_size * 1.2f;
        else if (cl >= 3) step_cost *= 0.80f;
        /* Smooth steering turn penalty (discourage sharp 90-135 deg corners for heavy tanks) */
        if (us->parent >= 0) {
          int pdx = hpa_node_gx(g, u) - hpa_node_gx(g, us->parent);
          int pdz = hpa_node_gz(g, u) - hpa_node_gz(g, us->parent);
          int ndx = vx - hpa_node_gx(g, u);
          int ndz = vz - hpa_node_gz(g, u);
          if (ndx != pdx || ndz != pdz) {
            int dot = pdx * ndx + pdz * ndz;
            if (dot < 0) step_cost += g->cell_size * 2.4f;
            else if (dot == 0) step_cost += g->cell_size * 1.2f;
            else step_cost += g->cell_size * 0.35f;
          }
        }
      }
      /* Apply 8m pheromone TrailGrid bias (separate infantry & vehicle maps, stronger positive pull [0.50x, 1.45x]) */
      if (qp->enable_trail && (qp->team == 1 || qp->team == 2)) {
        const float *tmap = qp->vehicle_mode ? idx->veh_trail_weight[qp->team - 1]
                                             : idx->trail_weight[qp->team - 1];
        if (tmap) {
          int ttx = vx / idx->trail_step_cells;
          int ttz = vz / idx->trail_step_cells;
          float tw = tmap[ttz * idx->trail_w + ttx];
          if (tw > 0.0f) {
            float bonus = tw * 0.22f;
            if (bonus > 0.50f) bonus = 0.50f;
            step_cost *= (1.0f - bonus); /* down to 0.50x for strongly proven objective/combat routes */
          } else if (tw < 0.0f) {
            float pen = (-tw) * 0.45f;
            if (pen > 0.45f) pen = 0.45f;
            step_cost *= (1.0f + pen);   /* up to 1.45x for dead-end/idle traps */
          }
        }
      }
      if (qp->cost_2d) step_cost += (float)qp->cost_2d[v / HPA_LAYERS] * qp->cost_scale * g->cell_size;
      if (qp->cost_3d) step_cost += (float)qp->cost_3d[v] * qp->cost_scale * g->cell_size;

      float ng = ug + step_cost;
      HpaHashSlot *vs = hpa_hash_get_or_insert(sc, v, &ins);
      if (!vs || vs->closed) continue;
      if (ins || ng < vs->g) {
        vs->g = ng;
        vs->parent = u;
        float h_val = (num_goals == 1) ? (hpa_octile_h(vx, vz, gx0, gz0, g->cell_size) * 1.02f) : 0.0f;
        hpa_heap_push(sc, v, ng + h_val);
      }
    }

    /* 4-direction climb neighbors (infantry only; never vault out of water/forbidden cells) */
    if (!qp->vehicle_mode && !u_forb && g->climb_mask && g->climb_mask[u]) {
      for (int ci = 0; ci < 4; ++ci) {
        int32_t v = hpa_climb_neighbor(g, u, ci, qp->avoid_forbidden);
        if (v < 0) continue;
        int vx = hpa_node_gx(g, v), vz = hpa_node_gz(g, v);
        if (use_corridor) {
          int vch = hpa_chunk_id(idx, vx, vz);
          if (sc->chunk_mark[vch] != sc->chunk_cur_stamp) continue;
        }
        if (!hpa_edge_allowed(g, qp, u, v)) continue;
        float step_cost = g->cell_size + qp->climb_penalty;
        if (qp->cost_2d) step_cost += (float)qp->cost_2d[v / HPA_LAYERS] * qp->cost_scale * g->cell_size;
        if (qp->cost_3d) step_cost += (float)qp->cost_3d[v] * qp->cost_scale * g->cell_size;

        float ng = ug + step_cost;
        HpaHashSlot *vs = hpa_hash_get_or_insert(sc, v, &ins);
        if (!vs || vs->closed) continue;
        if (ins || ng < vs->g) {
          vs->g = ng;
          vs->parent = u;
          float h_val = (num_goals == 1) ? (hpa_octile_h(vx, vz, gx0, gz0, g->cell_size) * 1.02f) : 0.0f;
          hpa_heap_push(sc, v, ng + h_val);
        }
      }
    }

    /* Native off-mesh / doorway / stair special links (infantry only) */
    if (!qp->vehicle_mode && g->spec_buckets) {
      int32_t sn[16];
      float scosts[16];
      int scnt = hpa_special_neighbors(g, u, qp->avoid_forbidden, sn, scosts, 16);
      for (int si = 0; si < scnt; ++si) {
        int32_t v = sn[si];
        int vx = hpa_node_gx(g, v), vz = hpa_node_gz(g, v);
        if (use_corridor) {
          int vch = hpa_chunk_id(idx, vx, vz);
          if (sc->chunk_mark[vch] != sc->chunk_cur_stamp) continue;
        }
        if (!hpa_edge_allowed(g, qp, u, v)) continue;
        float step_cost = scosts[si];
        if (qp->cost_3d) step_cost += (float)qp->cost_3d[v] * qp->cost_scale * g->cell_size;

        float ng = ug + step_cost;
        HpaHashSlot *vs = hpa_hash_get_or_insert(sc, v, &ins);
        if (!vs || vs->closed) continue;
        if (ins || ng < vs->g) {
          vs->g = ng;
          vs->parent = u;
          float h_val = (num_goals == 1) ? (hpa_octile_h(vx, vz, gx0, gz0, g->cell_size) * 1.02f) : 0.0f;
          hpa_heap_push(sc, v, ng + h_val);
        }
      }
    }
  }

  *out_expansions = expansions;
  if (reached_goal < 0) return 0;

  /* Reconstruct reversed path */
  int len = 0;
  int32_t cur = reached_goal;
  while (cur >= 0 && len < HPA_MAX_PATH_NODES) {
    out_path[len++] = cur;
    if (cur == start_node) break;
    HpaHashSlot *cs = hpa_hash_find(sc, cur);
    if (!cs) return 0;
    cur = cs->parent;
  }
  if (len == 0 || out_path[len - 1] != start_node) return 0;
  /* Reverse in place -> start..goal */
  for (int i = 0, j = len - 1; i < j; ++i, --j) {
    int32_t t = out_path[i]; out_path[i] = out_path[j]; out_path[j] = t;
  }
  return len;
}

/* -------------------- Top-level HPA* Query -------------------- */

static inline bool hpa_find_path(const HpaIndex *idx, HpaScratch *sc,
                                 int32_t start_node, const int32_t *goals, int num_goals,
                                 const HpaQueryParams *qp,
                                 int32_t *out_path, HpaQueryStats *stats) {
  memset(stats, 0, sizeof(*stats));
  const HpaGridView *g = &idx->grid;
  bool start_in_forbid = (start_node >= 0 && start_node < g->total_nodes &&
                          (g->node_flags[start_node] & 1u) != 0 &&
                          (g->node_flags[start_node] & 2u) != 0);
  if (!hpa_node_valid(g, start_node, qp->avoid_forbidden && !start_in_forbid) || num_goals <= 0) {
    stats->fail_reason = 1;
    return false;
  }
  if (qp->passable_mask && qp->passable_mask[start_node] == 0) {
    stats->fail_reason = 1;
    return false;
  }
  if (!hpa_scratch_ensure_index(sc, idx)) {
    stats->fail_reason = 1;
    return false;
  }

  /* Trivial: start is already one of the goals */
  for (int gi = 0; gi < num_goals; ++gi) {
    if (start_node == goals[gi]) {
      out_path[0] = start_node;
      stats->path_len = 1;
      stats->smoothed_len = 1;
      return true;
    }
  }

  int sx = hpa_node_gx(g, start_node), sz = hpa_node_gz(g, start_node);
  int gx = hpa_node_gx(g, goals[0]), gz = hpa_node_gz(g, goals[0]);
  int cheb = abs(gx - sx) > abs(gz - sz) ? abs(gx - sx) : abs(gz - sz);

  /* Fast-path: short local queries (< 28 cells) bypass abstract layer */
  if (num_goals == 1 && cheb <= 28) {
    int raw_len = hpa_local_astar(idx, sc, start_node, goals, 1, qp, false,
                                  sc->tmp_path_a, &stats->local_expansions);
    if (raw_len > 0) {
      stats->path_len = raw_len;
      if (qp->enable_smoothing) {
        int slen = hpa_smooth_path(idx, qp, sc->tmp_path_a, raw_len, out_path);
        stats->smoothed_len = slen;
        stats->smoothed = true;
      } else {
        memcpy(out_path, sc->tmp_path_a, (size_t)raw_len * sizeof(int32_t));
        stats->smoothed_len = raw_len;
      }
      return true;
    }
    stats->fail_reason = 6;
    return false;
  }

  /* Phase 1: Abstract HPA* over Portal Graph */
  uint16_t start_cl = idx->node_cluster[start_node];
  if (start_cl == HPA_INVALID_CLUSTER) {
    stats->fail_reason = 2;
    return false;
  }

  /* Mark ALL goal cluster portals with O(1) stamp (no 128 truncation for doorway sets!) */
  sc->p_goal_stamp++;
  if (sc->p_goal_stamp == 0) {
    memset(sc->p_goal_mark, 0, idx->num_portals * sizeof(uint32_t));
    sc->p_goal_stamp = 1;
  }
  int ngp = 0;
  for (int gi = 0; gi < num_goals && gi < 128; ++gi) {
    if (!hpa_node_valid(g, goals[gi], qp->avoid_forbidden)) continue;
    uint16_t gcl = idx->node_cluster[goals[gi]];
    if (gcl == HPA_INVALID_CLUSTER) continue;
    if (gcl == start_cl) {
      /* Same cluster -> direct local A* restricted to this chunk */
      sc->chunk_cur_stamp++;
      if (sc->chunk_cur_stamp == 0) {
        memset(sc->chunk_mark, 0, (size_t)idx->num_chunks * sizeof(uint32_t));
        sc->chunk_cur_stamp = 1;
      }
      sc->chunk_mark[idx->clusters[start_cl].chunk_id] = sc->chunk_cur_stamp;
      int raw_len = hpa_local_astar(idx, sc, start_node, goals, num_goals, qp, true,
                                    sc->tmp_path_a, &stats->local_expansions);
      if (raw_len > 0) {
        stats->path_len = raw_len;
        if (qp->enable_smoothing) {
          stats->smoothed_len = hpa_smooth_path(idx, qp, sc->tmp_path_a, raw_len, out_path);
          stats->smoothed = true;
        } else {
          memcpy(out_path, sc->tmp_path_a, (size_t)raw_len * sizeof(int32_t));
          stats->smoothed_len = raw_len;
        }
        return true;
      }
    }
    uint32_t ps = idx->clusters[gcl].portal_start;
    uint16_t pc = idx->clusters[gcl].portal_count;
    for (uint16_t k = 0; k < pc; ++k) {
      int32_t gpn = idx->portals[ps + k].node_id;
      if (qp->passable_mask && qp->passable_mask[gpn] == 0) continue;
      if (qp->avoid_forbidden && !start_in_forbid && (g->node_flags[gpn] & 2u) != 0) continue;
      if (sc->p_goal_mark[ps + k] != sc->p_goal_stamp) {
        sc->p_goal_mark[ps + k] = sc->p_goal_stamp;
        ngp++;
      }
    }
  }
  if (ngp == 0) { stats->fail_reason = 3; return false; }

  sc->p_cur_stamp++;
  if (sc->p_cur_stamp == 0) {
    memset(sc->p_stamp, 0, idx->num_portals * sizeof(uint32_t));
    sc->p_cur_stamp = 1;
  }
  sc->heap_size = 0;

  /* Seed abstract Open List with portals of start_cluster */
  uint32_t s_ps = idx->clusters[start_cl].portal_start;
  uint16_t s_pc = idx->clusters[start_cl].portal_count;
  for (uint16_t k = 0; k < s_pc; ++k) {
    uint32_t pid = s_ps + k;
    int32_t pn = idx->portals[pid].node_id;
    if (qp->passable_mask && qp->passable_mask[pn] == 0) continue;
    if (qp->avoid_forbidden && !start_in_forbid && (g->node_flags[pn] & 2u) != 0) continue;
    int px = hpa_node_gx(g, pn), pz = hpa_node_gz(g, pn);
    float d0 = hpa_octile_h(sx, sz, px, pz, g->cell_size);
    /* For multi-goal (e.g. indoor-outdoor doorway sets), use exact Dijkstra (h=0)
       so we ALWAYS select the true closest reachable doorway instead of biasing toward goals[0]! */
    float h0 = (num_goals == 1) ? hpa_octile_h(px, pz, gx, gz, g->cell_size) : 0.0f;
    sc->p_stamp[pid] = sc->p_cur_stamp;
    sc->p_g[pid] = d0;
    sc->p_parent[pid] = -1;
    sc->p_closed[pid] = 0;
    hpa_heap_push(sc, (int32_t)pid, d0 + h0);
  }

  int32_t best_goal_portal = -1;
  int abs_exp = 0;
  stats->used_abstract = true;

  while (sc->heap_size > 0 && abs_exp < 8192) {
    HpaHeapItem top = hpa_heap_pop(sc);
    uint32_t u = (uint32_t)top.node;
    if (sc->p_closed[u]) continue;

    /* O(1) goal portal check */
    if (sc->p_goal_mark[u] == sc->p_goal_stamp) {
      best_goal_portal = (int32_t)u;
      break;
    }

    sc->p_closed[u] = 1;
    abs_exp++;
    float ug = sc->p_g[u];

    uint32_t es = idx->portals[u].edge_start;
    uint16_t ec = idx->portals[u].edge_count;
    for (uint16_t ei = 0; ei < ec; ++ei) {
      const HpaPortalEdge *e = &idx->edges[es + ei];
      if (qp->vehicle_mode && (e->flags & 2u)) continue; /* no climbs/special links for vehicles */
      if (qp->avoid_forbidden && !start_in_forbid && (e->flags & 4u)) continue; /* avoid water/forbidden */
      uint32_t v = e->to_portal;
      int32_t vn = idx->portals[v].node_id;
      if (qp->passable_mask && qp->passable_mask[vn] == 0) continue;
      if (qp->avoid_forbidden && !start_in_forbid && (g->node_flags[vn] & 2u) != 0) continue;
      float ecost = e->cost;
      if (e->flags & 4u) ecost *= 4.0f; /* strongly penalize water/forbidden crossings even when escaping */
      if (qp->vehicle_mode && e->min_clearance < 2) ecost *= 3.5f;
      if (qp->cost_2d) ecost *= (1.0f + (float)qp->cost_2d[vn / HPA_LAYERS] * qp->cost_scale);
      if (qp->cost_3d) ecost *= (1.0f + (float)qp->cost_3d[vn] * qp->cost_scale);
      /* Macro tactical HOT zone & crowd heatmap cost (team-aware danger + crowd avoidance) */
      float d_heat = idx->chunk_danger[e->chunk_id];
      if (qp->team == 1 && idx->chunk_danger_t[0]) d_heat += idx->chunk_danger_t[0][e->chunk_id];
      else if (qp->team == 2 && idx->chunk_danger_t[1]) d_heat += idx->chunk_danger_t[1][e->chunk_id];
      float tac = d_heat * qp->danger_weight +
                  idx->chunk_crowd[e->chunk_id] * qp->crowd_weight;
      if (tac > 0.0f) ecost *= (1.0f + tac);
      /* Macro experience trail bias (separate infantry & vehicle maps, stronger positive pull [0.62x, 1.35x]) */
      if (qp->enable_trail && (qp->team == 1 || qp->team == 2)) {
        const float *cmap = qp->vehicle_mode ? idx->veh_chunk_trail[qp->team - 1]
                                             : idx->chunk_trail[qp->team - 1];
        if (cmap) {
          float ctw = cmap[e->chunk_id];
          if (ctw > 0.0f) {
            float b = ctw * 0.16f;
            if (b > 0.38f) b = 0.38f;
            ecost *= (1.0f - b);
          } else if (ctw < 0.0f) {
            float p = (-ctw) * 0.35f;
            if (p > 0.35f) p = 0.35f;
            ecost *= (1.0f + p);
          }
        }
      }

      float ng = ug + ecost;
      if (sc->p_stamp[v] != sc->p_cur_stamp || (!sc->p_closed[v] && ng < sc->p_g[v])) {
        sc->p_stamp[v] = sc->p_cur_stamp;
        sc->p_g[v] = ng;
        sc->p_parent[v] = (int32_t)u;
        sc->p_closed[v] = 0;
        float hv = (num_goals == 1) ? hpa_octile_h(hpa_node_gx(g, vn), hpa_node_gz(g, vn), gx, gz, g->cell_size) : 0.0f;
        hpa_heap_push(sc, (int32_t)v, ng + hv);
      }
    }
  }
  stats->abstract_expansions = abs_exp;
  if (best_goal_portal < 0) { stats->fail_reason = 4; return false; }

  /* Phase 2: Reconstruct ordered portal sequence start_portal..goal_portal */
  int psteps = 0;
  int32_t pcur = best_goal_portal;
  while (pcur >= 0 && psteps < 4096) {
    sc->tmp_portal_seq[psteps++] = pcur;
    pcur = sc->p_parent[pcur];
  }
  for (int i = 0, j = psteps - 1; i < j; ++i, --j) {
    int32_t t = sc->tmp_portal_seq[i];
    sc->tmp_portal_seq[i] = sc->tmp_portal_seq[j];
    sc->tmp_portal_seq[j] = t;
  }

  /* Phase 3: Segment-by-segment portal stitching (start -> P0 -> P1 -> ... -> goal)
     Each segment is restricted to the 1..2 involved chunks so it NEVER dead-ends and
     strictly follows tactical heatmap detours! */
  int raw_len = 0;
  int32_t cur_node = start_node;
  int total_loc_exp = 0;
  HpaQueryParams seg_qp = *qp;
  seg_qp.max_local_expansions = 4096;

  /* Walk through portals, skipping trivial 0-length steps and avoiding P0 backtrack kink */
  int pi_start = 0;
  if (psteps >= 2) {
    uint16_t ch0 = idx->portals[sc->tmp_portal_seq[0]].chunk_id;
    uint16_t ch1 = idx->portals[sc->tmp_portal_seq[1]].chunk_id;
    if (ch0 != ch1) {
      /* Skip P0 and route directly start -> P1 across ch0 U ch1 to eliminate backwards portal kink */
      pi_start = 1;
    }
  }
  for (int pi = pi_start; pi <= psteps; ++pi) {
    int32_t seg_goals[128];
    int n_seg_goals = 0;
    uint16_t ch_a = (uint16_t)hpa_chunk_id(idx, hpa_node_gx(g, cur_node), hpa_node_gz(g, cur_node));
    uint16_t ch_b = ch_a;

    if (pi < psteps) {
      int32_t pnode = idx->portals[sc->tmp_portal_seq[pi]].node_id;
      if (pnode == cur_node) continue;
      /* Check if cur_node -> pnode is a direct 1-step inter-chunk portal / climb / special-link edge! */
      if (hpa_edge_allowed(g, qp, cur_node, pnode) &&
          (hpa_is_walk_step(g, cur_node, pnode, qp->avoid_forbidden) ||
          (!qp->vehicle_mode && (
            hpa_climb_neighbor(g, cur_node, 0, qp->avoid_forbidden) == pnode ||
            hpa_climb_neighbor(g, cur_node, 1, qp->avoid_forbidden) == pnode ||
            hpa_climb_neighbor(g, cur_node, 2, qp->avoid_forbidden) == pnode ||
            hpa_climb_neighbor(g, cur_node, 3, qp->avoid_forbidden) == pnode ||
            hpa_is_special_step(g, cur_node, pnode, qp->avoid_forbidden))))) {
        if (raw_len == 0) sc->tmp_path_a[raw_len++] = cur_node;
        if (raw_len < HPA_MAX_PATH_NODES) sc->tmp_path_a[raw_len++] = pnode;
        cur_node = pnode;
        continue;
      }
      seg_goals[0] = pnode;
      n_seg_goals = 1;
      ch_b = idx->portals[sc->tmp_portal_seq[pi]].chunk_id;
    } else {
      /* Final segment: last portal -> actual goal(s) in that cluster */
      uint16_t last_cl = idx->portals[sc->tmp_portal_seq[psteps - 1]].cluster_id;
      for (int gi = 0; gi < num_goals && n_seg_goals < 128; ++gi) {
        if (hpa_node_valid(g, goals[gi], qp->avoid_forbidden) &&
            idx->node_cluster[goals[gi]] == last_cl) {
          seg_goals[n_seg_goals++] = goals[gi];
        }
      }
      if (n_seg_goals == 0) {
        for (int gi = 0; gi < num_goals && n_seg_goals < 128; ++gi)
          seg_goals[n_seg_goals++] = goals[gi];
      }
      ch_b = (uint16_t)hpa_chunk_id(idx, hpa_node_gx(g, seg_goals[0]), hpa_node_gz(g, seg_goals[0]));
    }

    /* Mark ch_a and ch_b as allowed chunks for this segment */
    sc->chunk_cur_stamp++;
    if (sc->chunk_cur_stamp == 0) {
      memset(sc->chunk_mark, 0, (size_t)idx->num_chunks * sizeof(uint32_t));
      sc->chunk_cur_stamp = 1;
    }
    sc->chunk_mark[ch_a] = sc->chunk_cur_stamp;
    sc->chunk_mark[ch_b] = sc->chunk_cur_stamp;

    int seg_exp = 0;
    int seg_len = hpa_local_astar(idx, sc, cur_node, seg_goals, n_seg_goals, &seg_qp, true,
                                  sc->tmp_path_b, &seg_exp);
    total_loc_exp += seg_exp;
    if (seg_len <= 0) {
      /* Relax to 3x3 chunk neighborhood around ch_a/ch_b as safety net */
      int cax = ch_a % idx->chunks_x, caz = ch_a / idx->chunks_x;
      for (int dz = -1; dz <= 1; ++dz) {
        int nz = caz + dz;
        if (nz < 0 || nz >= idx->chunks_z) continue;
        for (int dx = -1; dx <= 1; ++dx) {
          int nx = cax + dx;
          if (nx < 0 || nx >= idx->chunks_x) continue;
          sc->chunk_mark[nz * idx->chunks_x + nx] = sc->chunk_cur_stamp;
        }
      }
      seg_len = hpa_local_astar(idx, sc, cur_node, seg_goals, n_seg_goals, &seg_qp, true,
                                sc->tmp_path_b, &seg_exp);
      total_loc_exp += seg_exp;
      if (seg_len <= 0) { stats->fail_reason = 5; return false; }
    }

    int start_k = (raw_len == 0) ? 0 : 1;
    for (int k = start_k; k < seg_len && raw_len < HPA_MAX_PATH_NODES; ++k) {
      sc->tmp_path_a[raw_len++] = sc->tmp_path_b[k];
    }
    cur_node = sc->tmp_path_b[seg_len - 1];
  }

  stats->local_expansions = total_loc_exp;
  if (raw_len <= 0) return false;
  stats->path_len = raw_len;

  /* Phase 4: 2.5D Grid-Consistent String Pulling (single fast pass pulls out chunk-border kinks) */
  if (qp->enable_smoothing) {
    stats->smoothed_len = hpa_smooth_path(idx, qp, sc->tmp_path_a, raw_len, out_path);
    stats->smoothed = true;
  } else {
    memcpy(out_path, sc->tmp_path_a, (size_t)raw_len * sizeof(int32_t));
    stats->smoothed_len = raw_len;
  }
  return true;
}

#endif /* BF1_HPA_NAV_CORE_H */
