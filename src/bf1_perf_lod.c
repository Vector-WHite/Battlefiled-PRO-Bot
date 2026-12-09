#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <string.h>
#include <math.h>
#include "bf1_perf_lod.h"
#include "bf1_hal.h"

typedef struct {
  uint64_t key;
  uint64_t tick;
  uint32_t generation;
  uint8_t  clear;
} Bf1RayCacheEntry;

static bool             g_lod_enabled   = true;
static bool             g_ray_enabled   = true;
static bool             g_snap_enabled  = true;
static bool             g_boost_enabled = true;
static uint32_t         g_snap_ms       = 100u;

static SRWLOCK          g_snap_lock = SRWLOCK_INIT;
static Bf1SoldierSnap   g_snap;
static SRWLOCK          g_ray_locks[BF1_PERF_RAY_STRIPES];
static Bf1RayCacheEntry g_ray_cache[BF1_PERF_RAY_SLOTS];

static volatile LONG    g_worker_started = 0;
static volatile LONG    g_worker_stop    = 0;
static volatile LONG    g_sim_boosted    = 0;
static volatile LONG    g_scan_skips     = 0;
static volatile LONG    g_ray_hits       = 0;
static volatile LONG    g_ray_misses     = 0;

/* Lock-free atomic mirrors for hot simulation-thread checks */
static volatile LONG    g_anchor_valid   = 0;
static volatile LONG    g_anchor_count   = 0;
static float            g_anchor_x       = 0.0f;
static float            g_anchor_z       = 0.0f;
static Bf1Addr          g_anchor_local   = 0;

static void snap_refresh_locked(uint64_t now_ms) {
  g_snap.world        = bf1_hal_server_world();
  g_snap.generation   = bf1_hal_generation();
  g_snap.at_ms        = now_ms;
  g_snap.local_player = 0;
  g_snap.local_body   = 0;
  g_snap.has_local    = false;

  uint32_t n = bf1_hal_read_soldiers(g_snap.rows, BF1_MAX_SOLDIERS);
  g_snap.count = n;
  for (uint32_t i = 0; i < n; ++i) {
    const Bf1SoldierRow *r = &g_snap.rows[i];
    if (!g_snap.has_local && r->alive && r->is_local && r->player && r->body &&
        isfinite(r->pos.x) && isfinite(r->pos.z)) {
      g_snap.local_player = r->player;
      g_snap.local_body   = r->body;
      g_snap.local_pos    = r->pos;
      g_snap.has_local    = true;
    }
  }

  __atomic_store_n(&g_anchor_count, (LONG)n, __ATOMIC_RELAXED);
  __atomic_store_n(&g_anchor_local, g_snap.local_body, __ATOMIC_RELAXED);
  if (g_snap.has_local) {
    g_anchor_x = g_snap.local_pos.x;
    g_anchor_z = g_snap.local_pos.z;
    __atomic_store_n(&g_anchor_valid, 1, __ATOMIC_RELEASE);
  } else {
    __atomic_store_n(&g_anchor_valid, 0, __ATOMIC_RELEASE);
  }
}

static DWORD WINAPI snap_worker_proc(LPVOID unused) {
  (void)unused;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  while (InterlockedCompareExchange(&g_worker_stop, 0, 0) == 0) {
    if (bf1_hal_is_ready() && g_snap_enabled) {
      uint64_t now = GetTickCount64();
      AcquireSRWLockExclusive(&g_snap_lock);
      snap_refresh_locked(now);
      ReleaseSRWLockExclusive(&g_snap_lock);
    }
    Sleep(g_snap_ms);
  }
  return 0;
}

void bf1_perf_init(const Bf1ProBotConfig *cfg) {
  if (cfg) {
    g_lod_enabled   = cfg->enable_multibot_lod;
    g_ray_enabled   = cfg->enable_ray_cache;
    g_snap_enabled  = cfg->enable_snap_worker;
    g_boost_enabled = cfg->boost_sim_thread;
    g_snap_ms       = cfg->snap_interval_ms ? cfg->snap_interval_ms : 100u;
  }
  for (unsigned i = 0; i < BF1_PERF_RAY_STRIPES; ++i) {
    InitializeSRWLock(&g_ray_locks[i]);
  }
  memset(g_ray_cache, 0, sizeof(g_ray_cache));
  memset(&g_snap, 0, sizeof(g_snap));
}

void bf1_perf_start_worker(void) {
  if (!g_snap_enabled) return;
  if (InterlockedCompareExchange(&g_worker_started, 1, 0) != 0) return;
  InterlockedExchange(&g_worker_stop, 0);
  HANDLE h = CreateThread(NULL, 0, snap_worker_proc, NULL, 0, NULL);
  if (h) CloseHandle(h);
}

void bf1_perf_shutdown(void) {
  InterlockedExchange(&g_worker_stop, 1);
}

const Bf1SoldierSnap *bf1_perf_snap_acquire(void) {
  AcquireSRWLockShared(&g_snap_lock);
  return &g_snap;
}

void bf1_perf_snap_release(void) {
  ReleaseSRWLockShared(&g_snap_lock);
}

int32_t bf1_perf_active_count(void) {
  return (int32_t)__atomic_load_n(&g_anchor_count, __ATOMIC_RELAXED);
}

bool bf1_perf_lod_should_skip_scan(uint32_t bot_idx, const Bf1Vec3 *origin) {
  if (!g_lod_enabled || !bf1_hal_is_ready() || bot_idx >= BF1_MAX_BOTS || !origin) return false;

  LONG active = __atomic_load_n(&g_anchor_count, __ATOMIC_RELAXED);
  if (active < BF1_PERF_LOD_MIN_BOTS) return false;

  if (g_boost_enabled && active >= 64 && InterlockedCompareExchange(&g_sim_boosted, 1, 0) == 0) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  }

  /* Fast lock-free check whether this bot currently has an active combat target */
  bool has_target = false;
  const Bf1ModOffsets *off = bf1_hal_offsets();
  Bf1Addr mod = bf1_hal_mod_base();
  if (mod && off->combat_table) {
    Bf1Addr row = mod + off->combat_table + (Bf1Addr)bot_idx * BF1_COMBAT_STRIDE;
    has_target = ((__atomic_load_n((const uint32_t *)(row + 0x5cu), __ATOMIC_RELAXED) & 0xffu) != 0) &&
                 (__atomic_load_n((const Bf1Addr *)row, __ATOMIC_RELAXED) != 0);
  }

  /* 3-tier adaptive radii & scan strides */
  float near_m = 90.0f;
  float mid_m  = 170.0f;
  uint32_t mid_stride      = 2u;
  uint32_t far_tgt_stride  = 3u;
  uint32_t far_idle_stride = 4u;

  if (active >= 180) {
    near_m = 55.0f;
    mid_m  = 115.0f;
    mid_stride      = has_target ? 2u : 3u;
    far_tgt_stride  = 5u;
    far_idle_stride = 6u;
  } else if (active >= 110) {
    near_m = 70.0f;
    mid_m  = 140.0f;
    mid_stride      = 2u;
    far_tgt_stride  = 4u;
    far_idle_stride = 5u;
  }

  uint32_t stride = 1u;
  if (__atomic_load_n(&g_anchor_valid, __ATOMIC_ACQUIRE)) {
    float dx = origin->x - g_anchor_x;
    float dz = origin->z - g_anchor_z;
    if (isfinite(dx) && isfinite(dz)) {
      float d2 = dx * dx + dz * dz;
      if (d2 <= near_m * near_m) return false;
      if (d2 <= mid_m * mid_m) stride = mid_stride;
      else stride = has_target ? far_tgt_stride : far_idle_stride;
    }
  } else if (active >= 160) {
    stride = 4u;
  } else if (active >= 64) {
    stride = 2u;
  }

  if (stride <= 1u) return false;
  uint64_t tick = bf1_hal_tick();
  if (((tick + bot_idx) % stride) == 0) return false;

  if (has_target) {
    bf1_hal_write_combat_last_seen(bot_idx, tick);
  }
  InterlockedIncrement(&g_scan_skips);
  return true;
}

static uint64_t make_ray_key(const Bf1Vec3 *a, const Bf1Vec3 *b, Bf1Addr owner, Bf1Addr target) {
  int32_t ax = (int32_t)floorf(a->x * 0.6666667f);
  int32_t ay = (int32_t)floorf(a->y * 0.6666667f);
  int32_t az = (int32_t)floorf(a->z * 0.6666667f);
  int32_t bx = (int32_t)floorf(b->x * 0.6666667f);
  int32_t by = (int32_t)floorf(b->y * 0.6666667f);
  int32_t bz = (int32_t)floorf(b->z * 0.6666667f);
  uint64_t h = (uint64_t)owner ^ ((uint64_t)target * UINT64_C(0x9e3779b97f4a7c15));
  h ^= ((uint64_t)(uint32_t)ax << 32) ^ (uint32_t)az;
  h *= UINT64_C(0xbf58476d1ce4e5b9);
  h ^= ((uint64_t)(uint32_t)bx << 32) ^ (uint32_t)bz;
  h *= UINT64_C(0x94d049bb133111eb);
  h ^= ((uint64_t)(uint32_t)ay << 16) ^ (uint32_t)by;
  return h ^ (h >> 31);
}

static uint64_t current_ray_ttl(void) {
  LONG active = __atomic_load_n(&g_anchor_count, __ATOMIC_RELAXED);
  if (active >= 170) return 8u;
  if (active >= 100) return 6u;
  return BF1_PERF_RAY_TTL_BASE;
}

bool bf1_perf_ray_lookup(const Bf1Vec3 *a, const Bf1Vec3 *b,
                         Bf1Addr owner, Bf1Addr target,
                         uint64_t *out_key, bool *out_clear) {
  if (!g_ray_enabled || !a || !b || !out_key || !out_clear) return false;
  *out_key = 0;

  /* Always bypass cache for rays involving the local human player */
  Bf1Addr local = __atomic_load_n(&g_anchor_local, __ATOMIC_RELAXED);
  if (local && (owner == local || target == local)) return false;

  if (!isfinite(a->x) || !isfinite(a->y) || !isfinite(a->z) ||
      !isfinite(b->x) || !isfinite(b->y) || !isfinite(b->z)) {
    return false;
  }

  uint64_t key = make_ray_key(a, b, owner, target);
  *out_key = key;
  uint64_t tick = bf1_hal_tick();
  uint32_t gen  = bf1_hal_generation();
  uint32_t slot = (uint32_t)(key & (BF1_PERF_RAY_SLOTS - 1u));
  SRWLOCK *lk   = &g_ray_locks[slot & (BF1_PERF_RAY_STRIPES - 1u)];

  if (!TryAcquireSRWLockShared(lk)) return false;
  const Bf1RayCacheEntry *e = &g_ray_cache[slot];
  bool hit = (e->key == key) && (e->generation == gen) &&
             (tick >= e->tick) && ((tick - e->tick) <= current_ray_ttl());
  if (hit) *out_clear = (e->clear != 0);
  ReleaseSRWLockShared(lk);

  if (hit) InterlockedIncrement(&g_ray_hits);
  else     InterlockedIncrement(&g_ray_misses);
  return hit;
}

void bf1_perf_ray_store(uint64_t key, bool clear) {
  if (!g_ray_enabled || !key) return;
  uint64_t tick = bf1_hal_tick();
  uint32_t gen  = bf1_hal_generation();
  uint32_t slot = (uint32_t)(key & (BF1_PERF_RAY_SLOTS - 1u));
  SRWLOCK *lk   = &g_ray_locks[slot & (BF1_PERF_RAY_STRIPES - 1u)];
  if (!TryAcquireSRWLockExclusive(lk)) return;
  g_ray_cache[slot].key        = key;
  g_ray_cache[slot].tick       = tick;
  g_ray_cache[slot].generation = gen;
  g_ray_cache[slot].clear      = clear ? 1u : 0u;
  ReleaseSRWLockExclusive(lk);
}

void bf1_perf_drain_metrics(Bf1PerfMetrics *out) {
  if (!out) return;
  out->scan_skips = (int32_t)InterlockedExchange(&g_scan_skips, 0);
  out->ray_hits   = (int32_t)InterlockedExchange(&g_ray_hits, 0);
  out->ray_misses = (int32_t)InterlockedExchange(&g_ray_misses, 0);
}
