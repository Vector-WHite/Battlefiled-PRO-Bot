#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "bf1_hpa_nav.h"
#include "bf1_hal.h"
#include "hpa_nav_core.h"

typedef struct {
  Bf1Addr  grid_ptr;
  uint32_t serial;
} Bf1HpaBuildJob;

static bool          g_hpa_enabled      = true;
static bool          g_hpa_smoothing    = true;
static bool          g_hpa_crowd_spread = true;

static SRWLOCK       g_idx_lock         = SRWLOCK_INIT;
static HpaIndex     *g_idx              = NULL;
static Bf1Addr       g_idx_grid_ptr     = 0;
static uint32_t      g_idx_serial       = 0;
static volatile LONG g_build_busy       = 0;
static uint64_t      g_last_decay_ms    = 0;

static volatile LONG   g_stat_hits      = 0;
static volatile LONG   g_stat_veh_hits  = 0;
static volatile LONG   g_stat_fallbacks = 0;
static volatile LONG64 g_stat_total_us  = 0;

static _Thread_local HpaScratch      g_tls_scratch;
static _Thread_local int32_t        *g_tls_out   = NULL;
static _Thread_local bool            g_tls_ready = false;

static bool tls_ensure(void) {
  if (g_tls_ready) return true;
  if (!hpa_scratch_init(&g_tls_scratch)) return false;
  g_tls_out = (int32_t *)malloc((size_t)HPA_MAX_PATH_NODES * sizeof(int32_t));
  if (!g_tls_out) {
    hpa_scratch_free(&g_tls_scratch);
    return false;
  }
  g_tls_ready = true;
  return true;
}

static DWORD WINAPI hpa_build_worker(LPVOID arg) {
  Bf1HpaBuildJob job = *(Bf1HpaBuildJob *)arg;
  HeapFree(GetProcessHeap(), 0, arg);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

  Bf1NavGridView gv;
  if (!bf1_hal_read_navgrid(job.grid_ptr, &gv) || !gv.node_y || !gv.node_flags ||
      !gv.walk_edge_mask || !gv.climb_mask ||
      gv.width <= 0 || gv.height <= 0 || gv.width > 4096 || gv.height > 4096) {
    InterlockedExchange(&g_build_busy, 0);
    return 0;
  }

  HpaGridView hg;
  memset(&hg, 0, sizeof(hg));
  hg.origin_x    = gv.origin_x;
  hg.origin_z    = gv.origin_z;
  hg.cell_size   = gv.cell_size;
  hg.width       = gv.width;
  hg.height      = gv.height;
  hg.total_nodes = gv.width * gv.height * HPA_LAYERS;
  hg.node_y      = gv.node_y;
  hg.node_flags  = gv.node_flags;
  hg.walk_mask   = gv.walk_edge_mask;
  hg.climb_mask  = gv.climb_mask;
  hg.edge_block  = gv.edge_block_mask;

  const Bf1ModOffsets *off = bf1_hal_offsets();
  Bf1Addr mod = bf1_hal_mod_base();
  if (mod && off->nav_spec_buckets && off->nav_spec_entries) {
    hg.spec_grid_addr = (uint64_t)job.grid_ptr;
    hg.spec_buckets   = (const int32_t *)(mod + off->nav_spec_buckets);
    hg.spec_entries   = (const HpaSpecialLinkEntry *)(mod + off->nav_spec_entries);
  }

  uint64_t map_hash = ((uint64_t)(uint32_t)gv.width << 32) | (uint32_t)gv.height;
  map_hash ^= (uint64_t)job.serial * UINT64_C(0x9e3779b97f4a7c15);

  HpaIndex *built = (HpaIndex *)calloc(1, sizeof(HpaIndex));
  if (built && hpa_index_build(built, &hg, map_hash)) {
    AcquireSRWLockExclusive(&g_idx_lock);
    HpaIndex *old = g_idx;
    g_idx          = built;
    g_idx_grid_ptr = job.grid_ptr;
    g_idx_serial   = job.serial;
    ReleaseSRWLockExclusive(&g_idx_lock);
    if (old) {
      hpa_index_free(old);
      free(old);
    }
  } else if (built) {
    free(built);
  }

  InterlockedExchange(&g_build_busy, 0);
  return 0;
}

static void request_build_async(Bf1Addr grid_ptr, uint32_t serial) {
  if (InterlockedCompareExchange(&g_build_busy, 1, 0) != 0) return;
  Bf1HpaBuildJob *job = (Bf1HpaBuildJob *)HeapAlloc(GetProcessHeap(), 0, sizeof(*job));
  if (!job) {
    InterlockedExchange(&g_build_busy, 0);
    return;
  }
  job->grid_ptr = grid_ptr;
  job->serial   = serial;
  HANDLE h = CreateThread(NULL, 0, hpa_build_worker, job, 0, NULL);
  if (h) CloseHandle(h);
  else {
    HeapFree(GetProcessHeap(), 0, job);
    InterlockedExchange(&g_build_busy, 0);
  }
}

void bf1_hpa_nav_init(const Bf1ProBotConfig *cfg) {
  if (cfg) {
    g_hpa_enabled      = cfg->enable_hpa_nav;
    g_hpa_smoothing    = cfg->hpa_nav_smoothing;
    g_hpa_crowd_spread = cfg->hpa_nav_crowd_spread;
  }
  g_last_decay_ms = GetTickCount64();
}

void bf1_hpa_nav_shutdown(void) {
  AcquireSRWLockExclusive(&g_idx_lock);
  if (g_idx) {
    hpa_index_free(g_idx);
    free(g_idx);
    g_idx = NULL;
  }
  g_idx_grid_ptr = 0;
  g_idx_serial   = 0;
  ReleaseSRWLockExclusive(&g_idx_lock);
}

bool bf1_hpa_nav_try_step(Bf1Addr query, int32_t *out_state) {
  if (!g_hpa_enabled || !query || !out_state) return false;

  Bf1Addr grid = bf1_hal_read_ptr(query);
  if (!grid) return false;
  uint32_t q_serial = bf1_hal_read_u32(grid + 0x70u);

  AcquireSRWLockShared(&g_idx_lock);
  HpaIndex *idx = g_idx;
  if (!idx || g_idx_grid_ptr != grid || g_idx_serial != q_serial) {
    ReleaseSRWLockShared(&g_idx_lock);
    request_build_async(grid, q_serial);
    return false;
  }

  if (!tls_ensure()) {
    ReleaseSRWLockShared(&g_idx_lock);
    return false;
  }

  /* Refresh live dynamic edge_block pointer (wall destruction) */
  idx->grid.edge_block = (const uint8_t *)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(grid + 0x78u));

  int32_t start_node = *(const int32_t *)(uintptr_t)(query + 0x20u);
  int32_t multi_n    = *(const int32_t *)(uintptr_t)(query + 0x910u);
  int32_t goals[128];
  int ng = 0;
  if (multi_n > 0) {
    if (multi_n > 128) multi_n = 128;
    const int32_t *garr = (const int32_t *)(uintptr_t)(query + 0x710u);
    for (int i = 0; i < multi_n; ++i) goals[ng++] = garr[i];
  } else {
    goals[0] = *(const int32_t *)(uintptr_t)(query + 0x24u);
    ng = 1;
  }

  int32_t *parent_arr = (int32_t *)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x50u));
  if (!parent_arr) {
    ReleaseSRWLockShared(&g_idx_lock);
    return false;
  }

  bool vehicle_mode    = (*(const int32_t *)(uintptr_t)(query + 0x80u) != 0);
  bool avoid_forbidden = (*(const int32_t *)(uintptr_t)(query + 0x3a4u) != 0);
  const uint8_t *cost_2d = (const uint8_t *)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x3b8u));
  const uint8_t *cost_3d = (const uint8_t *)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x3c8u));

  HpaEdgeFilterFn edge_cb     = (HpaEdgeFilterFn)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x70u));
  void           *edge_ctx    = (void *)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x78u));
  const uint8_t  *filter_blob = (const uint8_t *)(uintptr_t)(query + 0x68u);
  const uint8_t  *pass_mask   = (const uint8_t *)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x68u));

  HpaQueryParams qp;
  memset(&qp, 0, sizeof(qp));
  qp.cost_2d              = cost_2d;
  qp.cost_3d              = cost_3d;
  qp.cost_scale           = 0.05f;
  qp.danger_weight        = 0.0f;
  qp.crowd_weight         = g_hpa_crowd_spread ? 0.8f : 0.0f;
  qp.climb_penalty        = 8.0f;
  qp.vehicle_mode         = vehicle_mode;
  qp.avoid_forbidden      = avoid_forbidden;
  qp.enable_smoothing     = vehicle_mode ? false : g_hpa_smoothing;
  qp.enable_trail         = false;
  qp.max_local_expansions = 12000;
  qp.edge_filter_cb       = edge_cb;
  qp.edge_filter_ctx      = edge_ctx;
  qp.filter_blob          = filter_blob;
  qp.passable_mask        = pass_mask;

  LARGE_INTEGER qpc0, qpc1, qpf;
  QueryPerformanceCounter(&qpc0);

  HpaQueryStats st;
  bool ok = hpa_find_path(idx, &g_tls_scratch, start_node, goals, ng, &qp, g_tls_out, &st);

  /* Strict native-parity check for vehicle paths */
  const Bf1ModOffsets *off = bf1_hal_offsets();
  Bf1Addr mod = bf1_hal_mod_base();
  if (ok && vehicle_mode && st.smoothed_len > 0 && mod && off->fn_nav_walk_step) {
    typedef int (*NativeWalkStepFn)(Bf1Addr, int, uint8_t);
    NativeWalkStepFn native_step = (NativeWalkStepFn)(uintptr_t)(mod + off->fn_nav_walk_step);
    for (int i = 0; i < st.smoothed_len; ++i) {
      int32_t cur = g_tls_out[i];
      if (cur < 0 || cur >= idx->grid.total_nodes || (pass_mask && pass_mask[cur] == 0)) {
        ok = false;
        break;
      }
      if (i > 0) {
        int32_t prev = g_tls_out[i - 1];
        bool matched = false;
        for (uint8_t d = 0; d < 8; ++d) {
          if (native_step(grid, prev, d) == cur) { matched = true; break; }
        }
        if (!matched) { ok = false; break; }
      }
    }
  }

  QueryPerformanceCounter(&qpc1);
  QueryPerformanceFrequency(&qpf);
  LONG64 us = (qpf.QuadPart > 0) ? ((qpc1.QuadPart - qpc0.QuadPart) * 1000000LL / qpf.QuadPart) : 0;

  if (ok && st.smoothed_len > 0) {
    int len = st.smoothed_len;
    parent_arr[g_tls_out[0]] = -1;
    for (int i = 1; i < len; ++i) {
      parent_arr[g_tls_out[i]] = g_tls_out[i - 1];
    }
    *(int32_t *)(uintptr_t)(query + 0x24u) = g_tls_out[len - 1];
    *(int32_t *)(uintptr_t)(query + 0x38u) = st.abstract_expansions + st.local_expansions;
    *(int32_t *)(uintptr_t)(query + 0x3cu) = 1;

    if (g_hpa_crowd_spread && !vehicle_mode && len > 16) {
      int last_ch = -1;
      for (int i = 0; i < len; i += 12) {
        int ch = hpa_chunk_id(idx, hpa_node_gx(&idx->grid, g_tls_out[i]),
                              hpa_node_gz(&idx->grid, g_tls_out[i]));
        if (ch != last_ch) {
          float cv = idx->chunk_crowd[ch] + 0.12f;
          if (cv > 3.0f) cv = 3.0f;
          idx->chunk_crowd[ch] = cv;
          last_ch = ch;
        }
      }
    }

    uint64_t now = GetTickCount64();
    if (now >= g_last_decay_ms + 2000ULL) {
      g_last_decay_ms = now;
      for (int c = 0; c < idx->num_chunks; ++c) {
        if (idx->chunk_danger) idx->chunk_danger[c] *= 0.90f;
        if (idx->chunk_crowd)  idx->chunk_crowd[c]  *= 0.85f;
      }
    }

    ReleaseSRWLockShared(&g_idx_lock);
    InterlockedIncrement(&g_stat_hits);
    if (vehicle_mode) InterlockedIncrement(&g_stat_veh_hits);
    InterlockedAdd64(&g_stat_total_us, us);
    *out_state = 1;
    return true;
  }

  ReleaseSRWLockShared(&g_idx_lock);
  InterlockedIncrement(&g_stat_fallbacks);
  return false;
}

void bf1_hpa_nav_add_danger(float wx, float wz, float amount) {
  AcquireSRWLockShared(&g_idx_lock);
  if (g_idx && g_idx->chunk_danger && g_idx->grid.cell_size > 0.0f) {
    int gx = (int)floorf((wx - g_idx->grid.origin_x) / g_idx->grid.cell_size);
    int gz = (int)floorf((wz - g_idx->grid.origin_z) / g_idx->grid.cell_size);
    if (gx >= 0 && gx < g_idx->grid.width && gz >= 0 && gz < g_idx->grid.height) {
      int ch = hpa_chunk_id(g_idx, gx, gz);
      if (ch >= 0 && ch < g_idx->num_chunks) {
        float v = g_idx->chunk_danger[ch] + amount;
        if (v < 0.0f) v = 0.0f;
        if (v > 20.0f) v = 20.0f;
        g_idx->chunk_danger[ch] = v;
      }
    }
  }
  ReleaseSRWLockShared(&g_idx_lock);
}

void bf1_hpa_nav_decay_heatmaps(float danger_decay, float crowd_decay) {
  AcquireSRWLockShared(&g_idx_lock);
  if (g_idx) {
    for (int c = 0; c < g_idx->num_chunks; ++c) {
      if (g_idx->chunk_danger) g_idx->chunk_danger[c] *= danger_decay;
      if (g_idx->chunk_crowd)  g_idx->chunk_crowd[c]  *= crowd_decay;
    }
  }
  ReleaseSRWLockShared(&g_idx_lock);
}

void bf1_hpa_nav_get_stats(Bf1HpaNavStats *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->hits      = (int32_t)InterlockedCompareExchange(&g_stat_hits, 0, 0);
  out->veh_hits  = (int32_t)InterlockedCompareExchange(&g_stat_veh_hits, 0, 0);
  out->fallbacks = (int32_t)InterlockedCompareExchange(&g_stat_fallbacks, 0, 0);
  out->total_us  = (int64_t)__atomic_load_n(&g_stat_total_us, __ATOMIC_RELAXED);
  AcquireSRWLockShared(&g_idx_lock);
  if (g_idx) {
    out->index_ready = true;
    out->chunks      = (uint32_t)g_idx->num_chunks;
    out->portals     = g_idx->num_portals;
  }
  ReleaseSRWLockShared(&g_idx_lock);
}
