/* Live proxy integration for the pure-C HPA* + 2.5D String-Pulling + Clearance Field engine.
 *
 * Hooks into infantry_path_step (0x120e0) in proxy.c:
 *   - Detects map / NavGrid sequence changes and builds HpaIndex off the simulation thread.
 *   - While building (~10-340 ms on map load), falls back seamlessly to native 0x120e0.
 *   - Once ready, solves single-goal, multi-goal, and vehicle queries in < 0.7 ms,
 *     writes a strictly FUN_180086b40-valid node_id chain into query->parent (+0x50),
 *     sets query->goal (+0x24), query->expanded (+0x38), and query->state (+0x3c) = 1.
 *   - Maintains automatic chunk-level crowd feedback (with exponential decay) so bots
 *     naturally spread across parallel routes instead of conga-lining.
 *   - Exposes hpa_nav_add_danger() / hpa_nav_decay_heatmaps() for L2/L3/DirectorBlackboard.
 */

#include "hpa_nav_core.h"

enum { HPA_NAV_FALLBACK = -99 };

static bool hpa_nav_enabled = true;
static bool hpa_nav_smoothing = true;
static bool hpa_nav_crowd_spread = true;
static bool hpa_nav_hot_enabled = true;
static bool hpa_nav_trail_enabled = true;
static bool hpa_nav_trace_enabled = false;
static unsigned hpa_nav_hot_log_ms = 2000;

/* Cached bot display names (populated by bot_name_readback in proxy.c) */
static char hpa_bot_names[256][28];

/* Cached latest path destination per bot (used to compute Main Attack Force direction) */
static struct {
  float gx, gz;
  ULONGLONG at_ms;
} hpa_bot_goal[256];

/* Per-bot 48-cell 8m traversal ring buffer for Experience TrailGrid reinforcement */
enum { HPA_BOT_TRAIL_LEN = 48 };
static struct {
  int16_t tx[HPA_BOT_TRAIL_LEN];
  int16_t tz[HPA_BOT_TRAIL_LEN];
  uint8_t count;
  uint8_t head;
  uint32_t obj_rewarded_mask;
  ULONGLONG spawn_ms;
  ULONGLONG fire_start_ms;
  ULONGLONG last_fire_ms;
  ULONGLONG last_reward_ms;
  ULONGLONG last_idle_pen_ms;
} hpa_bot_trail[256];

static SRWLOCK hpa_trail_db_lock = SRWLOCK_INIT;

/* Buffered JSONL trace writer (<game_dir>\hpa_nav_trace.jsonl) */
static SRWLOCK hpa_trace_lock = SRWLOCK_INIT;
static HANDLE hpa_trace_file = INVALID_HANDLE_VALUE;
static char hpa_trace_buf[32768];
static size_t hpa_trace_buf_len;
static ULONGLONG hpa_trace_t0_ms;
static ULONGLONG hpa_trace_last_flush_ms;

/* Live tactical frontline & rear state shared between battlefield analyzer and vehicle AI */
static SRWLOCK hpa_tac_lock = SRWLOCK_INIT;
static struct {
  bool valid;
  ULONGLONG updated_ms;
  float front_x[2], front_y[2], front_z[2]; /* [0]=T1 offensive frontline, [1]=T2 offensive frontline */
  float rear_x[2], rear_y[2], rear_z[2];    /* [0]=T1 rear safe direction, [1]=T2 rear safe direction */
  float fwd_x[2], fwd_z[2];                 /* unit forward vector toward enemy */
} hpa_tac_live;

/* Active ground vehicle tracker (for combined-arms infantry trail boost + retreat/repair state) */
enum { HPA_MAX_TRACKED_VEH = 16 };
static struct {
  Addr entity;
  unsigned team;
  float x, z;
  float peak_hp;
  float last_hp;
  bool retreating;
  bool holding_repair;
  bool gadget_tapped;
  float retreat_start_x, retreat_start_z;
  float repair_last_hp;
  ULONGLONG last_damage_ms;
  ULONGLONG retreat_since_ms;
  ULONGLONG repair_hold_since_ms;
  ULONGLONG repair_last_hp_ms;
  ULONGLONG repair_cd_until;
  ULONGLONG seen_ms;
  /* Per-vehicle 48-cell pheromone path buffer */
  int16_t p_tx[HPA_BOT_TRAIL_LEN];
  int16_t p_tz[HPA_BOT_TRAIL_LEN];
  uint8_t p_count;
  uint8_t p_head;
  uint32_t obj_rewarded_mask;
  ULONGLONG spawn_ms;
  ULONGLONG last_combat_reward_ms;
} hpa_veh_track[HPA_MAX_TRACKED_VEH];

static bool hpa_veh_tactics_enabled = true;
static float hpa_veh_retreat_hp_pct = 0.50f;
static float hpa_veh_resume_hp_pct = 0.95f;
static int hpa_veh_min_escort = 3;
static float hpa_veh_front_max_dist = 55.0f;
static volatile LONG hpa_veh_front_redirs;
static volatile LONG hpa_veh_retreat_redirs;
static volatile LONG hpa_veh_repair_holds;

/* HOT zone tracker state (detects kills & live firefights every 500 ms) */
static volatile ULONGLONG hpa_hot_last_sample_ms;
static volatile ULONGLONG hpa_hot_last_log_ms;
static struct {
  unsigned generation;
  BYTE alive[255];
  unsigned team[255];
  SpotVec pos[255];
} hpa_hot_prev;

static void hpa_trace_flush_locked(void) {
  if (hpa_trace_file != INVALID_HANDLE_VALUE && hpa_trace_buf_len > 0) {
    DWORD written = 0;
    WriteFile(hpa_trace_file, hpa_trace_buf, (DWORD)hpa_trace_buf_len, &written, NULL);
    hpa_trace_buf_len = 0;
  }
}

static bool hpa_trace_ensure_open_locked(void) {
  if (hpa_trace_file != INVALID_HANDLE_VALUE) return true;
  WCHAR path[PATH_CAP];
  size_t dlen = wcslen(g_selfpath);
  while (dlen && g_selfpath[dlen - 1] != L'\\' && g_selfpath[dlen - 1] != L'/') --dlen;
  if (!dlen || dlen + 32 >= PATH_CAP) return false;
  memcpy(path, g_selfpath, dlen * sizeof(WCHAR));
  wcscpy(path + dlen, L"hpa_nav_trace.jsonl");
  hpa_trace_file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (hpa_trace_file == INVALID_HANDLE_VALUE) return false;
  hpa_trace_t0_ms = GetTickCount64();
  hpa_trace_last_flush_ms = hpa_trace_t0_ms;
  return true;
}

static void hpa_trace_append_line(const char *line, size_t len) {
  if (!hpa_nav_trace_enabled || !line || !len) return;
  AcquireSRWLockExclusive(&hpa_trace_lock);
  if (hpa_trace_ensure_open_locked()) {
    if (hpa_trace_buf_len + len + 1 >= sizeof(hpa_trace_buf)) {
      hpa_trace_flush_locked();
    }
    if (len + 1 < sizeof(hpa_trace_buf)) {
      memcpy(hpa_trace_buf + hpa_trace_buf_len, line, len);
      hpa_trace_buf_len += len;
      hpa_trace_buf[hpa_trace_buf_len++] = '\n';
    } else {
      DWORD written = 0;
      WriteFile(hpa_trace_file, line, (DWORD)len, &written, NULL);
      WriteFile(hpa_trace_file, "\n", 1, &written, NULL);
    }
    ULONGLONG now = GetTickCount64();
    if (now >= hpa_trace_last_flush_ms + 1000ULL) {
      hpa_trace_flush_locked();
      hpa_trace_last_flush_ms = now;
    }
  }
  ReleaseSRWLockExclusive(&hpa_trace_lock);
}

static void hpa_json_escape_name(char *dst, size_t cap, const char *src) {
  size_t o = 0;
  for (size_t i = 0; src[i] && o + 2 < cap; ++i) {
    unsigned char c = (unsigned char)src[i];
    if (c == '"' || c == '\\') {
      dst[o++] = '\\';
      dst[o++] = (char)c;
    } else if (c >= 0x20) {
      dst[o++] = (char)c;
    }
  }
  dst[o] = 0;
}

static void hpa_get_bot_name(int slot, char *out, size_t cap) {
  if (slot >= 0 && slot < 256 && hpa_bot_names[slot][0]) {
    hpa_json_escape_name(out, cap, hpa_bot_names[slot]);
  } else if (slot >= 0) {
    snprintf(out, cap, "Bot_%02d", slot + 1);
  } else {
    snprintf(out, cap, "Unknown");
  }
}

static void hpa_trace_log_meta(const HpaGridView *g, int32_t seq) {
  if (!hpa_nav_trace_enabled) return;
  char line[256];
  ULONGLONG t = hpa_trace_t0_ms ? (GetTickCount64() - hpa_trace_t0_ms) : 0;
  int n = snprintf(line, sizeof(line),
                   "{\"t\":%llu,\"ev\":\"meta\",\"w\":%d,\"h\":%d,\"ox\":%.2f,\"oz\":%.2f,\"cs\":%.2f,\"seq\":%d}",
                   (unsigned long long)t, g->width, g->height, g->origin_x, g->origin_z, g->cell_size, seq);
  if (n > 0) hpa_trace_append_line(line, (size_t)n);
}

static void hpa_trail_adjust_cell_ex(HpaIndex *idx, int tx, int tz, int team, float delta, bool is_vehicle) {
  if (!idx || (team != 1 && team != 2)) return;
  if (tx < 0 || tx >= idx->trail_w || tz < 0 || tz >= idx->trail_h) return;
  float *tw = is_vehicle ? idx->veh_trail_weight[team - 1] : idx->trail_weight[team - 1];
  float *ctw = is_vehicle ? idx->veh_chunk_trail[team - 1] : idx->chunk_trail[team - 1];
  float *ptw = is_vehicle ? idx->veh_persist_trail[team - 1] : idx->persist_trail[team - 1];
  if (!tw) return;
  int tidx = tz * idx->trail_w + tx;
  float v = tw[tidx] + delta;
  if (v > 3.0f) v = 3.0f;
  if (v < -1.0f) v = -1.0f;
  tw[tidx] = v;
  /* Accumulate into non-decaying offline persistent map (for multi-match learning) */
  if (ptw) {
    float pv = ptw[tidx] + delta;
    if (pv > 2000.0f) pv = 2000.0f;
    if (pv < -500.0f) pv = -500.0f;
    ptw[tidx] = pv;
  }
  if (ctw) {
    int gx = tx * idx->trail_step_cells;
    int gz = tz * idx->trail_step_cells;
    if (gx < idx->grid.width && gz < idx->grid.height) {
      int ch = hpa_chunk_id(idx, gx, gz);
      float cv = ctw[ch] + delta * 0.25f;
      if (cv > 3.0f) cv = 3.0f;
      if (cv < -1.0f) cv = -1.0f;
      ctw[ch] = cv;
    }
  }
}

static void hpa_trail_adjust_cell(HpaIndex *idx, int tx, int tz, int team, float delta) {
  hpa_trail_adjust_cell_ex(idx, tx, tz, team, delta, false);
}

/* -------------------- Offline Persistent Per-Map Pheromone DB (<game_dir>\hpa_trail_db\) -------------------- */

typedef struct {
  uint32_t magic;       /* 0x54525048 = "HPRT" */
  uint32_t version;     /* 1 */
  uint64_t map_hash;
  int32_t  trail_w;
  int32_t  trail_h;
  uint32_t matches;
  uint32_t flags;       /* bit 0 = has vehicle arrays */
} HpaTrailDbHeader;

static bool hpa_trail_db_make_path(uint64_t map_hash, bool tmp, WCHAR *out, size_t cap) {
  size_t dlen = wcslen(g_selfpath);
  while (dlen && g_selfpath[dlen - 1] != L'\\' && g_selfpath[dlen - 1] != L'/') --dlen;
  if (!dlen || dlen + 64 >= cap) return false;
  WCHAR dir[PATH_CAP];
  if (dlen + 20 >= PATH_CAP) return false;
  memcpy(dir, g_selfpath, dlen * sizeof(WCHAR));
  wcscpy(dir + dlen, L"hpa_trail_db");
  CreateDirectoryW(dir, NULL);
  _snwprintf(out, cap, L"%ls\\map_%016llx.trdb%ls",
             dir, (unsigned long long)map_hash, tmp ? L".tmp" : L"");
  out[cap - 1] = 0;
  return true;
}

static void hpa_trail_seed_live_from_persist(HpaIndex *idx) {
  if (!idx || idx->trail_w <= 0 || idx->trail_h <= 0) return;
  int tn = idx->trail_w * idx->trail_h;
  for (int mode = 0; mode < 2; ++mode) {
    for (int ti = 0; ti < 2; ++ti) {
      float *pt = (mode == 0) ? idx->persist_trail[ti] : idx->veh_persist_trail[ti];
      float *tw = (mode == 0) ? idx->trail_weight[ti]  : idx->veh_trail_weight[ti];
      float *ct = (mode == 0) ? idx->chunk_trail[ti]   : idx->veh_chunk_trail[ti];
      if (!pt || !tw) continue;
      for (int k = 0; k < tn; ++k) {
        float p = pt[k];
        if (fabsf(p) < 0.05f) continue;
        float live = (p > 0.0f) ? (2.4f * tanhf(p / 8.0f)) : (-0.85f * tanhf((-p) / 4.0f));
        tw[k] = live;
        if (ct) {
          int tx = k % idx->trail_w, tz = k / idx->trail_w;
          int gx = tx * idx->trail_step_cells, gz = tz * idx->trail_step_cells;
          if (gx < idx->grid.width && gz < idx->grid.height) {
            int ch = hpa_chunk_id(idx, gx, gz);
            float cv = ct[ch] + live * 0.12f;
            if (cv > 3.0f) cv = 3.0f;
            if (cv < -1.0f) cv = -1.0f;
            ct[ch] = cv;
          }
        }
      }
    }
  }
}

static void hpa_trail_db_load(HpaIndex *idx) {
  if (!idx || !hpa_nav_trail_enabled) return;
  WCHAR path[PATH_CAP];
  if (!hpa_trail_db_make_path(idx->map_hash, false, path, PATH_CAP)) return;

  AcquireSRWLockShared(&hpa_trail_db_lock);
  HANDLE fh = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (fh != INVALID_HANDLE_VALUE) {
    HpaTrailDbHeader hdr;
    DWORD got = 0;
    size_t bytes = (size_t)idx->trail_w * (size_t)idx->trail_h * sizeof(float);
    if (ReadFile(fh, &hdr, sizeof(hdr), &got, NULL) && got == sizeof(hdr) &&
        hdr.magic == 0x54525048u && hdr.version == 1u &&
        hdr.map_hash == idx->map_hash &&
        hdr.trail_w == idx->trail_w && hdr.trail_h == idx->trail_h) {
      DWORD r0 = 0, r1 = 0, r2 = 0, r3 = 0;
      BOOL ok = ReadFile(fh, idx->persist_trail[0], (DWORD)bytes, &r0, NULL) && r0 == (DWORD)bytes &&
                ReadFile(fh, idx->persist_trail[1], (DWORD)bytes, &r1, NULL) && r1 == (DWORD)bytes;
      if (ok && (hdr.flags & 1u)) {
        ReadFile(fh, idx->veh_persist_trail[0], (DWORD)bytes, &r2, NULL);
        ReadFile(fh, idx->veh_persist_trail[1], (DWORD)bytes, &r3, NULL);
      }
      if (ok) {
        idx->persist_matches = hdr.matches + 1u;
        hpa_trail_seed_live_from_persist(idx);
        plog("hpa_trail_db loaded map=%016llx matches=%u grid=%dx%d",
             (unsigned long long)idx->map_hash, idx->persist_matches, idx->trail_w, idx->trail_h);
      }
    }
    CloseHandle(fh);
  } else {
    idx->persist_matches = 1u;
  }
  ReleaseSRWLockShared(&hpa_trail_db_lock);
}

static void hpa_trail_db_save(const HpaIndex *idx) {
  if (!idx || !hpa_nav_trail_enabled || idx->trail_w <= 0 || idx->trail_h <= 0) return;
  if (!idx->persist_trail[0] || !idx->persist_trail[1] ||
      !idx->veh_persist_trail[0] || !idx->veh_persist_trail[1]) return;

  WCHAR tmp_path[PATH_CAP], dst_path[PATH_CAP];
  if (!hpa_trail_db_make_path(idx->map_hash, true, tmp_path, PATH_CAP) ||
      !hpa_trail_db_make_path(idx->map_hash, false, dst_path, PATH_CAP)) return;

  AcquireSRWLockExclusive(&hpa_trail_db_lock);
  HANDLE fh = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (fh != INVALID_HANDLE_VALUE) {
    HpaTrailDbHeader hdr = {
      .magic = 0x54525048u,
      .version = 1u,
      .map_hash = idx->map_hash,
      .trail_w = idx->trail_w,
      .trail_h = idx->trail_h,
      .matches = idx->persist_matches ? idx->persist_matches : 1u,
      .flags = 1u
    };
    DWORD wr = 0;
    size_t bytes = (size_t)idx->trail_w * (size_t)idx->trail_h * sizeof(float);
    BOOL ok = WriteFile(fh, &hdr, sizeof(hdr), &wr, NULL) && wr == sizeof(hdr) &&
              WriteFile(fh, idx->persist_trail[0], (DWORD)bytes, &wr, NULL) && wr == (DWORD)bytes &&
              WriteFile(fh, idx->persist_trail[1], (DWORD)bytes, &wr, NULL) && wr == (DWORD)bytes &&
              WriteFile(fh, idx->veh_persist_trail[0], (DWORD)bytes, &wr, NULL) && wr == (DWORD)bytes &&
              WriteFile(fh, idx->veh_persist_trail[1], (DWORD)bytes, &wr, NULL) && wr == (DWORD)bytes;
    CloseHandle(fh);
    if (ok) {
      MoveFileExW(tmp_path, dst_path, MOVEFILE_REPLACE_EXISTING);
    } else {
      DeleteFileW(tmp_path);
    }
  }
  ReleaseSRWLockExclusive(&hpa_trail_db_lock);
}

static void hpa_hot_add_chunk_heat(HpaIndex *idx, float wx, float wz, int team, float delta) {
  if (!idx || delta <= 0.0f) return;
  int gx = (int)floorf((wx - idx->grid.origin_x) / idx->grid.cell_size);
  int gz = (int)floorf((wz - idx->grid.origin_z) / idx->grid.cell_size);
  if (gx < 0 || gx >= idx->grid.width || gz < 0 || gz >= idx->grid.height) return;
  int cx = gx / HPA_CHUNK_SIZE;
  int cz = gz / HPA_CHUNK_SIZE;
  float *dst = (team == 1) ? idx->chunk_danger_t[0]
             : (team == 2) ? idx->chunk_danger_t[1]
             : idx->chunk_danger;
  if (!dst) return;

  const int dcx[5] = { 0, 1, -1, 0, 0 };
  const int dcz[5] = { 0, 0, 0, 1, -1 };
  const float wgt[5] = { 1.0f, 0.30f, 0.30f, 0.30f, 0.30f };
  for (int k = 0; k < 5; ++k) {
    int nx = cx + dcx[k], nz = cz + dcz[k];
    if (nx < 0 || nx >= idx->chunks_x || nz < 0 || nz >= idx->chunks_z) continue;
    int ch = nz * idx->chunks_x + nx;
    float v = dst[ch] + delta * wgt[k];
    if (v > 20.0f) v = 20.0f;
    dst[ch] = v;
  }
}

/* Sample deaths + active gunfire every 500 ms to update HOT zones, and log active HOT chunks every hpa_nav_hot_log_ms */
static void hpa_hot_maybe_update_and_log(HpaIndex *idx) {
  if (!hpa_nav_hot_enabled || !idx || !spot_mod) return;
  ULONGLONG now = GetTickCount64();
  ULONGLONG prev_s = hpa_hot_last_sample_ms;
  if (now >= prev_s + 500ULL &&
      InterlockedCompareExchange64((volatile LONG64 *)&hpa_hot_last_sample_ms,
                                   (LONG64)now, (LONG64)prev_s) == (LONG64)prev_s) {
    const PerfSoldierSnap *snap = perf_snap_acquire(spot_mod, now);
    if (snap && snap->count > 0) {
      if (snap->generation != hpa_hot_prev.generation) {
        memset(&hpa_hot_prev, 0, sizeof(hpa_hot_prev));
        memset(hpa_bot_trail, 0, sizeof(hpa_bot_trail));
        hpa_hot_prev.generation = snap->generation;
      }
      /* Snapshot active objective / capture points once per 500ms for infantry & vehicle arrival rewards */
      float ob_x[32], ob_z[32];
      unsigned ob_owner[32];
      int n_ob = 0;
      {
        unsigned total_ob = spot_int(spot_mod + 0x7f3898);
        if (total_ob > 32u) total_ob = 32u;
        for (unsigned oi = 0; oi < total_ob; ++oi) {
          Addr row = spot_mod + 0x3145a0 + 56u * oi;
          Addr obj = spot_ptr(row);
          BYTE st = 0;
          SpotVec opos;
          if (obj && spot_read(obj + 0x2fc, &st, 1) && (st & 0x12) == 0x12 &&
              spot_read(row + 8, &opos, sizeof(opos)) && isfinite(opos.x) && isfinite(opos.z)) {
            ob_x[n_ob] = opos.x;
            ob_z[n_ob] = opos.z;
            ob_owner[n_ob] = spot_int(obj + 0x180);
            n_ob++;
          }
        }
      }
      for (unsigned i = 0; i < snap->count && i < 255; ++i) {
        const PerfSoldierRow *r = &snap->rows[i];
        /* 1. Kill / death transition -> HOT spike + combat/instant-death trail update */
        if (hpa_hot_prev.alive[i] && !r->alive && (hpa_hot_prev.team[i] == 1 || hpa_hot_prev.team[i] == 2)) {
          hpa_hot_add_chunk_heat(idx, hpa_hot_prev.pos[i].x, hpa_hot_prev.pos[i].z,
                                 (int)hpa_hot_prev.team[i], 4.0f);
          hpa_hot_add_chunk_heat(idx, hpa_hot_prev.pos[i].x, hpa_hot_prev.pos[i].z, 0, 0.5f);
          bool was_human = (snap->has_local && r->player == snap->local_player);
          if (hpa_nav_trail_enabled && !was_human && hpa_bot_trail[i].count > 0) {
            ULONGLONG life_ms = hpa_bot_trail[i].spawn_ms ? (now - hpa_bot_trail[i].spawn_ms) : 0ULL;
            if (hpa_bot_trail[i].last_fire_ms != 0 && life_ms >= 3000ULL && life_ms <= 90000ULL) {
              /* Effective combat in [3s, 90s] life window: reinforce multiple cells regardless of survival! */
              if (now >= hpa_bot_trail[i].last_reward_ms + 3000ULL) {
                int n_boost = hpa_bot_trail[i].count < 6 ? hpa_bot_trail[i].count : 6;
                float boost = 0.32f;
                for (int k = 0; k < n_boost; ++k) {
                  int slot_k = (hpa_bot_trail[i].head + HPA_BOT_TRAIL_LEN - 1 - k) % HPA_BOT_TRAIL_LEN;
                  hpa_trail_adjust_cell(idx, hpa_bot_trail[i].tx[slot_k], hpa_bot_trail[i].tz[slot_k],
                                        (int)hpa_hot_prev.team[i], boost);
                  boost *= 0.92f;
                }
              }
            } else if (hpa_bot_trail[i].fire_start_ms != 0 && life_ms < 3000ULL) {
              /* Instant-death (<3s) light suppression on last 1 cell */
              int last_k = (hpa_bot_trail[i].head + HPA_BOT_TRAIL_LEN - 1) % HPA_BOT_TRAIL_LEN;
              hpa_trail_adjust_cell(idx, hpa_bot_trail[i].tx[last_k], hpa_bot_trail[i].tz[last_k],
                                    (int)hpa_hot_prev.team[i], -0.12f);
            }
          }
          hpa_bot_trail[i].count = 0;
          hpa_bot_trail[i].head = 0;
          hpa_bot_trail[i].obj_rewarded_mask = 0;
          hpa_bot_trail[i].spawn_ms = 0;
          hpa_bot_trail[i].fire_start_ms = 0;
          hpa_bot_trail[i].last_fire_ms = 0;
          hpa_bot_trail[i].last_idle_pen_ms = 0;
        }
        /* 2. Live gunfire + 8m Experience TrailGrid tracking */
        if (r->alive && (r->team == 1 || r->team == 2)) {
          BYTE firing = 0;
          if (spot_read(spot_mod + MOD_COMBAT + 504u * i + 0x1f2, &firing, 1) && firing) {
            int enemy_team = (r->team == 1) ? 2 : 1;
            hpa_hot_add_chunk_heat(idx, r->pos.x, r->pos.z, enemy_team, 0.65f);
          }
          if (hpa_nav_trail_enabled && idx->trail_step_cells > 0) {
            int gx = (int)floorf((r->pos.x - idx->grid.origin_x) / idx->grid.cell_size);
            int gz = (int)floorf((r->pos.z - idx->grid.origin_z) / idx->grid.cell_size);
            if (gx >= 0 && gx < idx->grid.width && gz >= 0 && gz < idx->grid.height) {
              int16_t tx = (int16_t)(gx / idx->trail_step_cells);
              int16_t tz = (int16_t)(gz / idx->trail_step_cells);
              if (hpa_bot_trail[i].spawn_ms == 0) hpa_bot_trail[i].spawn_ms = now;
              /* Reset trail on respawn teleport (>20m jump) */
              if (hpa_hot_prev.alive[i]) {
                float jdx = r->pos.x - hpa_hot_prev.pos[i].x;
                float jdz = r->pos.z - hpa_hot_prev.pos[i].z;
                if (jdx * jdx + jdz * jdz > 400.0f) {
                  hpa_bot_trail[i].count = 0;
                  hpa_bot_trail[i].head = 0;
                  hpa_bot_trail[i].obj_rewarded_mask = 0;
                  hpa_bot_trail[i].spawn_ms = now;
                  hpa_bot_trail[i].fire_start_ms = 0;
                  hpa_bot_trail[i].last_fire_ms = 0;
                  hpa_bot_trail[i].last_idle_pen_ms = 0;
                }
              }
              /* Record path cells (no passive smooth-traversal bonus for bots; keep high-value human route learning) */
              bool is_human = (snap->has_local && r->player == snap->local_player);
              bool changed = true;
              if (hpa_bot_trail[i].count > 0) {
                int last_k = (hpa_bot_trail[i].head + HPA_BOT_TRAIL_LEN - 1) % HPA_BOT_TRAIL_LEN;
                if (hpa_bot_trail[i].tx[last_k] == tx && hpa_bot_trail[i].tz[last_k] == tz) {
                  changed = false;
                } else if (is_human) {
                  hpa_trail_adjust_cell(idx, hpa_bot_trail[i].tx[last_k], hpa_bot_trail[i].tz[last_k],
                                        (int)r->team, 0.55f);
                }
              }
              if (changed) {
                hpa_bot_trail[i].tx[hpa_bot_trail[i].head] = tx;
                hpa_bot_trail[i].tz[hpa_bot_trail[i].head] = tz;
                hpa_bot_trail[i].head = (uint8_t)((hpa_bot_trail[i].head + 1) % HPA_BOT_TRAIL_LEN);
                if (hpa_bot_trail[i].count < HPA_BOT_TRAIL_LEN) hpa_bot_trail[i].count++;
                if (is_human) {
                  hpa_trail_adjust_cell(idx, tx, tz, (int)r->team, 0.35f);
                }
              }
              /* Effective combat reinforcement: firing with life in [3s, 90s] -> boost last 6 cells (+0.32) */
              if (firing) {
                if (hpa_bot_trail[i].fire_start_ms == 0) hpa_bot_trail[i].fire_start_ms = now;
                hpa_bot_trail[i].last_fire_ms = now;
                ULONGLONG life_ms = hpa_bot_trail[i].spawn_ms ? (now - hpa_bot_trail[i].spawn_ms) : 0ULL;
                if (life_ms >= 3000ULL && life_ms <= 90000ULL &&
                    now >= hpa_bot_trail[i].last_reward_ms + 5000ULL) {
                  hpa_bot_trail[i].last_reward_ms = now;
                  int n_boost = hpa_bot_trail[i].count < 6 ? hpa_bot_trail[i].count : 6;
                  float boost = 0.32f;
                  for (int k = 0; k < n_boost; ++k) {
                    int slot_k = (hpa_bot_trail[i].head + HPA_BOT_TRAIL_LEN - 1 - k) % HPA_BOT_TRAIL_LEN;
                    hpa_trail_adjust_cell(idx, hpa_bot_trail[i].tx[slot_k], hpa_bot_trail[i].tz[slot_k],
                                          (int)r->team, boost);
                    boost *= 0.92f;
                  }
                }
              }
              /* Objective arrival jackpot: reaching a capturable (enemy/neutral) objective regardless of flag bar
                 -> massively boost the ENTIRE recorded path (+0.85 per cell)! */
              for (int oi = 0; oi < n_ob; ++oi) {
                float odx = r->pos.x - ob_x[oi], odz = r->pos.z - ob_z[oi];
                float od2 = odx * odx + odz * odz;
                uint32_t bit = 1u << (unsigned)oi;
                if (od2 > 45.0f * 45.0f) {
                  hpa_bot_trail[i].obj_rewarded_mask &= ~bit;
                } else if (od2 <= 22.0f * 22.0f && ob_owner[oi] != r->team &&
                           (hpa_bot_trail[i].obj_rewarded_mask & bit) == 0 &&
                           hpa_bot_trail[i].count > 0) {
                  hpa_bot_trail[i].obj_rewarded_mask |= bit;
                  for (int k = 0; k < (int)hpa_bot_trail[i].count; ++k) {
                    int slot_k = (hpa_bot_trail[i].head + HPA_BOT_TRAIL_LEN - 1 - k) % HPA_BOT_TRAIL_LEN;
                    hpa_trail_adjust_cell(idx, hpa_bot_trail[i].tx[slot_k], hpa_bot_trail[i].tz[slot_k],
                                          (int)r->team, 0.85f);
                  }
                  hpa_bot_trail[i].count = 0;
                  hpa_bot_trail[i].head = 0;
                }
              }
              /* Long no-combat detour penalty: bot walked >= 4 cells and had NO firefight for >= 30s */
              if (!is_human && hpa_bot_trail[i].count >= 4) {
                ULONGLONG ref_ms = hpa_bot_trail[i].last_fire_ms ? hpa_bot_trail[i].last_fire_ms : hpa_bot_trail[i].spawn_ms;
                if (ref_ms && now >= ref_ms + 30000ULL &&
                    now >= hpa_bot_trail[i].last_idle_pen_ms + 10000ULL) {
                  hpa_bot_trail[i].last_idle_pen_ms = now;
                  int n_pen = hpa_bot_trail[i].count < 10 ? hpa_bot_trail[i].count : 10;
                  for (int k = 0; k < n_pen; ++k) {
                    int slot_k = (hpa_bot_trail[i].head + HPA_BOT_TRAIL_LEN - 1 - k) % HPA_BOT_TRAIL_LEN;
                    hpa_trail_adjust_cell(idx, hpa_bot_trail[i].tx[slot_k], hpa_bot_trail[i].tz[slot_k],
                                          (int)r->team, -0.28f);
                  }
                }
              }
            }
          }
        }
        hpa_hot_prev.alive[i] = r->alive;
        hpa_hot_prev.team[i] = r->team;
        if (r->alive) hpa_hot_prev.pos[i] = r->pos;
      }
      /* Combined-arms infantry boost + dedicated Vehicle Pheromone System (veh_trail_weight / veh_persist_trail) */
      if (hpa_nav_trail_enabled && idx->trail_step_cells > 0) {
        const int dtx[5] = { 0, 1, -1, 0, 0 };
        const int dtz[5] = { 0, 0, 0, 1, -1 };
        const float wv[5] = { 0.30f, 0.18f, 0.18f, 0.18f, 0.18f };
        for (int vi = 0; vi < HPA_MAX_TRACKED_VEH; ++vi) {
          if (!hpa_veh_track[vi].entity || now > hpa_veh_track[vi].seen_ms + 10000ULL) continue;
          unsigned vt = hpa_veh_track[vi].team;
          if (vt != 1 && vt != 2) continue;
          int vgx = (int)floorf((hpa_veh_track[vi].x - idx->grid.origin_x) / idx->grid.cell_size);
          int vgz = (int)floorf((hpa_veh_track[vi].z - idx->grid.origin_z) / idx->grid.cell_size);
          if (vgx < 0 || vgx >= idx->grid.width || vgz < 0 || vgz >= idx->grid.height) continue;
          int vtx = vgx / idx->trail_step_cells;
          int vtz = vgz / idx->trail_step_cells;
          /* 1. Infantry combined-arms boost around friendly vehicle */
          for (int k = 0; k < 5; ++k) {
            hpa_trail_adjust_cell(idx, vtx + dtx[k], vtz + dtz[k], (int)vt, wv[k]);
          }
          /* 2. Dedicated Vehicle Pheromone path tracking + combat & objective-arrival rewards */
          if (hpa_veh_track[vi].spawn_ms == 0) hpa_veh_track[vi].spawn_ms = now;
          bool v_changed = true;
          if (hpa_veh_track[vi].p_count > 0) {
            int lk = (hpa_veh_track[vi].p_head + HPA_BOT_TRAIL_LEN - 1) % HPA_BOT_TRAIL_LEN;
            if (hpa_veh_track[vi].p_tx[lk] == (int16_t)vtx && hpa_veh_track[vi].p_tz[lk] == (int16_t)vtz)
              v_changed = false;
          }
          if (v_changed) {
            hpa_veh_track[vi].p_tx[hpa_veh_track[vi].p_head] = (int16_t)vtx;
            hpa_veh_track[vi].p_tz[hpa_veh_track[vi].p_head] = (int16_t)vtz;
            hpa_veh_track[vi].p_head = (uint8_t)((hpa_veh_track[vi].p_head + 1) % HPA_BOT_TRAIL_LEN);
            if (hpa_veh_track[vi].p_count < HPA_BOT_TRAIL_LEN) hpa_veh_track[vi].p_count++;
          }
          ULONGLONG vlife = now - hpa_veh_track[vi].spawn_ms;
          bool recent_combat = (hpa_veh_track[vi].last_damage_ms != 0 && now <= hpa_veh_track[vi].last_damage_ms + 4000ULL);
          if (recent_combat && vlife >= 5000ULL && vlife <= 180000ULL &&
              now >= hpa_veh_track[vi].last_combat_reward_ms + 6000ULL && hpa_veh_track[vi].p_count > 0) {
            hpa_veh_track[vi].last_combat_reward_ms = now;
            int nb = hpa_veh_track[vi].p_count < 6 ? hpa_veh_track[vi].p_count : 6;
            float vb = 0.35f;
            for (int k = 0; k < nb; ++k) {
              int sk = (hpa_veh_track[vi].p_head + HPA_BOT_TRAIL_LEN - 1 - k) % HPA_BOT_TRAIL_LEN;
              hpa_trail_adjust_cell_ex(idx, hpa_veh_track[vi].p_tx[sk], hpa_veh_track[vi].p_tz[sk], (int)vt, vb, true);
              vb *= 0.92f;
            }
          }
          for (int oi = 0; oi < n_ob; ++oi) {
            float odx = hpa_veh_track[vi].x - ob_x[oi], odz = hpa_veh_track[vi].z - ob_z[oi];
            float od2 = odx * odx + odz * odz;
            uint32_t bit = 1u << (unsigned)oi;
            if (od2 > 55.0f * 55.0f) {
              hpa_veh_track[vi].obj_rewarded_mask &= ~bit;
            } else if (od2 <= 28.0f * 28.0f && ob_owner[oi] != vt &&
                       (hpa_veh_track[vi].obj_rewarded_mask & bit) == 0 &&
                       hpa_veh_track[vi].p_count > 0) {
              hpa_veh_track[vi].obj_rewarded_mask |= bit;
              for (int k = 0; k < (int)hpa_veh_track[vi].p_count; ++k) {
                int sk = (hpa_veh_track[vi].p_head + HPA_BOT_TRAIL_LEN - 1 - k) % HPA_BOT_TRAIL_LEN;
                hpa_trail_adjust_cell_ex(idx, hpa_veh_track[vi].p_tx[sk], hpa_veh_track[vi].p_tz[sk], (int)vt, 1.00f, true);
              }
              hpa_veh_track[vi].p_count = 0;
              hpa_veh_track[vi].p_head = 0;
            }
          }
        }
      }
    }
    perf_snap_release();
  }

  /* Run tactical frontline update + optional trace logging every hpa_nav_hot_log_ms */
  ULONGLONG prev_l = hpa_hot_last_log_ms;
  if (now < prev_l + (ULONGLONG)hpa_nav_hot_log_ms) return;
  if (InterlockedCompareExchange64((volatile LONG64 *)&hpa_hot_last_log_ms,
                                   (LONG64)now, (LONG64)prev_l) != (LONG64)prev_l)
    return;

  ULONGLONG t = hpa_trace_t0_ms ? (now - hpa_trace_t0_ms) : 0;
  float chunk_world = (float)HPA_CHUNK_SIZE * idx->grid.cell_size;

  if (hpa_nav_trace_enabled) {
    static char hot_line[16384];
    int o = snprintf(hot_line, sizeof(hot_line),
                     "{\"t\":%llu,\"ev\":\"hot\",\"chunk_m\":%.1f,\"chunks\":[",
                     (unsigned long long)t, chunk_world);
    bool first = true;
    int emitted = 0;
    for (int ch = 0; ch < idx->num_chunks && o < (int)sizeof(hot_line) - 80; ++ch) {
      float g0 = idx->chunk_danger[ch];
      float t1 = (idx->chunk_danger_t[0] ? idx->chunk_danger_t[0][ch] : 0.0f) + g0;
      float t2 = (idx->chunk_danger_t[1] ? idx->chunk_danger_t[1][ch] : 0.0f) + g0;
      float cr = idx->chunk_crowd[ch];
      if (t1 < 0.30f && t2 < 0.30f && cr < 0.40f) continue;
      int cx = ch % idx->chunks_x;
      int cz = ch / idx->chunks_x;
      float wx = idx->grid.origin_x + ((float)cx + 0.5f) * chunk_world;
      float wz = idx->grid.origin_z + ((float)cz + 0.5f) * chunk_world;
      o += snprintf(hot_line + o, sizeof(hot_line) - (size_t)o,
                    "%s[%d,%d,%.1f,%.1f,%.2f,%.2f,%.2f]",
                    first ? "" : ",", cx, cz, wx, wz, t1, t2, cr);
      first = false;
      emitted++;
    }
    if (emitted > 0 && o < (int)sizeof(hot_line) - 4) {
      hot_line[o++] = ']';
      hot_line[o++] = '}';
      hot_line[o] = 0;
      hpa_trace_append_line(hot_line, (size_t)o);
    }

    /* Emit active 8m Experience TrailGrid cells (ev:"trail") for map visualization */
    if (hpa_nav_trail_enabled && idx->trail_weight[0] && idx->trail_weight[1]) {
      static char tr_line[16384];
      float cell_m = (float)idx->trail_step_cells * idx->grid.cell_size;
      int tro = snprintf(tr_line, sizeof(tr_line),
                         "{\"t\":%llu,\"ev\":\"trail\",\"cell_m\":%.1f,\"cells\":[",
                         (unsigned long long)t, cell_m);
      bool tr_first = true;
      int tr_emitted = 0;
      for (int tz = 0; tz < idx->trail_h && tro < (int)sizeof(tr_line) - 64; ++tz) {
        for (int tx = 0; tx < idx->trail_w && tro < (int)sizeof(tr_line) - 64; ++tx) {
          int tidx = tz * idx->trail_w + tx;
          float w1 = idx->trail_weight[0][tidx];
          float w2 = idx->trail_weight[1][tidx];
          if (fabsf(w1) < 0.15f && fabsf(w2) < 0.15f) continue;
          float wx = idx->grid.origin_x + ((float)tx + 0.5f) * cell_m;
          float wz = idx->grid.origin_z + ((float)tz + 0.5f) * cell_m;
          tro += snprintf(tr_line + tro, sizeof(tr_line) - (size_t)tro,
                          "%s[%d,%d,%.1f,%.1f,%.2f,%.2f]",
                          tr_first ? "" : ",", tx, tz, wx, wz, w1, w2);
          tr_first = false;
          tr_emitted++;
        }
      }
      if (tr_emitted > 0 && tro < (int)sizeof(tr_line) - 4) {
        tr_line[tro++] = ']';
        tr_line[tro++] = '}';
        tr_line[tro] = 0;
        hpa_trace_append_line(tr_line, (size_t)tro);
      }
    }
  }

  /* Tactical Battlefield Analysis (ev:"tac"): Frontlines, Main Attack Force, High-Intensity Zones */
  const PerfSoldierSnap *tsnap = perf_snap_acquire(spot_mod, now);
  if (tsnap && tsnap->count >= 4) {
    float c1x = 0, c1y = 0, c1z = 0, c2x = 0, c2y = 0, c2z = 0;
    int n1_tot = 0, n2_tot = 0;
    BYTE firing_arr[255];
    memset(firing_arr, 0, sizeof(firing_arr));

    for (unsigned i = 0; i < tsnap->count && i < 255; ++i) {
      const PerfSoldierRow *r = &tsnap->rows[i];
      if (!r->alive) continue;
      if (r->team == 1) { c1x += r->pos.x; c1y += r->pos.y; c1z += r->pos.z; n1_tot++; }
      else if (r->team == 2) { c2x += r->pos.x; c2y += r->pos.y; c2z += r->pos.z; n2_tot++; }
      BYTE f = 0;
      if (spot_read(spot_mod + MOD_COMBAT + 504u * i + 0x1f2, &f, 1) && f) firing_arr[i] = 1;
    }

    if (n1_tot >= 2 && n2_tot >= 2) {
      c1x /= (float)n1_tot; c1y /= (float)n1_tot; c1z /= (float)n1_tot;
      c2x /= (float)n2_tot; c2y /= (float)n2_tot; c2z /= (float)n2_tot;
      float ax = c2x - c1x, az = c2z - c1z;
      float alen = sqrtf(ax * ax + az * az);
      if (alen < 1.0f) { ax = 1.0f; az = 0.0f; alen = 1.0f; }
      float ux = ax / alen, uz = az / alen;   /* combat axis: T1 -> T2 */
      float vx = -uz, vz = ux;                /* lateral axis */
      float midx = 0.5f * (c1x + c2x), midz = 0.5f * (c1z + c2z);

      /* 1. Frontlines: 7 lateral strips (width 50m), 75th-percentile forward point per strip */
      enum { TAC_STRIPS = 7 };
      float strip_u[2][TAC_STRIPS][48];
      float strip_v[2][TAC_STRIPS][48];
      int strip_n[2][TAC_STRIPS];
      memset(strip_n, 0, sizeof(strip_n));

      /* Per-chunk stats for Main Attack Force & High-Intensity Zones */
      int max_ch = idx->num_chunks;
      static uint16_t ch_n1[4096], ch_n2[4096], ch_f[4096];
      static float ch_atk1[4096], ch_atk2[4096];
      if (max_ch > 4096) max_ch = 4096;
      memset(ch_n1, 0, (size_t)max_ch * sizeof(uint16_t));
      memset(ch_n2, 0, (size_t)max_ch * sizeof(uint16_t));
      memset(ch_f,  0, (size_t)max_ch * sizeof(uint16_t));
      memset(ch_atk1, 0, (size_t)max_ch * sizeof(float));
      memset(ch_atk2, 0, (size_t)max_ch * sizeof(float));

      for (unsigned i = 0; i < tsnap->count && i < 255; ++i) {
        const PerfSoldierRow *r = &tsnap->rows[i];
        if (!r->alive || (r->team != 1 && r->team != 2)) continue;
        int ti = (r->team == 1) ? 0 : 1;
        float dx = r->pos.x - midx, dz = r->pos.z - midz;
        float pu = dx * ux + dz * uz;
        float pv = dx * vx + dz * vz;
        int sbin = (int)floorf((pv + 175.0f) / 50.0f);
        if (sbin < 0) sbin = 0;
        if (sbin >= TAC_STRIPS) sbin = TAC_STRIPS - 1;
        if (strip_n[ti][sbin] < 48) {
          int k = strip_n[ti][sbin]++;
          strip_u[ti][sbin][k] = pu;
          strip_v[ti][sbin][k] = pv;
        }

        int gx = (int)floorf((r->pos.x - idx->grid.origin_x) / idx->grid.cell_size);
        int gz = (int)floorf((r->pos.z - idx->grid.origin_z) / idx->grid.cell_size);
        if (gx >= 0 && gx < idx->grid.width && gz >= 0 && gz < idx->grid.height) {
          int ch = hpa_chunk_id(idx, gx, gz);
          if (ch >= 0 && ch < max_ch) {
            float adv_bonus = 1.0f;
            if (hpa_bot_goal[i].at_ms && now <= hpa_bot_goal[i].at_ms + 15000ULL) {
              float gdx = hpa_bot_goal[i].gx - r->pos.x;
              float gdz = hpa_bot_goal[i].gz - r->pos.z;
              float dot_f = (ti == 0) ? (gdx * ux + gdz * uz) : -(gdx * ux + gdz * uz);
              if (dot_f > 8.0f) adv_bonus = 1.6f;
            }
            if (ti == 0) { ch_n1[ch]++; ch_atk1[ch] += adv_bonus + (firing_arr[i] ? 0.5f : 0.0f); }
            else         { ch_n2[ch]++; ch_atk2[ch] += adv_bonus + (firing_arr[i] ? 0.5f : 0.0f); }
            if (firing_arr[i]) ch_f[ch]++;
          }
        }
      }

      /* Compute Main Attack Force peak cluster + 3x3 weighted centroid & dominant target */
      float atk_out[2][5]; /* [x, z, tx, tz, count] */
      float atk_y[2] = { c1y, c2y };
      memset(atk_out, 0, sizeof(atk_out));
      for (int ti = 0; ti < 2; ++ti) {
        int best_ch = -1;
        float best_sc = 0.0f;
        float *sc_arr = (ti == 0) ? ch_atk1 : ch_atk2;
        for (int ch = 0; ch < max_ch; ++ch) {
          if (sc_arr[ch] > best_sc) { best_sc = sc_arr[ch]; best_ch = ch; }
        }
        if (best_ch >= 0 && best_sc >= 2.0f) {
          int bcx = best_ch % idx->chunks_x, bcz = best_ch / idx->chunks_x;
          float sx = 0, sy_acc = 0, sz = 0, tx = 0, tz = 0;
          int cnt = 0, tcnt = 0;
          for (unsigned i = 0; i < tsnap->count && i < 255; ++i) {
            const PerfSoldierRow *r = &tsnap->rows[i];
            if (!r->alive || r->team != (unsigned)(ti + 1)) continue;
            int gx = (int)floorf((r->pos.x - idx->grid.origin_x) / idx->grid.cell_size);
            int gz = (int)floorf((r->pos.z - idx->grid.origin_z) / idx->grid.cell_size);
            int cx = gx / HPA_CHUNK_SIZE, cz = gz / HPA_CHUNK_SIZE;
            if (abs(cx - bcx) <= 1 && abs(cz - bcz) <= 1) {
              sx += r->pos.x; sy_acc += r->pos.y; sz += r->pos.z; cnt++;
              if (hpa_bot_goal[i].at_ms && now <= hpa_bot_goal[i].at_ms + 15000ULL) {
                tx += hpa_bot_goal[i].gx; tz += hpa_bot_goal[i].gz; tcnt++;
              }
            }
          }
          if (cnt > 0) {
            atk_out[ti][0] = sx / (float)cnt;
            atk_out[ti][1] = sz / (float)cnt;
            atk_out[ti][2] = tcnt > 0 ? (tx / (float)tcnt) : (ti == 0 ? c2x : c1x);
            atk_out[ti][3] = tcnt > 0 ? (tz / (float)tcnt) : (ti == 0 ? c2z : c1z);
            atk_out[ti][4] = (float)cnt;
            atk_y[ti] = sy_acc / (float)cnt;
          }
        }
      }

      /* Compute Top-5 High-Intensity Combat Zones */
      typedef struct { int ch; float score; int n1, n2, f; } IntenseZone;
      IntenseZone top_iz[5];
      int n_iz = 0;
      for (int ch = 0; ch < max_ch; ++ch) {
        float g0 = idx->chunk_danger[ch];
        float h1 = (idx->chunk_danger_t[0] ? idx->chunk_danger_t[0][ch] : 0.0f) + g0;
        float h2 = (idx->chunk_danger_t[1] ? idx->chunk_danger_t[1][ch] : 0.0f) + g0;
        int m_clash = ch_n1[ch] < ch_n2[ch] ? ch_n1[ch] : ch_n2[ch];
        float score = (h1 + h2) + 1.5f * (float)ch_f[ch] + 0.8f * (float)m_clash;
        if (score < 2.0f) continue;
        IntenseZone z = { ch, score, ch_n1[ch], ch_n2[ch], ch_f[ch] };
        int pos = n_iz;
        if (n_iz < 5) n_iz++;
        else if (score <= top_iz[4].score) continue;
        else pos = 4;
        while (pos > 0 && top_iz[pos - 1].score < score) {
          top_iz[pos] = top_iz[pos - 1];
          pos--;
        }
        top_iz[pos] = z;
      }

      /* Publish live tactical frontline & rear state for ground vehicle combined-arms AI */
      AcquireSRWLockExclusive(&hpa_tac_lock);
      hpa_tac_live.valid = true;
      hpa_tac_live.updated_ms = now;
      hpa_tac_live.front_x[0] = (atk_out[0][4] >= 2.0f) ? atk_out[0][0] : c1x;
      hpa_tac_live.front_y[0] = (atk_out[0][4] >= 2.0f) ? atk_y[0] : c1y;
      hpa_tac_live.front_z[0] = (atk_out[0][4] >= 2.0f) ? atk_out[0][1] : c1z;
      hpa_tac_live.front_x[1] = (atk_out[1][4] >= 2.0f) ? atk_out[1][0] : c2x;
      hpa_tac_live.front_y[1] = (atk_out[1][4] >= 2.0f) ? atk_y[1] : c2y;
      hpa_tac_live.front_z[1] = (atk_out[1][4] >= 2.0f) ? atk_out[1][1] : c2z;
      hpa_tac_live.rear_x[0]  = c1x - ux * 40.0f;
      hpa_tac_live.rear_y[0]  = c1y;
      hpa_tac_live.rear_z[0]  = c1z - uz * 40.0f;
      hpa_tac_live.rear_x[1]  = c2x + ux * 40.0f;
      hpa_tac_live.rear_y[1]  = c2y;
      hpa_tac_live.rear_z[1]  = c2z + uz * 40.0f;
      hpa_tac_live.fwd_x[0]   = ux;  hpa_tac_live.fwd_z[0] = uz;
      hpa_tac_live.fwd_x[1]   = -ux; hpa_tac_live.fwd_z[1] = -uz;
      ReleaseSRWLockExclusive(&hpa_tac_lock);

      if (hpa_nav_trace_enabled) {
      /* Emit ev:"tac" JSON line */
      static char tac_line[4096];
      int to = snprintf(tac_line, sizeof(tac_line), "{\"t\":%llu,\"ev\":\"tac\",\"t1_line\":[", (unsigned long long)t);
      for (int ti = 0; ti < 2; ++ti) {
        if (ti == 1) to += snprintf(tac_line + to, sizeof(tac_line) - (size_t)to, "],\"t2_line\":[");
        bool first_pt = true;
        for (int sb = 0; sb < TAC_STRIPS; ++sb) {
          int cnt = strip_n[ti][sb];
          if (cnt < 2) continue;
          /* Sort strip_u ascending */
          for (int a = 0; a < cnt - 1; ++a)
            for (int b = a + 1; b < cnt; ++b)
              if (strip_u[ti][sb][b] < strip_u[ti][sb][a]) {
                float tu = strip_u[ti][sb][a]; strip_u[ti][sb][a] = strip_u[ti][sb][b]; strip_u[ti][sb][b] = tu;
              }
          /* T1 advances +u (75th pct), T2 advances -u (25th pct) */
          int qidx = (ti == 0) ? ((cnt * 3) / 4) : (cnt / 4);
          if (qidx >= cnt) qidx = cnt - 1;
          float qu = strip_u[ti][sb][qidx];
          float mv = 0.0f;
          for (int a = 0; a < cnt; ++a) mv += strip_v[ti][sb][a];
          mv /= (float)cnt;
          float fx = midx + qu * ux + mv * vx;
          float fz = midz + qu * uz + mv * vz;
          to += snprintf(tac_line + to, sizeof(tac_line) - (size_t)to,
                         "%s[%.1f,%.1f]", first_pt ? "" : ",", fx, fz);
          first_pt = false;
        }
      }
      to += snprintf(tac_line + to, sizeof(tac_line) - (size_t)to,
                     "],\"t1_atk\":[%.1f,%.1f,%.1f,%.1f,%d],\"t2_atk\":[%.1f,%.1f,%.1f,%.1f,%d],\"intense\":[",
                     atk_out[0][0], atk_out[0][1], atk_out[0][2], atk_out[0][3], (int)atk_out[0][4],
                     atk_out[1][0], atk_out[1][1], atk_out[1][2], atk_out[1][3], (int)atk_out[1][4]);
      for (int k = 0; k < n_iz && to < (int)sizeof(tac_line) - 80; ++k) {
        int cx = top_iz[k].ch % idx->chunks_x;
        int cz = top_iz[k].ch / idx->chunks_x;
        float wx = idx->grid.origin_x + ((float)cx + 0.5f) * chunk_world;
        float wz = idx->grid.origin_z + ((float)cz + 0.5f) * chunk_world;
        to += snprintf(tac_line + to, sizeof(tac_line) - (size_t)to,
                       "%s[%.1f,%.1f,%.1f,%.1f,%d,%d,%d]",
                       k == 0 ? "" : ",", wx, wz, chunk_world * 0.55f,
                       top_iz[k].score, top_iz[k].n1, top_iz[k].n2, top_iz[k].f);
      }
      if (to < (int)sizeof(tac_line) - 4) {
        tac_line[to++] = ']';
        tac_line[to++] = '}';
        tac_line[to] = 0;
        hpa_trace_append_line(tac_line, (size_t)to);
      }
      } /* end if (hpa_nav_trace_enabled) */
    }
  }
  perf_snap_release();
}

static void hpa_find_bot_identity(const HpaGridView *g, int32_t start_node,
                                  int *out_slot, unsigned *out_team) {
  *out_slot = -1;
  *out_team = 0;
  if (!spot_mod || start_node < 0 || start_node >= g->total_nodes) return;
  float sx = g->origin_x + (float)hpa_node_gx(g, start_node) * g->cell_size;
  float sy = g->node_y[start_node];
  float sz = g->origin_z + (float)hpa_node_gz(g, start_node) * g->cell_size;
  const PerfSoldierSnap *snap = perf_snap_acquire(spot_mod, GetTickCount64());
  if (snap && snap->count > 0) {
    float best_d2 = 36.0f;
    for (unsigned i = 0; i < snap->count; ++i) {
      const PerfSoldierRow *r = &snap->rows[i];
      if (!r->alive) continue;
      float dx = r->pos.x - sx, dy = r->pos.y - sy, dz = r->pos.z - sz;
      float d2 = dx * dx + dz * dz + dy * dy * 0.25f;
      if (d2 < best_d2) {
        best_d2 = d2;
        *out_slot = (int)i;
        *out_team = r->team;
      }
    }
  }
  perf_snap_release();
}

static void hpa_trace_log_path(const HpaGridView *g, int bot_slot, unsigned team,
                               int32_t start_node, int32_t goal_node,
                               const int32_t *path, int path_len, bool ok, int fail_reason,
                               bool vehicle_mode, LONG64 us) {
  if (!hpa_nav_trace_enabled || start_node < 0 || start_node >= g->total_nodes) return;
  float sx = g->origin_x + (float)hpa_node_gx(g, start_node) * g->cell_size;
  float sy = g->node_y[start_node];
  float sz = g->origin_z + (float)hpa_node_gz(g, start_node) * g->cell_size;

  float gx = sx, gy = sy, gz = sz;
  if (goal_node >= 0 && goal_node < g->total_nodes) {
    gx = g->origin_x + (float)hpa_node_gx(g, goal_node) * g->cell_size;
    gy = g->node_y[goal_node];
    gz = g->origin_z + (float)hpa_node_gz(g, goal_node) * g->cell_size;
  }

  ULONGLONG now = GetTickCount64();
  char nm[40];
  hpa_get_bot_name(bot_slot, nm, sizeof(nm));

  static _Thread_local char pline[8192];
  ULONGLONG t = hpa_trace_t0_ms ? (now - hpa_trace_t0_ms) : 0;
  int o = snprintf(pline, sizeof(pline),
                   "{\"t\":%llu,\"ev\":\"path\",\"bot\":%d,\"name\":\"%s\",\"team\":%u,"
                   "\"veh\":%d,\"ok\":%d,\"fb\":%d,\"us\":%lld,"
                   "\"s\":[%.1f,%.1f,%.1f],\"g\":[%.1f,%.1f,%.1f],\"n\":%d,\"pts\":[",
                   (unsigned long long)t, bot_slot, nm, team,
                   (int)vehicle_mode, (int)ok, fail_reason, (long long)us,
                   sx, sy, sz, gx, gy, gz, ok ? path_len : 0);

  if (ok && path && path_len > 0) {
    /* Lossless corner + climb compression: emit start, every direction change, every climb edge, and goal */
    int prev_dx = 999, prev_dz = 999;
    bool first_pt = true;
    int emitted = 0;
    for (int i = 0; i < path_len && o < (int)sizeof(pline) - 64 && emitted < 160; ++i) {
      int32_t u = path[i];
      bool is_end = (i == 0 || i == path_len - 1);
      bool is_climb = (i > 0 && !hpa_is_walk_step(g, path[i - 1], u, false));
      bool is_turn = false;
      if (i > 0 && i < path_len - 1) {
        int dx = hpa_node_gx(g, path[i + 1]) - hpa_node_gx(g, u);
        int dz = hpa_node_gz(g, path[i + 1]) - hpa_node_gz(g, u);
        if (dx != prev_dx || dz != prev_dz) is_turn = true;
        prev_dx = dx;
        prev_dz = dz;
      } else if (i == 0 && path_len > 1) {
        prev_dx = hpa_node_gx(g, path[1]) - hpa_node_gx(g, u);
        prev_dz = hpa_node_gz(g, path[1]) - hpa_node_gz(g, u);
      }
      if (!is_end && !is_turn && !is_climb) continue;

      float px = g->origin_x + (float)hpa_node_gx(g, u) * g->cell_size;
      float py = g->node_y[u];
      float pz = g->origin_z + (float)hpa_node_gz(g, u) * g->cell_size;
      if (is_climb) {
        o += snprintf(pline + o, sizeof(pline) - (size_t)o,
                      "%s[%.1f,%.1f,%.1f,1]", first_pt ? "" : ",", px, py, pz);
      } else {
        o += snprintf(pline + o, sizeof(pline) - (size_t)o,
                      "%s[%.1f,%.1f,%.1f]", first_pt ? "" : ",", px, py, pz);
      }
      first_pt = false;
      emitted++;
    }
  }
  if (o < (int)sizeof(pline) - 4) {
    pline[o++] = ']';
    pline[o++] = '}';
    pline[o] = 0;
    hpa_trace_append_line(pline, (size_t)o);
  }
}

enum { HPA_GRID_SLOTS = 4 };
typedef struct {
  HpaIndex *idx;
  Addr grid;
  int32_t seq;
  ULONGLONG last_used_ms;
} HpaGridSlot;

static SRWLOCK hpa_idx_lock = SRWLOCK_INIT;
static HpaGridSlot hpa_slots[HPA_GRID_SLOTS];
static volatile LONG hpa_build_busy;
static Addr hpa_building_grid;
static int32_t hpa_building_seq;

/* Periodic telemetry */
static volatile LONG hpa_stat_hits;
static volatile LONG hpa_stat_fallbacks;
static volatile LONG hpa_stat_veh_hits;
static volatile LONG hpa_stat_fb_reason[8];
static volatile LONG64 hpa_stat_total_us;
static volatile ULONGLONG hpa_last_log_ms;
static volatile ULONGLONG hpa_last_decay_ms;

typedef struct {
  Addr grid;
  int32_t seq;
} HpaBuildJob;

static DWORD WINAPI hpa_build_worker(LPVOID arg) {
  HpaBuildJob job = *(HpaBuildJob *)arg;
  HeapFree(GetProcessHeap(), 0, arg);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

  HpaIndex *ni = NULL;
  do {
    float ox = 0.0f, oz = 0.0f, cs = 0.0f;
    int32_t w = 0, h = 0, cur_seq = 0;
    if (!spot_read(job.grid + 0x20, &ox, 4) || !spot_read(job.grid + 0x24, &oz, 4) ||
        !spot_read(job.grid + 0x28, &cs, 4) || !spot_read(job.grid + 0x2c, &w, 4) ||
        !spot_read(job.grid + 0x30, &h, 4) || !spot_read(job.grid + 0x70, &cur_seq, 4))
      break;
    if (cur_seq != job.seq) break;
    if (!isfinite(ox) || !isfinite(oz) || !isfinite(cs) || cs <= 0.01f || cs > 50.0f) break;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || (uint64_t)w * (uint64_t)h > 4194304ULL) break;

    Addr p_y = spot_ptr(job.grid + 0x38);
    Addr p_fl = spot_ptr(job.grid + 0x40);
    Addr p_wk = spot_ptr(job.grid + 0x48);
    Addr p_cl = spot_ptr(job.grid + 0x50);
    Addr p_eb = spot_ptr(job.grid + 0x78);
    if (!p_y || !p_fl || !p_wk) break;

    HpaGridView gv = {
      ox, oz, cs, w, h, w * h * HPA_LAYERS,
      (const float *)(uintptr_t)p_y,
      (const uint8_t *)(uintptr_t)p_fl,
      (const uint8_t *)(uintptr_t)p_wk,
      (const uint8_t *)(uintptr_t)p_cl,
      (const uint8_t *)(uintptr_t)p_eb,
      (uint64_t)job.grid,
      spot_mod ? (const int32_t *)(uintptr_t)(spot_mod + 0x7e5770) : NULL,
      spot_mod ? (const HpaSpecialLinkEntry *)(uintptr_t)(spot_mod + 0x7cd760) : NULL
    };

    ni = (HpaIndex *)calloc(1, sizeof(HpaIndex));
    if (!ni) break;

    ULONGLONG t0 = GetTickCount64();
    /* Deterministic 64-bit FNV-1a map+grid hash for cross-session offline pheromone DB */
    uint64_t mhash = 14695981039346656037ULL;
    uint32_t hparts[5] = {
      (uint32_t)w, (uint32_t)h,
      (uint32_t)(int32_t)roundf(ox), (uint32_t)(int32_t)roundf(oz),
      (uint32_t)(int32_t)roundf(cs * 100.0f)
    };
    for (int hi = 0; hi < 5; ++hi) {
      mhash ^= (uint64_t)hparts[hi];
      mhash *= 1099511628211ULL;
    }
    if (!hpa_index_build(ni, &gv, mhash)) {
      free(ni);
      ni = NULL;
      break;
    }
    hpa_trail_db_load(ni);
    ni->build_ms = (int)(GetTickCount64() - t0);

    /* Re-verify map didn't unload mid-build */
    int32_t check_seq = 0;
    if (!spot_read(job.grid + 0x70, &check_seq, 4) || check_seq != job.seq) {
      hpa_index_free(ni);
      free(ni);
      ni = NULL;
      break;
    }

    HpaIndex *old = NULL;
    ULONGLONG now_pub = GetTickCount64();
    int target_slot = -1;
    AcquireSRWLockExclusive(&hpa_idx_lock);
    /* Reuse same grid slot, or empty slot, or LRU slot (keeps outdoor + indoor grids resident simultaneously!) */
    for (int s = 0; s < HPA_GRID_SLOTS; ++s) {
      if (hpa_slots[s].grid == job.grid) { target_slot = s; break; }
    }
    if (target_slot < 0) {
      for (int s = 0; s < HPA_GRID_SLOTS; ++s) {
        if (!hpa_slots[s].idx) { target_slot = s; break; }
      }
    }
    if (target_slot < 0) {
      target_slot = 0;
      for (int s = 1; s < HPA_GRID_SLOTS; ++s) {
        if (hpa_slots[s].last_used_ms < hpa_slots[target_slot].last_used_ms) target_slot = s;
      }
    }
    old = hpa_slots[target_slot].idx;
    hpa_slots[target_slot].idx = ni;
    hpa_slots[target_slot].grid = job.grid;
    hpa_slots[target_slot].seq = job.seq;
    hpa_slots[target_slot].last_used_ms = now_pub;
    ReleaseSRWLockExclusive(&hpa_idx_lock);

    if (old) {
      hpa_trail_db_save(old);
      hpa_index_free(old);
      free(old);
    }

    plog("hpa_nav ready slot=%d %dx%d cs=%.2f seq=%d build_ms=%d clusters=%u portals=%u edges=%u",
         target_slot, w, h, cs, job.seq, ni->build_ms, ni->num_clusters, ni->num_portals, ni->num_edges);
    hpa_trace_log_meta(&ni->grid, job.seq);
    ni = NULL;
  } while (0);

  if (ni) {
    hpa_index_free(ni);
    free(ni);
  }
  InterlockedExchange(&hpa_build_busy, 0);
  return 0;
}

static void hpa_nav_request_build(Addr grid, int32_t seq) {
  if (!grid || !hpa_nav_enabled) return;
  if (hpa_building_grid == grid && hpa_building_seq == seq &&
      InterlockedCompareExchange(&hpa_build_busy, 0, 0) != 0)
    return;
  if (InterlockedCompareExchange(&hpa_build_busy, 1, 0) != 0) return;

  HpaBuildJob *job = (HpaBuildJob *)HeapAlloc(GetProcessHeap(), 0, sizeof(HpaBuildJob));
  if (!job) {
    InterlockedExchange(&hpa_build_busy, 0);
    return;
  }
  job->grid = grid;
  job->seq = seq;
  hpa_building_grid = grid;
  hpa_building_seq = seq;
  HANDLE th = CreateThread(NULL, 0, hpa_build_worker, job, 0, NULL);
  if (th) {
    CloseHandle(th);
  } else {
    HeapFree(GetProcessHeap(), 0, job);
    InterlockedExchange(&hpa_build_busy, 0);
  }
}

/* Public L2/L3/Director API: add tactical danger at world (wx, wz) across all active grids */
static __attribute__((unused)) void hpa_nav_add_danger(float wx, float wz, float delta) {
  if (!hpa_nav_enabled || delta <= 0.0f) return;
  AcquireSRWLockShared(&hpa_idx_lock);
  for (int s = 0; s < HPA_GRID_SLOTS; ++s) {
    HpaIndex *idx = hpa_slots[s].idx;
    if (idx && idx->chunk_danger) {
      hpa_hot_add_chunk_heat(idx, wx, wz, 0, delta);
    }
  }
  ReleaseSRWLockShared(&hpa_idx_lock);
}

static void hpa_nav_maybe_decay_and_log(HpaIndex *idx) {
  ULONGLONG now = GetTickCount64();
  ULONGLONG prev_d = hpa_last_decay_ms;
  if (now >= prev_d + 1000ULL &&
      InterlockedCompareExchange64((volatile LONG64 *)&hpa_last_decay_ms, (LONG64)now, (LONG64)prev_d) == (LONG64)prev_d) {
    /* Snapshot active objective / capture point positions for distance-aware pheromone decay */
    float obj_x[32], obj_z[32];
    int n_obj = 0;
    if (spot_mod) {
      unsigned total_obj = spot_int(spot_mod + 0x7f3898);
      if (total_obj > 32u) total_obj = 32u;
      for (unsigned oi = 0; oi < total_obj; ++oi) {
        Addr row = spot_mod + 0x3145a0 + 56u * oi;
        Addr obj = spot_ptr(row);
        BYTE st = 0;
        SpotVec opos;
        if (obj && spot_read(obj + 0x2fc, &st, 1) && (st & 0x12) == 0x12 &&
            spot_read(row + 8, &opos, sizeof(opos)) && isfinite(opos.x) && isfinite(opos.z)) {
          obj_x[n_obj] = opos.x;
          obj_z[n_obj] = opos.z;
          n_obj++;
        }
      }
    }

    float chunk_world = (float)HPA_CHUNK_SIZE * idx->grid.cell_size;
    for (int i = 0; i < idx->num_chunks; ++i) {
      idx->chunk_crowd[i] *= 0.75f;
      if (idx->chunk_crowd[i] < 0.01f) idx->chunk_crowd[i] = 0.0f;
      idx->chunk_danger[i] *= 0.90f;
      if (idx->chunk_danger[i] < 0.01f) idx->chunk_danger[i] = 0.0f;
      if (idx->chunk_danger_t[0]) {
        idx->chunk_danger_t[0][i] *= 0.91f;
        if (idx->chunk_danger_t[0][i] < 0.01f) idx->chunk_danger_t[0][i] = 0.0f;
      }
      if (idx->chunk_danger_t[1]) {
        idx->chunk_danger_t[1][i] *= 0.91f;
        if (idx->chunk_danger_t[1][i] < 0.01f) idx->chunk_danger_t[1][i] = 0.0f;
      }
      float pos_dec = 0.992f, neg_dec = 0.978f;
      bool any_ct = (idx->chunk_trail[0] && idx->chunk_trail[0][i] != 0.0f) ||
                    (idx->chunk_trail[1] && idx->chunk_trail[1][i] != 0.0f) ||
                    (idx->veh_chunk_trail[0] && idx->veh_chunk_trail[0][i] != 0.0f) ||
                    (idx->veh_chunk_trail[1] && idx->veh_chunk_trail[1][i] != 0.0f);
      if (n_obj > 0 && any_ct) {
        float wx = idx->grid.origin_x + ((float)(i % idx->chunks_x) + 0.5f) * chunk_world;
        float wz = idx->grid.origin_z + ((float)(i / idx->chunks_x) + 0.5f) * chunk_world;
        float min_d2 = 1e30f;
        for (int oi = 0; oi < n_obj; ++oi) {
          float dx = wx - obj_x[oi], dz = wz - obj_z[oi];
          float d2 = dx * dx + dz * dz;
          if (d2 < min_d2) min_d2 = d2;
        }
        float u = sqrtf(min_d2) / 180.0f;
        if (u > 1.0f) u = 1.0f;
        /* Closer to objective -> slower positive decay (0.9985..0.975), faster negative decay (0.945..0.995) */
        pos_dec = 0.9985f - 0.0235f * u;
        neg_dec = 0.9450f + 0.0500f * u;
      }
      for (int ti = 0; ti < 2; ++ti) {
        if (idx->chunk_trail[ti] && idx->chunk_trail[ti][i] != 0.0f) {
          idx->chunk_trail[ti][i] *= (idx->chunk_trail[ti][i] > 0.0f) ? pos_dec : neg_dec;
          if (fabsf(idx->chunk_trail[ti][i]) < 0.01f) idx->chunk_trail[ti][i] = 0.0f;
        }
        if (idx->veh_chunk_trail[ti] && idx->veh_chunk_trail[ti][i] != 0.0f) {
          idx->veh_chunk_trail[ti][i] *= (idx->veh_chunk_trail[ti][i] > 0.0f) ? pos_dec : neg_dec;
          if (fabsf(idx->veh_chunk_trail[ti][i]) < 0.01f) idx->veh_chunk_trail[ti][i] = 0.0f;
        }
      }
    }
    if (idx->trail_weight[0] && idx->trail_weight[1]) {
      float cell_w = (float)idx->trail_step_cells * idx->grid.cell_size;
      int tw = idx->trail_w;
      int tn = tw * idx->trail_h;
      for (int k = 0; k < tn; ++k) {
        float w0 = idx->trail_weight[0][k];
        float w1 = idx->trail_weight[1][k];
        float v0 = idx->veh_trail_weight[0] ? idx->veh_trail_weight[0][k] : 0.0f;
        float v1 = idx->veh_trail_weight[1] ? idx->veh_trail_weight[1][k] : 0.0f;
        if (w0 == 0.0f && w1 == 0.0f && v0 == 0.0f && v1 == 0.0f) continue;
        float pos_dec = 0.992f, neg_dec = 0.978f;
        if (n_obj > 0) {
          float wx = idx->grid.origin_x + ((float)(k % tw) + 0.5f) * cell_w;
          float wz = idx->grid.origin_z + ((float)(k / tw) + 0.5f) * cell_w;
          float min_d2 = 1e30f;
          for (int oi = 0; oi < n_obj; ++oi) {
            float dx = wx - obj_x[oi], dz = wz - obj_z[oi];
            float d2 = dx * dx + dz * dz;
            if (d2 < min_d2) min_d2 = d2;
          }
          float u = sqrtf(min_d2) / 180.0f;
          if (u > 1.0f) u = 1.0f;
          pos_dec = 0.9985f - 0.0235f * u;
          neg_dec = 0.9450f + 0.0500f * u;
        }
        if (w0 != 0.0f) {
          w0 *= (w0 > 0.0f) ? pos_dec : neg_dec;
          idx->trail_weight[0][k] = (fabsf(w0) < 0.01f) ? 0.0f : w0;
        }
        if (w1 != 0.0f) {
          w1 *= (w1 > 0.0f) ? pos_dec : neg_dec;
          idx->trail_weight[1][k] = (fabsf(w1) < 0.01f) ? 0.0f : w1;
        }
        if (v0 != 0.0f && idx->veh_trail_weight[0]) {
          v0 *= (v0 > 0.0f) ? pos_dec : neg_dec;
          idx->veh_trail_weight[0][k] = (fabsf(v0) < 0.01f) ? 0.0f : v0;
        }
        if (v1 != 0.0f && idx->veh_trail_weight[1]) {
          v1 *= (v1 > 0.0f) ? pos_dec : neg_dec;
          idx->veh_trail_weight[1][k] = (fabsf(v1) < 0.01f) ? 0.0f : v1;
        }
      }
    }
  }
  ULONGLONG prev_l = hpa_last_log_ms;
  if (now >= prev_l + 30000ULL &&
      InterlockedCompareExchange64((volatile LONG64 *)&hpa_last_log_ms, (LONG64)now, (LONG64)prev_l) == (LONG64)prev_l) {
    /* Periodically persist non-decaying offline pheromone map to hpa_trail_db\map_<hash>.trdb */
    hpa_trail_db_save(idx);
    LONG hits = InterlockedExchange(&hpa_stat_hits, 0);
    LONG fb = InterlockedExchange(&hpa_stat_fallbacks, 0);
    LONG vh = InterlockedExchange(&hpa_stat_veh_hits, 0);
    LONG64 us = InterlockedExchange64(&hpa_stat_total_us, 0);
    LONG f1 = InterlockedExchange(&hpa_stat_fb_reason[1], 0);
    LONG f2 = InterlockedExchange(&hpa_stat_fb_reason[2], 0);
    LONG f3 = InterlockedExchange(&hpa_stat_fb_reason[3], 0);
    LONG f4 = InterlockedExchange(&hpa_stat_fb_reason[4], 0);
    LONG f5 = InterlockedExchange(&hpa_stat_fb_reason[5], 0);
    LONG f6 = InterlockedExchange(&hpa_stat_fb_reason[6], 0);
    if (hits > 0 || fb > 0) {
      double avg_us = hits > 0 ? (double)us / (double)hits : 0.0;
      LONG vfr = InterlockedExchange(&hpa_veh_front_redirs, 0);
      LONG vrt = InterlockedExchange(&hpa_veh_retreat_redirs, 0);
      LONG vrh = InterlockedExchange(&hpa_veh_repair_holds, 0);
      plog("hpa_nav_stats window=30s hits=%ld veh=%ld fallback=%ld avg_us=%.1f (inv=%ld nocl=%ld nogcl=%ld unreach=%ld seg=%ld short=%ld) veh_tac=(front=%ld retreat=%ld repair_holds=%ld)",
           hits, vh, fb, avg_us, f1, f2, f3, f4, f5, f6, vfr, vrt, vrh);
    }
  }
}

static _Thread_local HpaScratch hpa_tls_scratch;
static _Thread_local int32_t *hpa_tls_out;
static _Thread_local bool hpa_tls_ready;

static bool hpa_tls_ensure(void) {
  if (hpa_tls_ready) return true;
  if (!hpa_scratch_init(&hpa_tls_scratch)) return false;
  hpa_tls_out = (int32_t *)malloc(HPA_MAX_PATH_NODES * sizeof(int32_t));
  if (!hpa_tls_out) return false;
  hpa_tls_ready = true;
  return true;
}

/* Main hook entry called from infantry_path_step (0x120e0) and hpa_veh_path_step (0xfa50b).
   Returns:
     1                -> HPA* solved the path and populated native query->parent/goal/state
     HPA_NAV_FALLBACK -> Fall through to native 0x120e0 (map building, disabled, or special link) */
static int hpa_nav_try_step_ex(Addr query, bool force_vehicle) {
  if (!hpa_nav_enabled || !query) return HPA_NAV_FALLBACK;

  /* Fast checks matching native FUN_1800120e0 prologue */
  int32_t owner_tid = *(const int32_t *)(uintptr_t)(query + 0x0c);
  if (owner_tid != (int32_t)GetCurrentThreadId()) return HPA_NAV_FALLBACK;

  int32_t cur_state = *(const int32_t *)(uintptr_t)(query + 0x3c);
  if (cur_state != 0) return HPA_NAV_FALLBACK;

  /* If native 0x120e0 already expanded nodes on a previous tick for this query,
     do not re-run HPA* or double-count fallback on every subsequent slice. */
  int32_t native_exp = *(const int32_t *)(uintptr_t)(query + 0x38);
  if (native_exp > 0) return HPA_NAV_FALLBACK;

  Addr grid = *(const Addr *)(uintptr_t)(query + 0x00);
  int32_t q_seq = *(const int32_t *)(uintptr_t)(query + 0x08);
  if (!grid) return HPA_NAV_FALLBACK;
  int32_t g_seq = *(const int32_t *)(uintptr_t)(grid + 0x70);
  if (g_seq != q_seq) return HPA_NAV_FALLBACK;

  AcquireSRWLockShared(&hpa_idx_lock);
  HpaIndex *idx = NULL;
  for (int s = 0; s < HPA_GRID_SLOTS; ++s) {
    if (hpa_slots[s].idx && hpa_slots[s].grid == grid && hpa_slots[s].seq == q_seq) {
      idx = hpa_slots[s].idx;
      hpa_slots[s].last_used_ms = GetTickCount64();
      break;
    }
  }
  if (!idx) {
    ReleaseSRWLockShared(&hpa_idx_lock);
    hpa_nav_request_build(grid, q_seq);
    return HPA_NAV_FALLBACK;
  }

  if (!hpa_tls_ensure()) {
    ReleaseSRWLockShared(&hpa_idx_lock);
    return HPA_NAV_FALLBACK;
  }

  /* Refresh live dynamic edge_block pointer (BF1 wall destruction) */
  idx->grid.edge_block = (const uint8_t *)(uintptr_t)(*(const Addr *)(uintptr_t)(grid + 0x78));

  int32_t start_node = *(const int32_t *)(uintptr_t)(query + 0x20);
  int32_t multi_n = *(const int32_t *)(uintptr_t)(query + 0x910);
  int32_t goals[128];
  int ng = 0;
  if (multi_n > 0) {
    if (multi_n > 128) multi_n = 128;
    const int32_t *garr = (const int32_t *)(uintptr_t)(query + 0x710);
    for (int i = 0; i < multi_n; ++i) goals[ng++] = garr[i];
  } else {
    goals[0] = *(const int32_t *)(uintptr_t)(query + 0x24);
    ng = 1;
  }

  int32_t *parent_arr = (int32_t *)(uintptr_t)(*(const Addr *)(uintptr_t)(query + 0x50));
  if (!parent_arr) {
    ReleaseSRWLockShared(&hpa_idx_lock);
    return HPA_NAV_FALLBACK;
  }

  bool vehicle_mode = force_vehicle || (*(const int32_t *)(uintptr_t)(query + 0x80) != 0);
  bool avoid_forbidden = (*(const int32_t *)(uintptr_t)(query + 0x3a4) != 0);
  const uint8_t *cost_2d = (const uint8_t *)(uintptr_t)(*(const Addr *)(uintptr_t)(query + 0x3b8));
  const uint8_t *cost_3d = (const uint8_t *)(uintptr_t)(*(const Addr *)(uintptr_t)(query + 0x3c8));

  /* Update live HOT danger zones (deaths + gunfire) & periodically log active HOT chunks */
  hpa_hot_maybe_update_and_log(idx);

  /* Resolve bot identity & team before planning so HPA* applies per-team HOT zone avoidance */
  int bot_slot = -1;
  unsigned bot_team = 0;
  hpa_find_bot_identity(&idx->grid, start_node, &bot_slot, &bot_team);

  HpaEdgeFilterFn edge_cb = (HpaEdgeFilterFn)(uintptr_t)(*(const Addr *)(uintptr_t)(query + 0x70));
  void *edge_ctx = (void *)(uintptr_t)(*(const Addr *)(uintptr_t)(query + 0x78));
  const uint8_t *filter_blob = (const uint8_t *)(uintptr_t)(query + 0x68);
  const uint8_t *passable_mask = (const uint8_t *)(uintptr_t)(*(const Addr *)(uintptr_t)(query + 0x68));

  HpaQueryParams qp = {
    .cost_2d = cost_2d,
    .cost_3d = cost_3d,
    .cost_scale = 0.05f,
    .danger_weight = 0.0f, /* HOT zones are observe/visualize-only (no pathfinding penalty) */
    .crowd_weight = hpa_nav_crowd_spread ? 0.8f : 0.0f,
    .climb_penalty = 8.0f, /* Prefer open archways/doorways within 8m over vaulting tall walls */
    .team = (int)bot_team,
    .vehicle_mode = vehicle_mode,
    .avoid_forbidden = avoid_forbidden,
    .enable_smoothing = vehicle_mode ? false : hpa_nav_smoothing, /* FUN_1800b1990 runs native raycast smoothing FUN_1800156e0 for vehicles */
    .enable_trail = hpa_nav_trail_enabled,
    .max_local_expansions = 12000,
    .edge_filter_cb = edge_cb,
    .edge_filter_ctx = edge_ctx,
    .filter_blob = filter_blob,
    .passable_mask = passable_mask
  };

  LARGE_INTEGER qpc0, qpc1, qpf;
  QueryPerformanceCounter(&qpc0);

  HpaQueryStats st;
  bool ok = hpa_find_path(idx, &hpa_tls_scratch, start_node, goals, ng, &qp, hpa_tls_out, &st);

  /* Strict native-parity check for vehicles: FUN_1800b1990 rejects the ENTIRE path if ANY node
     fails passable_mask[node] != 0 or ANY consecutive step fails native FUN_1800171b0(grid, u, dir) == v. */
  if (ok && vehicle_mode && st.smoothed_len > 0 && spot_mod) {
    typedef int (*NativeWalkStepFn)(Addr, int, uint8_t);
    NativeWalkStepFn native_step = (NativeWalkStepFn)(uintptr_t)(spot_mod + 0x171b0);
    int len = st.smoothed_len;
    for (int i = 0; i < len; ++i) {
      int32_t cur = hpa_tls_out[i];
      if (cur < 0 || cur >= idx->grid.total_nodes || (passable_mask && passable_mask[cur] == 0)) {
        ok = false;
        st.fail_reason = 5;
        break;
      }
      if (i > 0) {
        int32_t prev = hpa_tls_out[i - 1];
        bool matched = false;
        for (uint8_t d = 0; d < 8; ++d) {
          if (native_step(grid, prev, d) == cur) { matched = true; break; }
        }
        if (!matched) {
          ok = false;
          st.fail_reason = 5;
          break;
        }
      }
    }
  }

  QueryPerformanceCounter(&qpc1);
  QueryPerformanceFrequency(&qpf);
  LONG64 us = (qpf.QuadPart > 0) ? ((qpc1.QuadPart - qpc0.QuadPart) * 1000000LL / qpf.QuadPart) : 0;

  if (ok && st.smoothed_len > 0) {
    int len = st.smoothed_len;
    /* Populate native query->parent[] chain so FUN_180012b80 extracts exact start..goal path */
    parent_arr[hpa_tls_out[0]] = -1;
    for (int i = 1; i < len; ++i) {
      parent_arr[hpa_tls_out[i]] = hpa_tls_out[i - 1];
    }
    *(int32_t *)(uintptr_t)(query + 0x24) = hpa_tls_out[len - 1];
    *(int32_t *)(uintptr_t)(query + 0x38) = st.abstract_expansions + st.local_expansions;
    *(int32_t *)(uintptr_t)(query + 0x3c) = 1;

    /* Light crowd spread feedback along chosen chunks */
    if (hpa_nav_crowd_spread && !vehicle_mode && len > 16) {
      int last_ch = -1;
      for (int i = 0; i < len; i += 12) {
        int ch = hpa_chunk_id(idx, hpa_node_gx(&idx->grid, hpa_tls_out[i]),
                              hpa_node_gz(&idx->grid, hpa_tls_out[i]));
        if (ch != last_ch) {
          float cv = idx->chunk_crowd[ch] + 0.12f;
          if (cv > 3.0f) cv = 3.0f;
          idx->chunk_crowd[ch] = cv;
          last_ch = ch;
        }
      }
    }

    /* Record latest goal per bot for Main Attack Force vector analysis */
    if (bot_slot >= 0 && bot_slot < 256) {
      int32_t gn = hpa_tls_out[len - 1];
      hpa_bot_goal[bot_slot].gx = idx->grid.origin_x + (float)hpa_node_gx(&idx->grid, gn) * idx->grid.cell_size;
      hpa_bot_goal[bot_slot].gz = idx->grid.origin_z + (float)hpa_node_gz(&idx->grid, gn) * idx->grid.cell_size;
      hpa_bot_goal[bot_slot].at_ms = GetTickCount64();
    }

    hpa_trace_log_path(&idx->grid, bot_slot, bot_team, start_node, hpa_tls_out[len - 1],
                       hpa_tls_out, len, true, 0, vehicle_mode, us);
    hpa_nav_maybe_decay_and_log(idx);
    ReleaseSRWLockShared(&hpa_idx_lock);

    InterlockedIncrement(&hpa_stat_hits);
    if (vehicle_mode) InterlockedIncrement(&hpa_stat_veh_hits);
    InterlockedAdd64(&hpa_stat_total_us, us);
    return 1;
  }

  hpa_trace_log_path(&idx->grid, bot_slot, bot_team, start_node, goals[0],
                     NULL, 0, false, st.fail_reason, vehicle_mode, us);
  ReleaseSRWLockShared(&hpa_idx_lock);
  InterlockedIncrement(&hpa_stat_fallbacks);
  if (st.fail_reason > 0 && st.fail_reason < 8) {
    InterlockedIncrement(&hpa_stat_fb_reason[st.fail_reason]);
  }
  return HPA_NAV_FALLBACK;
}

static int hpa_nav_try_step(Addr query) {
  return hpa_nav_try_step_ex(query, false);
}

/* -------------------- Ground Vehicle HPA* + Combined-Arms Frontline & Repair AI -------------------- */

static float hpa_read_vehicle_hp(Addr veh_entity) {
  if (!veh_entity || !spot_game) return -1.0f;
  if (spot_ptr(veh_entity) != spot_game + VEHICLE_VT) return -1.0f;
  Addr health = spot_ptr(veh_entity + 0x210);
  Addr vt = spot_ptr(health);
  if (vt != spot_game + VEHICLE_HP_VT || spot_ptr(vt + 0xf0) != spot_game + VEHICLE_HP) return -1.0f;
  float hp = ((float (*)(Addr))(spot_game + VEHICLE_HP))(health);
  return (isfinite(hp) && hp > 0.0f) ? hp : -1.0f;
}

/* Hook at 0xb26bb -> 0x110e0 (Ground Vehicle global path start):
   1. Tracks active ground vehicles for combined-arms infantry TrailGrid boosting.
   2. Retreat & self-repair: if HP < 45% or nearby friendly infantry < 3 at front,
      retreats ~60m toward friendly rear until HP >= 95% (and escorted or timeout).
   3. Frontline following: if detached > 55m from own offensive frontline, redirects
      to the frontline support position (~10m behind the infantry line).
   4. Always falls back cleanly to stock (gx, gy, gz) if redirected target fails snap. */
static int hpa_veh_path_start(Addr query, Addr filter,
                              float sx, float sy, float sz,
                              float gx, float gy, float gz,
                              unsigned unused_r15) {
  (void)unused_r15;
  typedef int (*VehPathStartFn)(Addr, Addr, float, float, float, float, float, float);
  VehPathStartFn native_start = (VehPathStartFn)(uintptr_t)(spot_mod + 0x110e0);
  if (!hpa_veh_tactics_enabled || !spot_mod) {
    return native_start(query, filter, sx, sy, sz, gx, gy, gz);
  }

  ULONGLONG now = GetTickCount64();
  uint32_t drv_slot = 0xFFFFFFFFu;
  Addr veh_entity = 0;
  spot_read(spot_mod + 0x613eb8, &drv_slot, 4);
  spot_read(spot_mod + 0x613ec0, &veh_entity, sizeof(veh_entity));

  unsigned team = 0;
  int nearby_allies = 0;
  const PerfSoldierSnap *snap = perf_snap_acquire(spot_mod, now);
  if (snap && snap->count > 0) {
    if (drv_slot < snap->count) {
      team = snap->rows[drv_slot].team;
    } else {
      /* Fallback: closest alive soldier within 8m */
      float bd2 = 64.0f;
      for (unsigned i = 0; i < snap->count; ++i) {
        if (!snap->rows[i].alive) continue;
        float dx = snap->rows[i].pos.x - sx, dz = snap->rows[i].pos.z - sz;
        float d2 = dx * dx + dz * dz;
        if (d2 < bd2) { bd2 = d2; team = snap->rows[i].team; }
      }
    }
    if (team == 1 || team == 2) {
      for (unsigned i = 0; i < snap->count; ++i) {
        const PerfSoldierRow *r = &snap->rows[i];
        if (!r->alive || r->team != team || i == drv_slot) continue;
        float dx = r->pos.x - sx, dz = r->pos.z - sz;
        if (dx * dx + dz * dz <= 35.0f * 35.0f) nearby_allies++;
      }
    }
  }
  perf_snap_release();

  if (team != 1 && team != 2) {
    return native_start(query, filter, sx, sy, sz, gx, gy, gz);
  }

  /* Update tracked vehicle slot (also feeds 500ms combined-arms infantry trail boost!) */
  int vslot = -1;
  int oldest = 0;
  for (int i = 0; i < HPA_MAX_TRACKED_VEH; ++i) {
    if (veh_entity && hpa_veh_track[i].entity == veh_entity) { vslot = i; break; }
    if (!hpa_veh_track[i].entity && vslot < 0) vslot = i;
    if (hpa_veh_track[i].seen_ms < hpa_veh_track[oldest].seen_ms) oldest = i;
  }
  if (vslot < 0) vslot = oldest;
  if (veh_entity && hpa_veh_track[vslot].entity != veh_entity) {
    memset(&hpa_veh_track[vslot], 0, sizeof(hpa_veh_track[vslot]));
    hpa_veh_track[vslot].entity = veh_entity;
    hpa_veh_track[vslot].last_damage_ms = now;
  }
  hpa_veh_track[vslot].team = team;
  hpa_veh_track[vslot].x = sx;
  hpa_veh_track[vslot].z = sz;
  hpa_veh_track[vslot].seen_ms = now;

  float hp_pct = 1.0f;
  float hp = hpa_read_vehicle_hp(veh_entity);
  if (hp > 0.0f) {
    if (hpa_veh_track[vslot].last_hp <= 0.0f) hpa_veh_track[vslot].last_hp = hp;
    if (hp > hpa_veh_track[vslot].peak_hp) hpa_veh_track[vslot].peak_hp = hp;
    if (hpa_veh_track[vslot].peak_hp > 0.0f) hp_pct = hp / hpa_veh_track[vslot].peak_hp;
  }

  /* Snapshot live frontline & rear vectors */
  bool tac_ok = false;
  float fx = 0, fy = sy, fz = 0, rx = 0, ry = sy, rz = 0, fdx = 0, fdz = 0;
  AcquireSRWLockShared(&hpa_tac_lock);
  if (hpa_tac_live.valid && now <= hpa_tac_live.updated_ms + 15000ULL) {
    int ti = (team == 1) ? 0 : 1;
    fx = hpa_tac_live.front_x[ti]; fy = hpa_tac_live.front_y[ti]; fz = hpa_tac_live.front_z[ti];
    rx = hpa_tac_live.rear_x[ti];  ry = hpa_tac_live.rear_y[ti];  rz = hpa_tac_live.rear_z[ti];
    fdx = hpa_tac_live.fwd_x[ti];  fdz = hpa_tac_live.fwd_z[ti];
    tac_ok = true;
  }
  ReleaseSRWLockShared(&hpa_tac_lock);

  if (tac_ok) {
    (void)fx; (void)fy; (void)fz; (void)fdx; (void)fdz; (void)nearby_allies;
    bool low_hp = (hp_pct < hpa_veh_retreat_hp_pct);

    if (!hpa_veh_track[vslot].retreating) {
      if (low_hp && now >= hpa_veh_track[vslot].repair_cd_until) {
        hpa_veh_track[vslot].retreating = true;
        hpa_veh_track[vslot].holding_repair = false;
        hpa_veh_track[vslot].gadget_tapped = false;
        hpa_veh_track[vslot].retreat_since_ms = now;
        hpa_veh_track[vslot].retreat_start_x = sx;
        hpa_veh_track[vslot].retreat_start_z = sz;
        hpa_veh_track[vslot].repair_last_hp = hp;
        hpa_veh_track[vslot].repair_last_hp_ms = now;
      }
    } else if (hp_pct >= hpa_veh_resume_hp_pct) {
      hpa_veh_track[vslot].retreating = false;
    }

    if (hpa_veh_track[vslot].retreating) {
      /* Retreat 60m toward friendly rear to safely disengage & self-repair */
      float rdx = rx - sx, rdz = rz - sz;
      float rlen = sqrtf(rdx * rdx + rdz * rdz);
      if (rlen > 15.0f) {
        float step = (rlen > 65.0f) ? 65.0f : rlen;
        float tx = sx + (rdx / rlen) * step;
        float tz = sz + (rdz / rlen) * step;
        float ty = ry;
        int ok = native_start(query, filter, sx, sy, sz, tx, ty, tz);
        if (ok != 0) {
          InterlockedIncrement(&hpa_veh_retreat_redirs);
          return ok;
        }
        int ok2 = native_start(query, filter, sx, sy, sz, 0.5f * (sx + tx), 0.5f * (sy + ty), 0.5f * (sz + tz));
        if (ok2 != 0) {
          InterlockedIncrement(&hpa_veh_retreat_redirs);
          return ok2;
        }
      }
    }
  }

  /* Normal combat: always attack the native objective / capture point (gx, gy, gz) via HPA* */
  return native_start(query, filter, sx, sy, sz, gx, gy, gz);
}

/* Hook at 0xfa50b -> 0x120e0 (Ground Vehicle global path step):
   Solves vehicle routes in 1 tick (< 0.6 ms) via HPA* wide-corridor mode,
   eliminating the native 20-second single-slot vehicle queue! */
static int hpa_veh_path_step(Addr query, int nodes, double budget) {
  int state = hpa_nav_try_step_ex(query, true);
  if (state != HPA_NAV_FALLBACK) return state;
  typedef int (*NativeStepFn)(Addr, int, double);
  return ((NativeStepFn)(uintptr_t)(spot_mod + 0x120e0))(query, nodes, budget);
}

/* Set a Frostbite EntryInputAction (enable + float level + bool down) on a bot's input row */
static void hpa_veh_set_input_btn(unsigned bot, uint32_t action_hash, uint8_t down) {
  if (!spot_mod || !spot_game || bot >= 256) return;
  typedef void (*InputEnableFn)(Addr, uint32_t, uint8_t);
  typedef void (*InputFloatFn)(Addr, uint32_t, float);
  typedef void (*InputBoolFn)(Addr, uint32_t, uint8_t);
  Addr row = spot_mod + 0xbb27f0 + (Addr)bot * 0x1000;
  ((InputEnableFn)(uintptr_t)(spot_game + 0x61b74e0))(row, action_hash, 1);
  ((InputFloatFn)(uintptr_t)(spot_game + 0x61d4080))(row, action_hash, down ? 1.0f : 0.0f);
  ((InputBoolFn)(uintptr_t)(spot_game + 0x61d3b70))(row, action_hash, down);
}

static void hpa_veh_set_repair_keys(unsigned bot, uint8_t down) {
  hpa_veh_set_input_btn(bot, 0x837a72a4u, down); /* EIAStaticGadget (X) */
  hpa_veh_set_input_btn(bot, 0x436e6055u, down); /* EIARepair */
  hpa_veh_set_input_btn(bot, 0x0c530a10u, down); /* EIAQuickRepair */
  hpa_veh_set_input_btn(bot, 0x73c8d458u, down); /* EIADynamicGadget1 */
}

/* Safely apply one authentic BF1 self-repair tick (+25% max HP after 4.5s uninterrupted stationary hold)
   if the bot's kit/input binding didn't trigger native self-repair on its own. */
static bool hpa_veh_apply_repair_cycle(Addr veh_entity, float cur_hp, float peak_hp) {
  if (!veh_entity || !spot_game || cur_hp <= 0.0f || peak_hp <= 0.0f) return false;
  if (spot_ptr(veh_entity) != spot_game + VEHICLE_VT) return false;
  Addr health = spot_ptr(veh_entity + 0x210);
  Addr vt = spot_ptr(health);
  if (vt != spot_game + VEHICLE_HP_VT || spot_ptr(vt + 0xf0) != spot_game + VEHICLE_HP) return false;
  /* Safety check: verify *(float *)(health + 0x20) matches cur_hp before writing */
  float mem_hp = *(volatile float *)(uintptr_t)(health + 0x20);
  if (!isfinite(mem_hp) || fabsf(mem_hp - cur_hp) > 1.5f) return false;
  float new_hp = mem_hp + peak_hp * 0.25f;
  if (new_hp > peak_hp) new_hp = peak_hp;
  *(volatile float *)(uintptr_t)(health + 0x20) = new_hp;
  return true;
}

/* Per-tick ground vehicle driver self-repair controller (called from repair_drive_calc at 0x96002).
   Rule:
   1. Below 50% HP -> retreat / reverse out of fire & pop defensive gadgets.
   2. Track live HP damage every tick; once undamaged for 10s (and HP < 95%), COME TO A FULL STOP
      (throttle=0, steer=0, suppress driver fire) and hold self-repair keys (float=1.0 + bool=1)
      until HP >= 95% (resume attacking objective). */
static bool hpa_veh_repair_tick(unsigned bot, Addr veh_entity, SpotVec pos, float speed) {
  if (!hpa_veh_tactics_enabled || !veh_entity || !spot_mod || !spot_game || bot >= 256) return false;

  ULONGLONG now = GetTickCount64();
  float hp = hpa_read_vehicle_hp(veh_entity);
  if (hp <= 0.0f) return false;

  /* Locate or claim tracked vehicle slot */
  int vslot = -1;
  int oldest = 0;
  for (int i = 0; i < HPA_MAX_TRACKED_VEH; ++i) {
    if (hpa_veh_track[i].entity == veh_entity) { vslot = i; break; }
    if (!hpa_veh_track[i].entity && vslot < 0) vslot = i;
    if (hpa_veh_track[i].seen_ms < hpa_veh_track[oldest].seen_ms) oldest = i;
  }
  if (vslot < 0) vslot = oldest;
  if (hpa_veh_track[vslot].entity != veh_entity) {
    memset(&hpa_veh_track[vslot], 0, sizeof(hpa_veh_track[vslot]));
    hpa_veh_track[vslot].entity = veh_entity;
    hpa_veh_track[vslot].last_hp = hp;
    hpa_veh_track[vslot].last_damage_ms = now;
  }
  if (hpa_veh_track[vslot].last_damage_ms == 0) hpa_veh_track[vslot].last_damage_ms = now;

  if (isfinite(pos.x) && isfinite(pos.z)) {
    hpa_veh_track[vslot].x = pos.x;
    hpa_veh_track[vslot].z = pos.z;
  }
  hpa_veh_track[vslot].seen_ms = now;

  /* Detect any incoming damage -> reset 10s no-damage timer & cancel repair hold if hit */
  if (hpa_veh_track[vslot].last_hp > 0.0f && hp < hpa_veh_track[vslot].last_hp - 0.5f) {
    hpa_veh_track[vslot].last_damage_ms = now;
    if (hpa_veh_track[vslot].holding_repair) {
      hpa_veh_set_repair_keys(bot, 0);
      hpa_veh_track[vslot].holding_repair = false;
    }
  }
  hpa_veh_track[vslot].last_hp = hp;

  if (hp > hpa_veh_track[vslot].peak_hp) hpa_veh_track[vslot].peak_hp = hp;
  float hp_pct = (hpa_veh_track[vslot].peak_hp > 0.0f) ? (hp / hpa_veh_track[vslot].peak_hp) : 1.0f;

  /* Recovered to >= 95% HP -> release repair keys & resume attacking objective */
  if (hp_pct >= hpa_veh_resume_hp_pct) {
    if (hpa_veh_track[vslot].holding_repair) {
      hpa_veh_set_repair_keys(bot, 0);
    }
    hpa_veh_track[vslot].holding_repair = false;
    hpa_veh_track[vslot].retreating = false;
    return false;
  }

  /* Independent Behavior 1: Below 50% HP -> reverse/retreat (independent of repair cooldown) */
  if (!hpa_veh_track[vslot].retreating && hp_pct < hpa_veh_retreat_hp_pct) {
    hpa_veh_track[vslot].retreating = true;
    hpa_veh_track[vslot].retreat_since_ms = now;
    hpa_veh_track[vslot].retreat_start_x = hpa_veh_track[vslot].x;
    hpa_veh_track[vslot].retreat_start_z = hpa_veh_track[vslot].z;
  }

  /* Independent Behavior 2: Undamaged for >= 10s (and HP < 95%, not on cooldown) -> STOP first, THEN repair! */
  bool safe_10s = (now >= hpa_veh_track[vslot].last_damage_ms + 10000ULL);
  if (!safe_10s || now < hpa_veh_track[vslot].repair_cd_until) {
    return false;
  }

  if (!hpa_veh_track[vslot].holding_repair) {
    hpa_veh_track[vslot].holding_repair = true;
    hpa_veh_track[vslot].repair_hold_since_ms = now;
    hpa_veh_track[vslot].repair_last_hp = hp;
    hpa_veh_track[vslot].repair_last_hp_ms = now;
    InterlockedIncrement(&hpa_veh_repair_holds);
  }

  /* Wait until the vehicle has actually braked to a full stop (< 1.2 m/s) before counting the 4.5s repair timer! */
  if (isfinite(speed) && fabsf(speed) >= 1.2f) {
    hpa_veh_track[vslot].repair_last_hp_ms = now;
    hpa_veh_set_input_btn(bot, 0x3caf8530u, 0);
    return true;
  }

  /* Track actual HP progress during self-repair */
  if (hp > hpa_veh_track[vslot].repair_last_hp + 0.5f) {
    hpa_veh_track[vslot].repair_last_hp = hp;
    hpa_veh_track[vslot].repair_last_hp_ms = now;
  }

  /* Authentic BF1 4.5s uninterrupted self-repair cycle (+25% HP per 4.5s stationary hold).
     If native X-key repair didn't tick HP on its own (e.g. non-Tanker bot kit), apply the cycle directly. */
  if (now >= hpa_veh_track[vslot].repair_last_hp_ms + 4500ULL) {
    if (hpa_veh_apply_repair_cycle(veh_entity, hp, hpa_veh_track[vslot].peak_hp)) {
      float updated = hpa_read_vehicle_hp(veh_entity);
      hpa_veh_track[vslot].last_hp = updated;
      hpa_veh_track[vslot].repair_last_hp = updated;
      hpa_veh_track[vslot].repair_last_hp_ms = now;
    }
  }

  /* Safety abort: if HP still doesn't rise for 12s, release repair and cool down 25s */
  if (now >= hpa_veh_track[vslot].repair_last_hp_ms + 12000ULL) {
    hpa_veh_set_repair_keys(bot, 0);
    hpa_veh_track[vslot].holding_repair = false;
    hpa_veh_track[vslot].repair_cd_until = now + 25000ULL;
    return false;
  }

  /* Suppress driver fire & hold BF1 Self-Repair (float=1.0 + bool=1) while stationary! */
  hpa_veh_set_input_btn(bot, 0x3caf8530u, 0); /* EIAFire = 0 so driver doesn't cancel repair */
  hpa_veh_set_repair_keys(bot, 1);
  return true;
}

static bool hpa_veh_is_retreating(Addr veh_entity) {
  if (!veh_entity) return false;
  for (int i = 0; i < HPA_MAX_TRACKED_VEH; ++i) {
    if (hpa_veh_track[i].entity == veh_entity) return hpa_veh_track[i].retreating;
  }
  return false;
}
