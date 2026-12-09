/* Multi-bot CPU/FPS optimization layer v2 (reusing existing spot_hooks):
   1. Multi-core offloaded soldier snapshot:
      A dedicated low-priority background worker thread refreshes the 255-soldier
      snapshot every 100 ms into a double-buffered table (zero ReadProcessMemory on
      the simulation thread during bot_hunt / foot_avoidance / LOD checks).
   2. Adaptive 3-tier distance-based combat scan LOD on MOD_SCAN (0x0b9c01 -> 0x66e60):
      -  32..109 bots: near < 90m (1x), mid 90..170m (1/2), far > 170m (1/3 tgt, 1/4 idle)
      - 110..179 bots: near < 70m (1x), mid 70..140m (1/2), far > 140m (1/4 tgt, 1/5 idle)
      - >= 180 bots  : near < 55m (1x), mid 55..115m (1/2 tgt, 1/3 idle), far > 115m (1/5 tgt, 1/6 idle)
      Skipped bots with an active target have combat_row+0x50 refreshed to cur_tick.
   3. 4096-slot, 16-way lock-striped spatial raycast cache on MOD_RAY (0x058e43 -> 0x80780):
      1.5 m quantized endpoints, adaptive TTL (4 / 6 / 8 ticks by bot count),
      always bypassed for rays involving the local player.
   4. Simulation thread priority boost (ABOVE_NORMAL once on first high-bot scan) so the
      single-threaded simulation loop gets P-core priority while Frostbite jobs use all cores. */

enum {
  PERF_LOD_MIN_BOTS = 32,
  PERF_LOD_NEAR_M = 90,
  PERF_LOD_MID_M = 170,
  PERF_SNAP_INTERVAL_MS = 100,
  PERF_RAY_SLOTS = 4096,
  PERF_RAY_STRIPES = 16,
  PERF_RAY_TTL_TICKS = 4
};

typedef struct {
  Addr player, body;
  SpotVec pos;
  unsigned team;
  BYTE alive;
} PerfSoldierRow;

typedef struct {
  Addr world;
  unsigned generation, count;
  ULONGLONG at_ms;
  Addr local_player, local_body;
  SpotVec local_pos;
  bool has_local;
  PerfSoldierRow rows[255];
} PerfSoldierSnap;

typedef struct {
  uint64_t key;
  uint64_t tick;
  unsigned generation;
  BYTE clear;
} PerfRayEntry;

static bool perf_lod_enabled = true;
static SRWLOCK perf_snap_lock = SRWLOCK_INIT;
static PerfSoldierSnap perf_snap;
static SRWLOCK perf_ray_locks[PERF_RAY_STRIPES];
static PerfRayEntry perf_ray_cache[PERF_RAY_SLOTS];

static volatile LONG perf_lod_scan_skips;
static volatile LONG perf_lod_ray_hits;
static volatile LONG perf_lod_ray_misses;
static volatile LONG perf_worker_started;
static volatile LONG perf_sim_boosted;

/* Atomic fast-read mirrors updated by background worker so hot paths need zero locks. */
static volatile LONG perf_anchor_valid;
static volatile LONG perf_anchor_count;
static float perf_anchor_x, perf_anchor_z;
static Addr perf_anchor_local_body;

static bool perf_is_bot_identity(Addr person) {
  Addr id = spot_ptr(person + 0x38);
  return id > UINT64_C(0x4246314400000000) && (id >> 8) == (UINT64_C(0x4246314400000000) >> 8);
}

static void perf_snap_refresh_locked(Addr mod, ULONGLONG now) {
  static BYTE raw[255][64];
  Addr world = spot_game ? spot_ptr(spot_game + SERVER_WORLD) : 0;
  unsigned gen = __atomic_load_n((const unsigned *)(mod + MOD_GENERATION), __ATOMIC_RELAXED);
  unsigned count = spot_int(mod + MOD_SOLDIER_COUNT);
  if (count > 255) count = 0;

  perf_snap.world = world;
  perf_snap.generation = gen;
  perf_snap.at_ms = now;
  perf_snap.count = 0;
  perf_snap.local_player = 0;
  perf_snap.local_body = 0;
  perf_snap.has_local = false;

  Addr local_id = spot_ptr(mod + MOD_LOCAL_ID);
  if (count && spot_read(mod + MOD_SOLDIER_ROWS, raw, count * sizeof raw[0])) {
    perf_snap.count = count;
    for (unsigned i = 0; i < count; ++i) {
      PerfSoldierRow *dst = perf_snap.rows + i;
      memcpy(&dst->player, raw[i], sizeof dst->player);
      memcpy(&dst->body, raw[i] + 8, sizeof dst->body);
      memcpy(&dst->pos, raw[i] + 0x10, sizeof dst->pos);
      memcpy(&dst->team, raw[i] + 0x1c, sizeof dst->team);
      dst->alive = raw[i][0x20] != 0;
      if (!perf_snap.has_local && dst->alive && dst->player && dst->body &&
          isfinite(dst->pos.x) && isfinite(dst->pos.z)) {
        bool is_local = local_id ? (spot_ptr(dst->player + 0x38) == local_id)
                                 : !perf_is_bot_identity(dst->player);
        if (is_local) {
          perf_snap.local_player = dst->player;
          perf_snap.local_body = dst->body;
          perf_snap.local_pos = dst->pos;
          perf_snap.has_local = true;
        }
      }
    }
  }

  __atomic_store_n(&perf_anchor_count, (LONG)perf_snap.count, __ATOMIC_RELAXED);
  __atomic_store_n(&perf_anchor_local_body, perf_snap.local_body, __ATOMIC_RELAXED);
  if (perf_snap.has_local) {
    perf_anchor_x = perf_snap.local_pos.x;
    perf_anchor_z = perf_snap.local_pos.z;
    __atomic_store_n(&perf_anchor_valid, 1, __ATOMIC_RELEASE);
  } else {
    __atomic_store_n(&perf_anchor_valid, 0, __ATOMIC_RELEASE);
  }
}

static DWORD WINAPI perf_snap_worker(LPVOID unused) {
  (void)unused;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  for (;;) {
    Addr mod = __atomic_load_n(&spot_mod, __ATOMIC_ACQUIRE);
    if (mod && perf_lod_enabled) {
      ULONGLONG now = GetTickCount64();
      AcquireSRWLockExclusive(&perf_snap_lock);
      perf_snap_refresh_locked(mod, now);
      ReleaseSRWLockExclusive(&perf_snap_lock);
    }
    Sleep(PERF_SNAP_INTERVAL_MS);
  }
  return 0;
}

static void perf_lod_start_worker(void) {
  if (InterlockedCompareExchange(&perf_worker_started, 1, 0) != 0) return;
  for (unsigned i = 0; i < PERF_RAY_STRIPES; ++i)
    InitializeSRWLock(perf_ray_locks + i);
  HANDLE h = CreateThread(NULL, 0, perf_snap_worker, NULL, 0, NULL);
  if (h) CloseHandle(h);
}

static void perf_snap_maybe_refresh(Addr mod, ULONGLONG now) {
  if (!mod) return;
  /* When the background worker is running, keep the sim thread completely free of RPM. */
  if (__atomic_load_n(&perf_worker_started, __ATOMIC_RELAXED) &&
      __atomic_load_n(&perf_snap.at_ms, __ATOMIC_RELAXED) != 0)
    return;
  ULONGLONG at = __atomic_load_n(&perf_snap.at_ms, __ATOMIC_RELAXED);
  if (now - at < PERF_SNAP_INTERVAL_MS) return;
  if (!TryAcquireSRWLockExclusive(&perf_snap_lock)) return;
  if (now - perf_snap.at_ms >= PERF_SNAP_INTERVAL_MS)
    perf_snap_refresh_locked(mod, now);
  ReleaseSRWLockExclusive(&perf_snap_lock);
}

/* Shared-read snapshot helper for bot_hunt.inc & foot_avoidance.inc.
   Returns pointer to locked snapshot; caller MUST call perf_snap_release(). */
static const PerfSoldierSnap *perf_snap_acquire(Addr mod, ULONGLONG now) {
  perf_snap_maybe_refresh(mod, now);
  AcquireSRWLockShared(&perf_snap_lock);
  return &perf_snap;
}

static void perf_snap_release(void) {
  ReleaseSRWLockShared(&perf_snap_lock);
}

/* Adaptive distance-based LOD gate for MOD_SCAN (0x66e60).
   Returns true when this tick's scan can be safely skipped. */
static bool perf_lod_skip_scan(unsigned idx, const SpotVec *origin) {
  if (!perf_lod_enabled || !spot_mod || idx >= 255 || !origin) return false;
  ULONGLONG now = GetTickCount64();
  perf_snap_maybe_refresh(spot_mod, now);

  LONG active = __atomic_load_n(&perf_anchor_count, __ATOMIC_RELAXED);
  if (active < PERF_LOD_MIN_BOTS) return false;

  if (active >= 64 && InterlockedCompareExchange(&perf_sim_boosted, 1, 0) == 0)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

  Addr row = spot_mod + MOD_COMBAT + 504u * idx;
  bool has_target = (__atomic_load_n((unsigned *)(row + 0x5c), __ATOMIC_RELAXED) & 0xff) != 0 &&
                    __atomic_load_n((Addr *)row, __ATOMIC_RELAXED) != 0;

  /* Adaptive radii and strides by active bot tier. */
  float near_m = (float)PERF_LOD_NEAR_M;
  float mid_m = (float)PERF_LOD_MID_M;
  unsigned mid_stride = 2;
  unsigned far_tgt_stride = 3;
  unsigned far_idle_stride = 4;

  if (active >= 180) {
    near_m = 55.0f;
    mid_m = 115.0f;
    mid_stride = has_target ? 2u : 3u;
    far_tgt_stride = 5u;
    far_idle_stride = 6u;
  } else if (active >= 110) {
    near_m = 70.0f;
    mid_m = 140.0f;
    mid_stride = 2u;
    far_tgt_stride = 4u;
    far_idle_stride = 5u;
  }

  unsigned stride = 1;
  if (__atomic_load_n(&perf_anchor_valid, __ATOMIC_ACQUIRE)) {
    float dx = origin->x - perf_anchor_x;
    float dz = origin->z - perf_anchor_z;
    if (isfinite(dx) && isfinite(dz)) {
      float d2 = dx * dx + dz * dz;
      if (d2 <= near_m * near_m) return false;
      if (d2 <= mid_m * mid_m) stride = mid_stride;
      else stride = has_target ? far_tgt_stride : far_idle_stride;
    }
  } else if (active >= 160) {
    stride = 4;
  } else if (active >= 64) {
    stride = 2;
  }

  if (stride <= 1) return false;
  uint64_t tick = __atomic_load_n((const uint64_t *)(spot_mod + MOD_TICK), __ATOMIC_RELAXED);
  if (((tick + idx) % stride) == 0) return false;

  /* Preserve current target tracking across skipped scan ticks; native code
     immediately re-validates enemy soldier pointer and HP after MOD_SCAN. */
  if (has_target)
    __atomic_store_n((uint64_t *)(row + 0x50), tick, __ATOMIC_RELAXED);
  InterlockedIncrement(&perf_lod_scan_skips);
  return true;
}

static uint64_t perf_ray_key(const SpotVec *a, const SpotVec *b, Addr owner, Addr target) {
  int32_t ax = (int32_t)floorf(a->x * 0.6666667f);
  int32_t ay = (int32_t)floorf(a->y * 0.6666667f);
  int32_t az = (int32_t)floorf(a->z * 0.6666667f);
  int32_t bx = (int32_t)floorf(b->x * 0.6666667f);
  int32_t by = (int32_t)floorf(b->y * 0.6666667f);
  int32_t bz = (int32_t)floorf(b->z * 0.6666667f);
  uint64_t h = (owner ^ (target * UINT64_C(0x9e3779b97f4a7c15)));
  h ^= ((uint64_t)(uint32_t)ax << 32) ^ (uint32_t)az;
  h *= UINT64_C(0xbf58476d1ce4e5b9);
  h ^= ((uint64_t)(uint32_t)bx << 32) ^ (uint32_t)bz;
  h *= UINT64_C(0x94d049bb133111eb);
  h ^= ((uint64_t)(uint32_t)ay << 16) ^ (uint32_t)by;
  return h ^ (h >> 31);
}

static uint64_t perf_ray_ttl(void) {
  LONG active = __atomic_load_n(&perf_anchor_count, __ATOMIC_RELAXED);
  if (active >= 170) return 8;
  if (active >= 100) return 6;
  return PERF_RAY_TTL_TICKS;
}

static bool perf_ray_bypass(Addr owner, Addr target) {
  if (!perf_lod_enabled || !spot_mod) return true;
  Addr local = __atomic_load_n(&perf_anchor_local_body, __ATOMIC_RELAXED);
  return local && (owner == local || target == local);
}

static bool perf_ray_lookup(const SpotVec *a, const SpotVec *b, Addr owner, Addr target,
                            uint64_t *out_key, bool *out_clear) {
  if (perf_ray_bypass(owner, target) || !a || !b ||
      !isfinite(a->x) || !isfinite(a->y) || !isfinite(a->z) ||
      !isfinite(b->x) || !isfinite(b->y) || !isfinite(b->z))
    return false;
  uint64_t key = perf_ray_key(a, b, owner, target);
  *out_key = key;
  uint64_t tick = __atomic_load_n((const uint64_t *)(spot_mod + MOD_TICK), __ATOMIC_RELAXED);
  unsigned gen = __atomic_load_n((const unsigned *)(spot_mod + MOD_GENERATION), __ATOMIC_RELAXED);
  unsigned slot = (unsigned)(key & (PERF_RAY_SLOTS - 1));
  SRWLOCK *lock = perf_ray_locks + (slot & (PERF_RAY_STRIPES - 1));

  if (!TryAcquireSRWLockShared(lock)) return false;
  const PerfRayEntry *e = perf_ray_cache + slot;
  bool hit = e->key == key && e->generation == gen &&
             tick >= e->tick && (tick - e->tick) <= perf_ray_ttl();
  if (hit) *out_clear = e->clear != 0;
  ReleaseSRWLockShared(lock);

  if (hit) InterlockedIncrement(&perf_lod_ray_hits);
  else InterlockedIncrement(&perf_lod_ray_misses);
  return hit;
}

static void perf_ray_store(uint64_t key, bool clear) {
  if (!perf_lod_enabled || !spot_mod || !key) return;
  uint64_t tick = __atomic_load_n((const uint64_t *)(spot_mod + MOD_TICK), __ATOMIC_RELAXED);
  unsigned gen = __atomic_load_n((const unsigned *)(spot_mod + MOD_GENERATION), __ATOMIC_RELAXED);
  unsigned slot = (unsigned)(key & (PERF_RAY_SLOTS - 1));
  SRWLOCK *lock = perf_ray_locks + (slot & (PERF_RAY_STRIPES - 1));
  if (!TryAcquireSRWLockExclusive(lock)) return;
  perf_ray_cache[slot] = (PerfRayEntry){
    .key = key, .tick = tick, .generation = gen, .clear = clear ? 1 : 0
  };
  ReleaseSRWLockExclusive(lock);
}

static void perf_lod_drain(LONG *skips, LONG *ray_hits, LONG *ray_misses) {
  *skips = InterlockedExchange(&perf_lod_scan_skips, 0);
  *ray_hits = InterlockedExchange(&perf_lod_ray_hits, 0);
  *ray_misses = InterlockedExchange(&perf_lod_ray_misses, 0);
}
