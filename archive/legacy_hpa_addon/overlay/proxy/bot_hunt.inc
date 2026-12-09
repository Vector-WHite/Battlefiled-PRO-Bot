/* Infantry A* path-start controller (0xe6c96 -> 0x110e0):
   1. Active enemy-bot hunting: redirect toward nearby on-foot enemy bots (5-35 m, Pro 5-50 m)
      with 8 s hunt window + 6 s objective cooldown.
   2. Pro Bot "deep flank" (weak-side enemy rear infiltration): reads live enemy distribution,
      picks the less-defended flank, routes to 80%-105% depth with 38-58 m lateral offset,
      then cuts into the objective from behind.
   3. Regular Bot random multi-lane routing (35% left / 30% center / 35% right) per life/sector
      so bots stop marching single-file down the same corridor, plus +-5 m objective scatter.
   4. Automatic fallback: if any flank/hunt/scatter point is unreachable (native 0x110e0 returns 0),
      retries half-offset and finally falls back to the stock objective coordinate. */

enum {
  HUNT_SLOTS = 256,
  HUNT_DURATION_MS = 8000,
  HUNT_COOLDOWN_MS = 6000,
  FLANK_TIMEOUT_MS = 14000,
  PRO_FLANK_TIMEOUT_MS = 18000
};

typedef int (*NativePathStart)(Addr, Addr, float, float, float, float, float, float);

typedef struct {
  Addr world, target_body;
  ULONGLONG start_ms, cooldown_until_ms;
  unsigned flank_life, flank_sector;
  SpotVec flank_goal, flank_wp;
  ULONGLONG flank_until_ms;
  bool flank_active, flank_done;
} BotHuntState;

static BotHuntState bot_hunt_state[HUNT_SLOTS];
static volatile LONG bot_hunt_redirects, bot_flank_routes, pro_deep_flank_routes;

static uint32_t bot_route_hash(unsigned bot, unsigned life, unsigned sector, unsigned generation) {
  uint32_t x = bot ^ (life * 0x9e3779b1u) ^ (sector * 0x85ebca6bu) ^ (generation * 0xc2b2ae35u);
  x = (x ^ (x >> 16)) * 0x45d9f3bu;
  x = (x ^ (x >> 16)) * 0x45d9f3bu;
  return x ^ (x >> 16);
}

static bool bot_hunt_valid_enemy(Addr enemy_player, Addr enemy_body, unsigned enemy_team,
                                 unsigned self_team, const float *start_pos, float max_dist,
                                 const SpotVec *ep_pos, float *out_dist2) {
  if (!enemy_player || !enemy_body || enemy_team == self_team || (enemy_team != 1 && enemy_team != 2))
    return false;
  if (!loadout_person_bot(enemy_player)) return false;
  if (spot_ptr(enemy_player + 0x1d18) != enemy_body || spot_ptr(enemy_player + 0x1d58) != enemy_body)
    return false;
  float dx = ep_pos->x - start_pos[0];
  float dy = ep_pos->y - start_pos[1];
  float dz = ep_pos->z - start_pos[2];
  if (!isfinite(dx) || !isfinite(dy) || !isfinite(dz) || fabsf(dy) > 7.0f) return false;
  float d2 = dx * dx + dz * dz;
  if (d2 < 5.0f * 5.0f || d2 > max_dist * max_dist) return false;
  *out_dist2 = d2;
  return true;
}

/* Choose the side (+1 right, -1 left of start->goal) with fewer enemies for Pro Bot deep flank. */
static int bot_weak_flank_side(unsigned self_team, SpotVec start, float ux, float uz,
                               float total_dist, uint32_t h, ULONGLONG now) {
  Addr mod = repair_mod;
  const PerfSoldierSnap *snap = perf_snap_acquire(mod, now);
  if (!snap->count) {
    perf_snap_release();
    return (h & 1u) ? 1 : -1;
  }
  /* Right normal of (ux, uz) is (uz, -ux). */
  float rx = uz, rz = -ux;
  int right_enemies = 0, left_enemies = 0;
  for (unsigned i = 0; i < snap->count; ++i) {
    const PerfSoldierRow *r = snap->rows + i;
    if (!r->alive) continue;
    unsigned team = r->team;
    if (team == self_team || (team != 1 && team != 2)) continue;
    if (!isfinite(r->pos.x) || !isfinite(r->pos.z)) continue;
    float dx = r->pos.x - start.x, dz = r->pos.z - start.z;
    float fwd = dx * ux + dz * uz;
    if (fwd < -10.0f || fwd > total_dist + 40.0f) continue;
    float lat = dx * rx + dz * rz;
    if (fabsf(lat) > 90.0f) continue;
    if (lat >= 0.0f) ++right_enemies;
    else ++left_enemies;
  }
  perf_snap_release();
  if (right_enemies < left_enemies) return 1;
  if (left_enemies < right_enemies) return -1;
  return (h & 1u) ? 1 : -1;
}

static bool bot_try_hunt(unsigned self_team, const float *start_pos,
                         BotHuntState *s, ULONGLONG now, bool pro, SpotVec *out_target) {
  if (now < s->cooldown_until_ms) return false;
  if (s->target_body && now >= s->start_ms + HUNT_DURATION_MS) {
    s->target_body = 0;
    s->cooldown_until_ms = now + HUNT_COOLDOWN_MS;
    return false;
  }
  Addr mod = repair_mod;
  const PerfSoldierSnap *snap = perf_snap_acquire(mod, now);
  if (!snap->count) {
    perf_snap_release();
    return false;
  }
  float max_dist = pro ? 50.0f : 35.0f;
  float sticky_dist = pro ? 60.0f : 45.0f;
  Addr best_body = 0;
  SpotVec best_pos = {0};
  float best_score = 1e30f;

  for (unsigned i = 0; i < snap->count; ++i) {
    const PerfSoldierRow *r = snap->rows + i;
    if (!r->alive) continue;
    unsigned team = r->team;
    if (team == self_team || (team != 1 && team != 2)) continue;
    Addr ep = r->player;
    Addr eb = r->body;
    if (!ep || !eb) continue;
    bool is_sticky = (s->target_body && eb == s->target_body);
    float d2 = 0;
    if (!bot_hunt_valid_enemy(ep, eb, team, self_team, start_pos,
                              is_sticky ? sticky_dist : max_dist, &r->pos, &d2))
      continue;
    float score = is_sticky ? d2 * 0.5f : d2;
    if (score < best_score) {
      best_score = score;
      best_body = eb;
      best_pos = r->pos;
    }
  }
  perf_snap_release();
  if (!best_body) {
    s->target_body = 0;
    return false;
  }
  if (s->target_body != best_body) {
    s->target_body = best_body;
    if (!s->start_ms || now >= s->start_ms + HUNT_DURATION_MS) s->start_ms = now;
  }
  *out_target = best_pos;
  return true;
}

static int bot_path_start(Addr query, Addr filter, float sx, float sy, float sz,
                          float gx, float gy, float gz, unsigned bot) {
  NativePathStart native_start = (NativePathStart)(repair_mod + 0x110e0);
  if (bot >= HUNT_SLOTS || !isfinite(sx) || !isfinite(sz) || !isfinite(gx) || !isfinite(gz))
    return native_start(query, filter, sx, sy, sz, gx, gy, gz);

  Addr mod = repair_mod;
  nav_dump_maybe_capture(query, mod);
  Addr world = spot_ptr(mod + 0xbadbe8);
  Addr self_player = spot_ptr(mod + 0xbb1c00 + 8 * bot);
  if (!world || !self_player) return native_start(query, filter, sx, sy, sz, gx, gy, gz);
  Addr self_body = spot_ptr(self_player + 0x1d18);
  if (!self_body || spot_ptr(self_player + 0x1d58) != self_body)
    return native_start(query, filter, sx, sy, sz, gx, gy, gz);
  unsigned self_team = spot_int(self_player + 0x1c34);
  if (self_team != 1 && self_team != 2)
    return native_start(query, filter, sx, sy, sz, gx, gy, gz);

  ULONGLONG now = GetTickCount64();
  BotHuntState *s = bot_hunt_state + bot;
  if (s->world != world) *s = (BotHuntState){.world = world};
  bool pro = pro_bot_current((int)bot);
  float start_pos[3] = {sx, sy, sz};

  /* 1. Highest priority: actively hunt nearby on-foot enemy bots (regular 5-35 m, Pro 5-50 m). */
  SpotVec hunt_pos;
  if (bot_try_hunt(self_team, start_pos, s, now, pro, &hunt_pos)) {
    int ok = native_start(query, filter, sx, sy, sz, hunt_pos.x, hunt_pos.y, hunt_pos.z);
    if (ok) {
      InterlockedIncrement(&bot_hunt_redirects);
      return ok;
    }
  }

  /* 2. Multi-lane random routing (regular bots) & weak-side deep flank (Pro Bots). */
  unsigned life = __atomic_load_n((const unsigned *)(mod + 0xebf410 + 4 * bot), __ATOMIC_RELAXED);
  unsigned sector = spot_int(world + 0x70);
  unsigned generation = __atomic_load_n((const unsigned *)(mod + MOD_GENERATION), __ATOMIC_RELAXED);
  SpotVec start = {sx, sy, sz}, goal = {gx, gy, gz};
  float dx = gx - sx, dz = gz - sz;
  float dist = hypotf(dx, dz);

  if (s->flank_life != life || s->flank_sector != sector ||
      distance_xz2(s->flank_goal, goal) > 25.0f * 25.0f) {
    s->flank_life = life;
    s->flank_sector = sector;
    s->flank_goal = goal;
    s->flank_active = false;
    s->flank_done = false;
  }

  if (s->flank_active) {
    float arrive_r = pro ? 16.0f : 14.0f;
    if (distance_xz2(start, s->flank_wp) <= arrive_r * arrive_r || now >= s->flank_until_ms) {
      s->flank_active = false;
      s->flank_done = true;
    } else {
      int ok = native_start(query, filter, sx, sy, sz, s->flank_wp.x, s->flank_wp.y, s->flank_wp.z);
      if (ok) return ok;
      s->flank_active = false;
      s->flank_done = true;
    }
  }

  float min_flank_dist = pro ? 25.0f : 30.0f;
  uint32_t h = bot_route_hash(bot, life, sector, generation);
  if (!s->flank_done && dist >= min_flank_dist) {
    int side = 0;
    float depth_t = 0.5f, lateral = 0.0f;
    if (pro) {
      /* Pro Bot: always deep-flank around the enemy's weaker side (80%-105% depth, 38-58 m wide). */
      side = bot_weak_flank_side(self_team, start, dx / dist, dz / dist, dist, h, now);
      depth_t = 0.80f + (float)((h >> 8) % 26u) * 0.01f; /* 0.80 .. 1.05 */
      lateral = 38.0f + (float)((h >> 16) % 21u);        /* 38 .. 58 m */
    } else {
      /* Regular Bot: 35% left, 30% center, 35% right. */
      unsigned lane = h % 100u;
      if (lane < 35u) side = -1;
      else if (lane >= 65u) side = 1;
      depth_t = 0.45f + (float)((h >> 8) % 11u) * 0.01f; /* 0.45 .. 0.55 */
      lateral = 18.0f + (float)((h >> 16) % 17u);        /* 18 .. 34 m */
    }
    if (side != 0) {
      float ux = dx / dist, uz = dz / dist;
      float rx = uz * (float)side, rz = -ux * (float)side;
      float wy = sy + (gy - sy) * fminf(depth_t, 1.0f);
      /* Try full offset first, then half offset if blocked/out-of-bounds. */
      for (int pass = 0; pass < 2; ++pass) {
        float lat = pass == 0 ? lateral : lateral * 0.5f;
        SpotVec wp = {sx + dx * depth_t + rx * lat, wy, sz + dz * depth_t + rz * lat};
        int ok = native_start(query, filter, sx, sy, sz, wp.x, wp.y, wp.z);
        if (ok) {
          s->flank_wp = wp;
          s->flank_active = true;
          s->flank_until_ms = now + (pro ? PRO_FLANK_TIMEOUT_MS : FLANK_TIMEOUT_MS);
          InterlockedIncrement(pro ? &pro_deep_flank_routes : &bot_flank_routes);
          return ok;
        }
      }
      s->flank_done = true;
    }
  }

  /* 3. Small +-5 m random scatter near objective so bots spread around cover instead of stacking. */
  if (dist > 10.0f) {
    float ang = (float)(h & 255u) * (6.2831853f / 256.0f);
    float rad = 2.0f + (float)((h >> 8) % 4u); /* 2 .. 5 m */
    int ok = native_start(query, filter, sx, sy, sz, gx + cosf(ang) * rad, gy, gz + sinf(ang) * rad);
    if (ok) return ok;
  }
  return native_start(query, filter, sx, sy, sz, gx, gy, gz);
}
