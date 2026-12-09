/* Smart infantry local avoidance:
   1. Faster stall trigger (0.45s sample / 1.0s stall) + 3-tier progressive step radius (1.8 / 3.0 / 4.2 m).
   2. Multi-angle priority selection with same-side wall-hugging memory (eliminates left/right oscillation).
   3. Anti-retrap corridor unbind flag when repeatedly blocked within 4 m.
   4. Friendly crowd yield: short right-hand sidestep when an ally blocks within 1.5 m ahead.
   5. Safe stuck-redeploy failsafe (4 gates: non-paused match, infantry AI only, >=28 s within 1.5 m, >=6 avoidance attempts). */

enum {
  FOOT_AVOID_SLOTS = 256,
  FOOT_REDEPLOY_STUCK_MS = 28000,
  FOOT_REDEPLOY_MIN_ATTEMPTS = 6,
  FOOT_REDEPLOY_COOLDOWN_MS = 30000,
  FOOT_GLOBAL_SAMPLE_MS = 2000,
  FOOT_GLOBAL_MIN_MOVING_PCT = 15,
  FOOT_REDEPLOY_GAME_RVA = 0x13b5c10
};

typedef struct {
  Addr world, soldier;
  SpotVec anchor;
  ULONGLONG anchor_ms, last_hit_ms, last_accept_ms, last_redeploy_ms;
  unsigned consecutive_hits;
  int preferred_side; /* +1 right, -1 left, 0 unset */
  int pending_side;
  float step_time_s;
  bool force_repush;
} FootAvoidState;

static FootAvoidState foot_avoid[FOOT_AVOID_SLOTS];
static bool foot_redeploy_ready;
static SRWLOCK foot_global_lock = SRWLOCK_INIT;
static struct {
  Addr world;
  unsigned generation, count, moving_pct;
  ULONGLONG next_sample_ms;
  Addr bodies[255];
  SpotVec pos[255];
} foot_global;

static bool foot_avoid_is_ally_ahead(unsigned bot, Addr self_body, unsigned self_team,
                                     const float *pos, float heading) {
  Addr mod = repair_mod;
  const PerfSoldierSnap *snap = perf_snap_acquire(mod, GetTickCount64());
  if (!snap->count) {
    perf_snap_release();
    return false;
  }
  float fx = -sinf(heading), fz = cosf(heading);
  bool found = false;
  for (unsigned i = 0; i < snap->count; ++i) {
    const PerfSoldierRow *r = snap->rows + i;
    if (!r->alive || r->team != self_team) continue;
    if (!r->body || r->body == self_body) continue;
    float dx = r->pos.x - pos[0], dy = r->pos.y - pos[1], dz = r->pos.z - pos[2];
    if (fabsf(dy) > 1.8f) continue;
    float d2 = dx * dx + dz * dz;
    if (d2 < 0.01f || d2 > 1.5f * 1.5f) continue;
    float inv_d = 1.0f / sqrtf(d2);
    if ((dx * fx + dz * fz) * inv_d > 0.35f) {
      (void)bot;
      found = true;
      break;
    }
  }
  perf_snap_release();
  return found;
}

static unsigned foot_global_moving_pct(Addr world, unsigned generation, ULONGLONG now) {
  AcquireSRWLockShared(&foot_global_lock);
  if (foot_global.world == world && foot_global.generation == generation && now < foot_global.next_sample_ms) {
    unsigned pct = foot_global.moving_pct;
    ReleaseSRWLockShared(&foot_global_lock);
    return pct;
  }
  ReleaseSRWLockShared(&foot_global_lock);

  AcquireSRWLockExclusive(&foot_global_lock);
  if (foot_global.world == world && foot_global.generation == generation && now < foot_global.next_sample_ms) {
    unsigned pct = foot_global.moving_pct;
    ReleaseSRWLockExclusive(&foot_global_lock);
    return pct;
  }
  if (foot_global.world != world || foot_global.generation != generation) {
    memset(&foot_global, 0, sizeof foot_global);
    foot_global.world = world;
    foot_global.generation = generation;
    foot_global.moving_pct = 100;
  }
  foot_global.next_sample_ms = now + FOOT_GLOBAL_SAMPLE_MS;
  Addr mod = repair_mod;
  unsigned count = spot_int(mod + MOD_SOLDIER_COUNT);
  if (!count || count > 255) {
    foot_global.moving_pct = 0;
    ReleaseSRWLockExclusive(&foot_global_lock);
    return 0;
  }
  unsigned matched = 0, moved = 0, next_n = 0;
  Addr next_bodies[255];
  SpotVec next_pos[255];
  for (unsigned i = 0; i < count; ++i) {
    Addr row = mod + MOD_SOLDIER_ROWS + 64 * i;
    BYTE alive = 0;
    if (!spot_read(row + 0x20, &alive, 1) || !alive) continue;
    Addr body = spot_ptr(row + 8);
    SpotVec p;
    if (!body || !spot_read(row + 0x10, &p, sizeof p) || !isfinite(p.x) || !isfinite(p.z)) continue;
    for (unsigned j = 0; j < foot_global.count; ++j) {
      if (foot_global.bodies[j] == body) {
        ++matched;
        if (distance_xz2(foot_global.pos[j], p) >= 0.5f * 0.5f) ++moved;
        break;
      }
    }
    next_bodies[next_n] = body;
    next_pos[next_n] = p;
    ++next_n;
  }
  foot_global.count = next_n;
  memcpy(foot_global.bodies, next_bodies, next_n * sizeof next_bodies[0]);
  memcpy(foot_global.pos, next_pos, next_n * sizeof next_pos[0]);
  foot_global.moving_pct = matched >= 4 ? (moved * 100u) / matched : 100u;
  unsigned pct = foot_global.moving_pct;
  ReleaseSRWLockExclusive(&foot_global_lock);
  return pct;
}

static bool foot_try_safe_redeploy(unsigned bot, Addr player, Addr soldier,
                                   FootAvoidState *s, ULONGLONG now) {
  if (!foot_redeploy_ready || !spot_game || !player || !soldier) return false;
  if (spot_ptr(player + 0x1d18) != soldier || spot_ptr(player + 0x1d58) != soldier) return false;
  if (now < s->last_redeploy_ms + FOOT_REDEPLOY_COOLDOWN_MS) return false;
  if (s->consecutive_hits < FOOT_REDEPLOY_MIN_ATTEMPTS || now < s->anchor_ms + FOOT_REDEPLOY_STUCK_MS)
    return false;
  unsigned generation = __atomic_load_n((const unsigned *)(repair_mod + MOD_GENERATION), __ATOMIC_RELAXED);
  unsigned moving_pct = foot_global_moving_pct(s->world, generation, now);
  if (moving_pct < FOOT_GLOBAL_MIN_MOVING_PCT) {
    /* Global pause (round start / sector transition): reset stuck timer to avoid false positives. */
    s->anchor_ms = now;
    s->consecutive_hits = 0;
    return false;
  }
  s->last_redeploy_ms = now;
  s->anchor_ms = now;
  s->consecutive_hits = 0;
  s->force_repush = false;
  unsigned stuck_s = (unsigned)((now - s->anchor_ms) / 1000u);
  (void)stuck_s;
  plog("foot_stuck_redeploy bot=%u moving_pct=%u pos=(%.1f,%.1f,%.1f)",
       bot, moving_pct, s->anchor.x, s->anchor.y, s->anchor.z);
  ((void (*)(Addr, uint64_t))(spot_game + FOOT_REDEPLOY_GAME_RVA))(soldier, 0);
  return true;
}

/* Called at 0x13ddc6 inside native foot-recovery loop.
   Returns signed angle offset (rad) for XMM7 and writes step distance (m) to *out_step_m. */
static float foot_avoid_select(unsigned bot, const float *pos, float base_heading,
                               unsigned attempt, BYTE obstructed, float *out_step_m) {
  static const float base_angles[8] = {
    1.5707963f, -1.5707963f, 2.3561945f, -2.3561945f,
    0.7853982f, -0.7853982f, 3.1415927f, 0.0f
  };
  float step_m = 1.8f;
  float time_s = 1.2f;
  int default_side = (bot & 1u) ? 1 : -1;
  float angle = base_angles[attempt & 7u] * (float)default_side;
  if (bot >= FOOT_AVOID_SLOTS || !pos || !isfinite(pos[0]) || !isfinite(pos[2])) {
    *out_step_m = step_m;
    return angle;
  }

  FootAvoidState *s = foot_avoid + bot;
  Addr world = spot_ptr(repair_mod + 0xbadbe8);
  Addr player = spot_ptr(repair_mod + 0xbb1c00 + 8 * bot);
  Addr soldier = player ? spot_ptr(player + 0x1d18) : 0;
  ULONGLONG now = GetTickCount64();
  SpotVec cur = {pos[0], pos[1], pos[2]};

  /* Update per-bot stuck anchor only once per distinct recovery call (not 3x per inner loop). */
  if (s->world != world || s->soldier != soldier || !soldier) {
    *s = (FootAvoidState){
      .world = world, .soldier = soldier, .anchor = cur,
      .anchor_ms = now, .last_hit_ms = now, .consecutive_hits = 1,
      .step_time_s = 1.2f
    };
  } else if (now >= s->last_hit_ms + 200u) {
    s->last_hit_ms = now;
    float d2 = distance_xz2(s->anchor, cur);
    if (d2 > 1.5f * 1.5f) {
      /* Bot made real progress; reset dead-stuck anchor. */
      s->anchor = cur;
      s->anchor_ms = now;
      s->consecutive_hits = 1;
      if (d2 > 4.0f * 4.0f) s->force_repush = false;
    } else {
      ++s->consecutive_hits;
      /* Idea 3: repeated stalls within 4 m trigger early corridor unbind to prevent re-trapping. */
      if (s->consecutive_hits >= 2) s->force_repush = true;
    }
    /* Idea 5: ultimate failsafe redeploy for truly trapped infantry AI. */
    if (foot_try_safe_redeploy(bot, player, soldier, s, now)) {
      *out_step_m = 1.8f;
      s->step_time_s = 1.2f;
      return angle;
    }
  }

  /* Idea 4: friendly crowd yield (short right-hand / parity sidestep when an ally blocks ahead). */
  unsigned team = player ? spot_int(player + 0x1c34) : 0;
  if (soldier && (team == 1 || team == 2) &&
      foot_avoid_is_ally_ahead(bot, soldier, team, pos, base_heading)) {
    int yield_side = (attempt & 1u) ? -default_side : default_side;
    s->pending_side = yield_side;
    s->step_time_s = 1.0f;
    *out_step_m = 1.4f;
    return 1.3089969f * (float)yield_side; /* +-75 deg short yield */
  }

  /* Idea 1: 3-tier progressive step radius (1.8 m -> 3.0 m -> 4.2 m). */
  unsigned tier = attempt + (obstructed ? 1u : 0u);
  if (tier >= 5u || s->consecutive_hits >= 4u) {
    step_m = 4.2f;
    time_s = 2.7f;
  } else if (tier >= 3u || s->consecutive_hits >= 2u) {
    step_m = 3.0f;
    time_s = 2.0f;
  } else {
    step_m = 1.8f;
    time_s = 1.2f;
  }

  /* Idea 2: same-side wall-hugging memory + forward-biased angle priority. */
  int side = (s->preferred_side && now < s->last_accept_ms + 8000u) ? s->preferred_side : default_side;
  static const float ordered_mag[8] = {
    1.5707963f, 0.7853982f, 2.3561945f,
    -1.5707963f, -2.3561945f, -0.7853982f,
    3.1415927f, 0.0f
  };
  float chosen = ordered_mag[attempt & 7u] * (float)side;
  s->pending_side = chosen > 0.05f ? 1 : chosen < -0.05f ? -1 : side;
  s->step_time_s = time_s;
  *out_step_m = step_m;
  return chosen;
}

static float foot_avoid_commit(unsigned bot) {
  if (bot >= FOOT_AVOID_SLOTS) return 1.2f;
  FootAvoidState *s = foot_avoid + bot;
  s->preferred_side = s->pending_side;
  s->last_accept_ms = GetTickCount64();
  return s->step_time_s > 0.5f ? s->step_time_s : 1.2f;
}

static bool foot_avoid_consume_repush(unsigned bot) {
  if (bot >= FOOT_AVOID_SLOTS || !foot_avoid[bot].force_repush) return false;
  foot_avoid[bot].force_repush = false;
  return true;
}
