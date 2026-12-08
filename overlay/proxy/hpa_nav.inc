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

/* Per-bot 16-cell 8m traversal ring buffer for Experience TrailGrid reinforcement */
enum { HPA_BOT_TRAIL_LEN = 16 };
static struct {
  int16_t tx[HPA_BOT_TRAIL_LEN];
  int16_t tz[HPA_BOT_TRAIL_LEN];
  uint8_t count;
  uint8_t head;
  ULONGLONG spawn_ms;
  ULONGLONG fire_start_ms;
  ULONGLONG last_fire_ms;
  ULONGLONG last_reward_ms;
  ULONGLONG last_idle_pen_ms;
} hpa_bot_trail[256];

/* Buffered JSONL trace writer (<game_dir>\hpa_nav_trace.jsonl) */
static SRWLOCK hpa_trace_lock = SRWLOCK_INIT;
static HANDLE hpa_trace_file = INVALID_HANDLE_VALUE;
static char hpa_trace_buf[32768];
static size_t hpa_trace_buf_len;
static ULONGLONG hpa_trace_t0_ms;
static ULONGLONG hpa_trace_last_flush_ms;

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

static void hpa_trail_adjust_cell(HpaIndex *idx, int tx, int tz, int team, float delta) {
  if (!idx || (team != 1 && team != 2)) return;
  if (tx < 0 || tx >= idx->trail_w || tz < 0 || tz >= idx->trail_h) return;
  float *tw = idx->trail_weight[team - 1];
  float *ctw = idx->chunk_trail[team - 1];
  if (!tw) return;
  int tidx = tz * idx->trail_w + tx;
  float v = tw[tidx] + delta;
  if (v > 2.0f) v = 2.0f;
  if (v < -1.0f) v = -1.0f;
  tw[tidx] = v;
  if (ctw) {
    int gx = tx * idx->trail_step_cells;
    int gz = tz * idx->trail_step_cells;
    if (gx < idx->grid.width && gz < idx->grid.height) {
      int ch = hpa_chunk_id(idx, gx, gz);
      float cv = ctw[ch] + delta * 0.25f;
      if (cv > 2.0f) cv = 2.0f;
      if (cv < -1.0f) cv = -1.0f;
      ctw[ch] = cv;
    }
  }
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
      for (unsigned i = 0; i < snap->count && i < 255; ++i) {
        const PerfSoldierRow *r = &snap->rows[i];
        /* 1. Kill / death transition -> strong HOT spike for victim's team + instant-death trail suppression */
        if (hpa_hot_prev.alive[i] && !r->alive && (hpa_hot_prev.team[i] == 1 || hpa_hot_prev.team[i] == 2)) {
          hpa_hot_add_chunk_heat(idx, hpa_hot_prev.pos[i].x, hpa_hot_prev.pos[i].z,
                                 (int)hpa_hot_prev.team[i], 4.0f);
          hpa_hot_add_chunk_heat(idx, hpa_hot_prev.pos[i].x, hpa_hot_prev.pos[i].z, 0, 0.5f);
          /* Lightly suppress ONLY the last 1 cell if a bot entered combat and died within < 2.5s
             (never suppress human flank routes, and don't punish non-combat artillery/sniper deaths) */
          bool was_human = (snap->has_local && r->player == snap->local_player);
          if (hpa_nav_trail_enabled && !was_human && hpa_bot_trail[i].count > 0) {
            bool quick_death = (hpa_bot_trail[i].fire_start_ms != 0) &&
                               (now - hpa_bot_trail[i].fire_start_ms < 2500ULL);
            if (quick_death) {
              int last_k = (hpa_bot_trail[i].head + HPA_BOT_TRAIL_LEN - 1) % HPA_BOT_TRAIL_LEN;
              hpa_trail_adjust_cell(idx, hpa_bot_trail[i].tx[last_k], hpa_bot_trail[i].tz[last_k],
                                    (int)hpa_hot_prev.team[i], -0.12f);
            }
          }
          hpa_bot_trail[i].count = 0;
          hpa_bot_trail[i].head = 0;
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
                  hpa_bot_trail[i].spawn_ms = now;
                  hpa_bot_trail[i].fire_start_ms = 0;
                  hpa_bot_trail[i].last_fire_ms = 0;
                  hpa_bot_trail[i].last_idle_pen_ms = 0;
                }
              }
              /* Smooth physical traversal: moved into a new 8m cell -> verify previous cell.
                 Human player routes are marked as high-value (+0.55 vs bot +0.08) so allies learn player flanks! */
              bool is_human = (snap->has_local && r->player == snap->local_player);
              bool changed = true;
              if (hpa_bot_trail[i].count > 0) {
                int last_k = (hpa_bot_trail[i].head + HPA_BOT_TRAIL_LEN - 1) % HPA_BOT_TRAIL_LEN;
                if (hpa_bot_trail[i].tx[last_k] == tx && hpa_bot_trail[i].tz[last_k] == tz) {
                  changed = false;
                } else {
                  hpa_trail_adjust_cell(idx, hpa_bot_trail[i].tx[last_k], hpa_bot_trail[i].tz[last_k],
                                        (int)r->team, is_human ? 0.55f : 0.08f);
                }
              }
              if (changed) {
                hpa_bot_trail[i].tx[hpa_bot_trail[i].head] = tx;
                hpa_bot_trail[i].tz[hpa_bot_trail[i].head] = tz;
                hpa_bot_trail[i].head = (uint8_t)((hpa_bot_trail[i].head + 1) % HPA_BOT_TRAIL_LEN);
                if (hpa_bot_trail[i].count < HPA_BOT_TRAIL_LEN) hpa_bot_trail[i].count++;
                if (is_human) {
                  /* Immediately mark current cell as high-value too so trailing squadmates follow right behind */
                  hpa_trail_adjust_cell(idx, tx, tz, (int)r->team, 0.35f);
                }
              }
              /* Effective combat reinforcement: firing & survived >= 2.5s -> boost entire recent path (+0.35) */
              if (firing) {
                if (hpa_bot_trail[i].fire_start_ms == 0) hpa_bot_trail[i].fire_start_ms = now;
                hpa_bot_trail[i].last_fire_ms = now;
              } else if (hpa_bot_trail[i].fire_start_ms != 0 && now - hpa_bot_trail[i].fire_start_ms > 10000ULL) {
                hpa_bot_trail[i].fire_start_ms = 0;
              }
              if (hpa_bot_trail[i].fire_start_ms != 0 &&
                  now >= hpa_bot_trail[i].fire_start_ms + 2500ULL &&
                  now >= hpa_bot_trail[i].last_reward_ms + 5000ULL) {
                hpa_bot_trail[i].last_reward_ms = now;
                float boost = 0.35f;
                for (int k = 0; k < (int)hpa_bot_trail[i].count; ++k) {
                  int slot_k = (hpa_bot_trail[i].head + HPA_BOT_TRAIL_LEN - 1 - k) % HPA_BOT_TRAIL_LEN;
                  hpa_trail_adjust_cell(idx, hpa_bot_trail[i].tx[slot_k], hpa_bot_trail[i].tz[slot_k],
                                        (int)r->team, boost);
                  boost *= 0.92f;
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
    }
    perf_snap_release();
  }

  /* Log active HOT zones to hpa_nav_trace.jsonl every hpa_nav_hot_log_ms */
  if (!hpa_nav_trace_enabled) return;
  ULONGLONG prev_l = hpa_hot_last_log_ms;
  if (now < prev_l + (ULONGLONG)hpa_nav_hot_log_ms) return;
  if (InterlockedCompareExchange64((volatile LONG64 *)&hpa_hot_last_log_ms,
                                   (LONG64)now, (LONG64)prev_l) != (LONG64)prev_l)
    return;

  static char hot_line[16384];
  ULONGLONG t = hpa_trace_t0_ms ? (now - hpa_trace_t0_ms) : 0;
  float chunk_world = (float)HPA_CHUNK_SIZE * idx->grid.cell_size;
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

  /* Tactical Battlefield Analysis (ev:"tac"): Frontlines, Main Attack Force, High-Intensity Zones */
  const PerfSoldierSnap *tsnap = perf_snap_acquire(spot_mod, now);
  if (tsnap && tsnap->count >= 4) {
    float c1x = 0, c1z = 0, c2x = 0, c2z = 0;
    int n1_tot = 0, n2_tot = 0;
    BYTE firing_arr[255];
    memset(firing_arr, 0, sizeof(firing_arr));

    for (unsigned i = 0; i < tsnap->count && i < 255; ++i) {
      const PerfSoldierRow *r = &tsnap->rows[i];
      if (!r->alive) continue;
      if (r->team == 1) { c1x += r->pos.x; c1z += r->pos.z; n1_tot++; }
      else if (r->team == 2) { c2x += r->pos.x; c2z += r->pos.z; n2_tot++; }
      BYTE f = 0;
      if (spot_read(spot_mod + MOD_COMBAT + 504u * i + 0x1f2, &f, 1) && f) firing_arr[i] = 1;
    }

    if (n1_tot >= 2 && n2_tot >= 2) {
      c1x /= (float)n1_tot; c1z /= (float)n1_tot;
      c2x /= (float)n2_tot; c2z /= (float)n2_tot;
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
          float sx = 0, sz = 0, tx = 0, tz = 0;
          int cnt = 0, tcnt = 0;
          for (unsigned i = 0; i < tsnap->count && i < 255; ++i) {
            const PerfSoldierRow *r = &tsnap->rows[i];
            if (!r->alive || r->team != (unsigned)(ti + 1)) continue;
            int gx = (int)floorf((r->pos.x - idx->grid.origin_x) / idx->grid.cell_size);
            int gz = (int)floorf((r->pos.z - idx->grid.origin_z) / idx->grid.cell_size);
            int cx = gx / HPA_CHUNK_SIZE, cz = gz / HPA_CHUNK_SIZE;
            if (abs(cx - bcx) <= 1 && abs(cz - bcz) <= 1) {
              sx += r->pos.x; sz += r->pos.z; cnt++;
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
    uint64_t mhash = ((uint64_t)(uint32_t)w << 32) | (uint32_t)h;
    if (!hpa_index_build(ni, &gv, mhash)) {
      free(ni);
      ni = NULL;
      break;
    }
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
      if (idx->chunk_trail[0]) {
        idx->chunk_trail[0][i] *= (idx->chunk_trail[0][i] > 0.0f) ? 0.992f : 0.978f;
        if (fabsf(idx->chunk_trail[0][i]) < 0.01f) idx->chunk_trail[0][i] = 0.0f;
      }
      if (idx->chunk_trail[1]) {
        idx->chunk_trail[1][i] *= (idx->chunk_trail[1][i] > 0.0f) ? 0.992f : 0.978f;
        if (fabsf(idx->chunk_trail[1][i]) < 0.01f) idx->chunk_trail[1][i] = 0.0f;
      }
    }
    if (idx->trail_weight[0] && idx->trail_weight[1]) {
      int tn = idx->trail_w * idx->trail_h;
      for (int k = 0; k < tn; ++k) {
        if (idx->trail_weight[0][k] != 0.0f) {
          idx->trail_weight[0][k] *= (idx->trail_weight[0][k] > 0.0f) ? 0.992f : 0.978f;
          if (fabsf(idx->trail_weight[0][k]) < 0.01f) idx->trail_weight[0][k] = 0.0f;
        }
        if (idx->trail_weight[1][k] != 0.0f) {
          idx->trail_weight[1][k] *= (idx->trail_weight[1][k] > 0.0f) ? 0.992f : 0.978f;
          if (fabsf(idx->trail_weight[1][k]) < 0.01f) idx->trail_weight[1][k] = 0.0f;
        }
      }
    }
  }
  ULONGLONG prev_l = hpa_last_log_ms;
  if (now >= prev_l + 30000ULL &&
      InterlockedCompareExchange64((volatile LONG64 *)&hpa_last_log_ms, (LONG64)now, (LONG64)prev_l) == (LONG64)prev_l) {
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
      plog("hpa_nav_stats window=30s hits=%ld veh=%ld fallback=%ld avg_us=%.1f (inv=%ld nocl=%ld nogcl=%ld unreach=%ld seg=%ld short=%ld)",
           hits, vh, fb, avg_us, f1, f2, f3, f4, f5, f6);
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

/* Main hook entry called from infantry_path_step (0x120e0).
   Returns:
     1                -> HPA* solved the path and populated native query->parent/goal/state
     HPA_NAV_FALLBACK -> Fall through to native 0x120e0 (map building, disabled, or special link) */
static int hpa_nav_try_step(Addr query) {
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

  bool vehicle_mode = (*(const int32_t *)(uintptr_t)(query + 0x80) != 0);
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
    .enable_smoothing = hpa_nav_smoothing,
    .enable_trail = hpa_nav_trail_enabled,
    .max_local_expansions = 12000,
    .edge_filter_cb = edge_cb,
    .edge_filter_ctx = edge_ctx,
    .filter_blob = filter_blob
  };

  LARGE_INTEGER qpc0, qpc1, qpf;
  QueryPerformanceCounter(&qpc0);

  HpaQueryStats st;
  bool ok = hpa_find_path(idx, &hpa_tls_scratch, start_node, goals, ng, &qp, hpa_tls_out, &st);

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
