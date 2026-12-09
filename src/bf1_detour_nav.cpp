#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <cwchar>

#include "DetourNavMesh.h"
#include "DetourNavMeshQuery.h"
#include "DetourCommon.h"

#include "bf1_detour_nav.h"
#include "bf1_hal.h"
#include "bf1_perf_lod.h"
#include "bf1_portals.h"
#include "hpa_nav_core.h"

/* Minimal sized delete shim so dinput8.dll links pure C runtime (KERNEL32 + ucrtbase only) */
void operator delete(void *p, size_t) noexcept { free(p); }
void operator delete(void *p) noexcept { free(p); }

namespace {

enum Bf1NavArea : unsigned char {
  BF1_AREA_OUTDOOR      = 1,
  BF1_AREA_INDOOR       = 2,
  BF1_AREA_DESTRUCTIBLE = 3,
  BF1_AREA_CLIMB        = 4
};

enum Bf1NavFlag : unsigned short {
  BF1_FLAG_WALK         = 0x01,
  BF1_FLAG_INDOOR       = 0x02,
  BF1_FLAG_DESTRUCTIBLE = 0x04,
  BF1_FLAG_CLIMB        = 0x08
};

struct NavMeshSetHeader {
  int magic;
  int version;
  int numTiles;
  dtNavMeshParams params;
};

struct NavMeshTileHeader {
  dtTileRef tileRef;
  int dataSize;
};

static const int NAVMESHSET_MAGIC   = ('M' << 24) | ('S' << 16) | ('E' << 8) | 'T';
static const int NAVMESHSET_VERSION = 1;

static SRWLOCK        g_dt_lock      = SRWLOCK_INIT;
static dtNavMesh     *g_nav_mesh     = nullptr;
static dtNavMeshQuery *g_nav_query   = nullptr;
static int32_t        g_tile_count   = 0;
static uint64_t       g_loaded_hash  = 0;
static bool           g_load_tried   = false;

static volatile LONG   g_rally_active     = 0;
static volatile LONG   g_stat_hits        = 0;
static volatile LONG   g_stat_rally       = 0;
static volatile LONG   g_stat_fb          = 0;
static volatile LONG   g_stat_steer       = 0;
static volatile LONG   g_stat_steer_in    = 0;
static volatile LONG64 g_stat_us          = 0;
static int32_t         g_cfg_nav_mode     = BF1_NAV_MODE_HYBRID;
static bool            g_cfg_suppress_cbt = false;

struct BotSteerState {
  Bf1Vec3  waypoints[64];
  uint8_t  areas[64];
  uint8_t  sflags[64];
  int32_t  count;
  int32_t  cur;
  Bf1Vec3  last_goal;
  uint64_t next_repath_ms;
  Bf1Vec3  stuck_ref_pos;
  uint64_t stuck_ref_ms;
  uint64_t jump_until_ms;
  uint64_t interact_until_ms;
  uint64_t strafe_until_ms;
  float    strafe_sign;
  Bf1Vec3  vault_target;
  uint64_t vault_until_ms;
  uint32_t last_gen;
};

static BotSteerState g_steer_bots[256];

static dtNavMeshQuery *get_query_locked(dtNavMesh *mesh) {
  if (!mesh) return nullptr;
  if (g_nav_query) return g_nav_query;
  dtNavMeshQuery *q = dtAllocNavMeshQuery();
  if (!q) return nullptr;
  if (dtStatusFailed(q->init(mesh, 8192))) {
    dtFreeNavMeshQuery(q);
    return nullptr;
  }
  g_nav_query = q;
  return q;
}

static bool load_navmesh_file_locked(const wchar_t *path) {
  if (!path || !path[0]) return false;
  FILE *fp = _wfopen(path, L"rb");
  if (!fp) return false;

  NavMeshSetHeader hdr;
  if (fread(&hdr, sizeof(hdr), 1, fp) != 1 ||
      hdr.magic != NAVMESHSET_MAGIC || hdr.version != NAVMESHSET_VERSION ||
      hdr.numTiles <= 0 || hdr.numTiles > 16384) {
    fclose(fp);
    return false;
  }

  dtNavMesh *mesh = dtAllocNavMesh();
  if (!mesh || dtStatusFailed(mesh->init(&hdr.params))) {
    dtFreeNavMesh(mesh);
    fclose(fp);
    return false;
  }

  int loaded_tiles = 0;
  for (int i = 0; i < hdr.numTiles; ++i) {
    NavMeshTileHeader thdr;
    if (fread(&thdr, sizeof(thdr), 1, fp) != 1 || thdr.dataSize <= 0 || thdr.dataSize > (16 << 20)) {
      break;
    }
    unsigned char *data = (unsigned char *)dtAlloc(thdr.dataSize, DT_ALLOC_PERM);
    if (!data) break;
    if (fread(data, (size_t)thdr.dataSize, 1, fp) != 1) {
      dtFree(data);
      break;
    }
    if (dtStatusSucceed(mesh->addTile(data, thdr.dataSize, DT_TILE_FREE_DATA, 0, nullptr))) {
      loaded_tiles++;
    } else {
      dtFree(data);
    }
  }
  fclose(fp);

  if (loaded_tiles <= 0) {
    dtFreeNavMesh(mesh);
    return false;
  }

  if (g_nav_query) { dtFreeNavMeshQuery(g_nav_query); g_nav_query = nullptr; }
  if (g_nav_mesh) dtFreeNavMesh(g_nav_mesh);
  g_nav_mesh   = mesh;
  g_tile_count = loaded_tiles;
  return true;
}

static void ensure_navmesh_loaded(uint64_t map_hash) {
  AcquireSRWLockShared(&g_dt_lock);
  bool ok = (g_nav_mesh != nullptr && g_loaded_hash == map_hash) || (g_load_tried && g_loaded_hash == map_hash);
  ReleaseSRWLockShared(&g_dt_lock);
  if (ok) return;

  const wchar_t *data_dir = bf1_hal_data_dir();
  if (!data_dir || !data_dir[0]) return;

  wchar_t nm_dir[4096];
  _snwprintf(nm_dir, 4096, L"%lsnavmesh\\", data_dir);
  nm_dir[4095] = 0;
  CreateDirectoryW(nm_dir, nullptr);

  wchar_t cand1[4096], cand2[4096];
  _snwprintf(cand1, 4096, L"%lsnavmesh_%08llx.navmesh", nm_dir, (unsigned long long)(map_hash & 0xffffffffULL));
  _snwprintf(cand2, 4096, L"%lsMP_Chateau.navmesh", nm_dir);
  cand1[4095] = 0;
  cand2[4095] = 0;

  AcquireSRWLockExclusive(&g_dt_lock);
  if (g_loaded_hash != map_hash || !g_load_tried) {
    g_loaded_hash = map_hash;
    g_load_tried  = true;
    if (!load_navmesh_file_locked(cand1)) {
      load_navmesh_file_locked(cand2);
    }
  }
  ReleaseSRWLockExclusive(&g_dt_lock);
}

static bool read_human_player_pos(Bf1Vec3 *out_pos) {
  const Bf1SoldierSnap *snap = bf1_perf_snap_acquire();
  bool ok = snap && snap->has_local &&
            std::isfinite(snap->local_pos.x) &&
            std::isfinite(snap->local_pos.y) &&
            std::isfinite(snap->local_pos.z);
  if (ok) *out_pos = snap->local_pos;
  bf1_perf_snap_release();
  return ok;
}

static bool solve_detour_straight_ex(dtNavMesh *mesh,
                                     const float start_pos[3], const float end_pos[3],
                                     float *out_pts, uint8_t *out_areas, uint8_t *out_sflags,
                                     int max_pts, int *out_count) {
  dtNavMeshQuery *q = get_query_locked(mesh);
  if (!q) return false;

  dtQueryFilter filter;
  filter.setIncludeFlags(BF1_FLAG_WALK | BF1_FLAG_INDOOR | BF1_FLAG_CLIMB);
  filter.setExcludeFlags(BF1_FLAG_DESTRUCTIBLE);
  filter.setAreaCost(BF1_AREA_OUTDOOR, 1.0f);
  filter.setAreaCost(BF1_AREA_INDOOR,  1.0f);
  filter.setAreaCost(BF1_AREA_CLIMB,   2.2f);

  const float ext_near[3] = { 4.0f, 8.0f, 4.0f };
  const float ext_wide[3] = { 10.0f, 12.0f, 10.0f };
  dtPolyRef start_ref = 0, end_ref = 0;
  float nearest_start[3], nearest_end[3];

  if (dtStatusFailed(q->findNearestPoly(start_pos, ext_near, &filter, &start_ref, nearest_start)) || !start_ref) {
    if (dtStatusFailed(q->findNearestPoly(start_pos, ext_wide, &filter, &start_ref, nearest_start)) || !start_ref)
      return false;
  }
  if (dtStatusFailed(q->findNearestPoly(end_pos, ext_near, &filter, &end_ref, nearest_end)) || !end_ref) {
    if (dtStatusFailed(q->findNearestPoly(end_pos, ext_wide, &filter, &end_ref, nearest_end)) || !end_ref)
      return false;
  }

  dtPolyRef polys[1024];
  int npolys = 0;
  if (dtStatusFailed(q->findPath(start_ref, end_ref, nearest_start, nearest_end, &filter, polys, &npolys, 1024)) ||
      npolys <= 0) {
    return false;
  }

  float straight_end[3];
  dtVcopy(straight_end, nearest_end);
  if (polys[npolys - 1] != end_ref) {
    bool over = false;
    q->closestPointOnPoly(polys[npolys - 1], nearest_end, straight_end, &over);
  }

  unsigned char sflags[256];
  dtPolyRef spolys[256];
  int nstraight = 0;
  int cap = (max_pts < 256) ? max_pts : 256;
  int opts = out_areas ? DT_STRAIGHTPATH_AREA_CROSSINGS : 0;
  if (dtStatusFailed(q->findStraightPath(nearest_start, straight_end, polys, npolys,
                                         out_pts, sflags, spolys, &nstraight, cap, opts)) ||
      nstraight <= 0) {
    return false;
  }

  if (out_areas) {
    for (int i = 0; i < nstraight; ++i) {
      unsigned char area = BF1_AREA_OUTDOOR;
      if (spolys[i]) {
        mesh->getPolyArea(spolys[i], &area);
      } else if (i > 0) {
        area = out_areas[i - 1];
      }
      out_areas[i] = area;
    }
  }
  if (out_sflags) {
    memcpy(out_sflags, sflags, (size_t)nstraight);
  }

  *out_count = nstraight;
  return true;
}

static bool solve_detour_straight(dtNavMesh *mesh,
                                  const float start_pos[3], const float end_pos[3],
                                  float *out_pts, int max_pts, int *out_count) {
  return solve_detour_straight_ex(mesh, start_pos, end_pos, out_pts, nullptr, nullptr, max_pts, out_count);
}

} // namespace

extern "C" {

void bf1_detour_nav_init(const Bf1ProBotConfig *cfg) {
  if (cfg) {
    g_cfg_nav_mode     = cfg->nav_mode;
    g_cfg_suppress_cbt = (cfg->suppress_combat_scan != 0);
  }
  AcquireSRWLockExclusive(&g_dt_lock);
  g_load_tried  = false;
  g_loaded_hash = 0;
  memset(g_steer_bots, 0, sizeof(g_steer_bots));
  ReleaseSRWLockExclusive(&g_dt_lock);
}

void bf1_detour_nav_shutdown(void) {
  AcquireSRWLockExclusive(&g_dt_lock);
  if (g_nav_query) {
    dtFreeNavMeshQuery(g_nav_query);
    g_nav_query = nullptr;
  }
  if (g_nav_mesh) {
    dtFreeNavMesh(g_nav_mesh);
    g_nav_mesh = nullptr;
  }
  g_tile_count  = 0;
  g_load_tried  = false;
  g_loaded_hash = 0;
  memset(g_steer_bots, 0, sizeof(g_steer_bots));
  ReleaseSRWLockExclusive(&g_dt_lock);
}

bool bf1_detour_nav_load_file(const wchar_t *path) {
  AcquireSRWLockExclusive(&g_dt_lock);
  bool ok = load_navmesh_file_locked(path);
  g_load_tried = true;
  ReleaseSRWLockExclusive(&g_dt_lock);
  return ok;
}

void bf1_detour_nav_set_rally(bool active) {
  InterlockedExchange(&g_rally_active, active ? 1 : 0);
}

bool bf1_detour_nav_toggle_rally(void) {
  LONG prev = InterlockedCompareExchange(&g_rally_active, 0, 0);
  LONG next = prev ? 0 : 1;
  InterlockedExchange(&g_rally_active, next);
  return next != 0;
}

bool bf1_detour_nav_is_rally_active(void) {
  return InterlockedCompareExchange(&g_rally_active, 0, 0) != 0;
}

bool bf1_detour_nav_get_rally_target(Bf1Addr query_seed, Bf1Vec3 *out_pos) {
  if (!out_pos || !bf1_detour_nav_is_rally_active()) return false;
  Bf1Vec3 player_pos;
  if (!read_human_player_pos(&player_pos)) return false;
  uint32_t seed = (uint32_t)((query_seed >> 4) * 2654435761u);
  float angle = (float)(seed & 0x3FFu) * (6.2831853f / 1024.0f);
  float rad   = 2.0f + (float)((seed >> 10) & 0xFFu) * (3.0f / 255.0f);
  out_pos->x = player_pos.x + cosf(angle) * rad;
  out_pos->y = player_pos.y;
  out_pos->z = player_pos.z + sinf(angle) * rad;
  return true;
}

bool bf1_detour_nav_find_straight_path(const Bf1Vec3 *start_pos, const Bf1Vec3 *end_pos,
                                       Bf1Vec3 *out_pts, int32_t max_pts, int32_t *out_count) {
  if (!start_pos || !end_pos || !out_pts || !out_count || max_pts <= 0) return false;
  AcquireSRWLockExclusive(&g_dt_lock);
  dtNavMesh *mesh = g_nav_mesh;
  if (!mesh) {
    ReleaseSRWLockExclusive(&g_dt_lock);
    return false;
  }
  float sp[3] = { start_pos->x, start_pos->y, start_pos->z };
  float ep[3] = { end_pos->x,   end_pos->y,   end_pos->z };
  float buf[256 * 3];
  int cnt = 0;
  bool ok = solve_detour_straight(mesh, sp, ep, buf, (max_pts < 256 ? max_pts : 256), &cnt);
  ReleaseSRWLockExclusive(&g_dt_lock);
  if (!ok || cnt <= 0) return false;
  for (int i = 0; i < cnt; ++i) {
    out_pts[i].x = buf[i * 3 + 0];
    out_pts[i].y = buf[i * 3 + 1];
    out_pts[i].z = buf[i * 3 + 2];
  }
  *out_count = cnt;
  return true;
}

bool bf1_detour_nav_try_step(Bf1Addr query, int32_t *out_state) {
  if (!query || !out_state) return false;

  /* Infantry only for now; vehicles fall through to HPA* */
  bool vehicle_mode = (*(const int32_t *)(uintptr_t)(query + 0x80u) != 0);
  if (vehicle_mode) return false;

  Bf1Addr grid = bf1_hal_read_ptr(query);
  if (!grid) return false;

  Bf1NavGridView gv;
  if (!bf1_hal_read_navgrid(grid, &gv) || !gv.node_y || !gv.node_flags) return false;
  int32_t total = gv.width * gv.height * HPA_LAYERS;
  if (total <= 0 || total > 16777216) return false;

  uint64_t map_hash = bf1_nav_compute_map_hash(&gv);
  ensure_navmesh_loaded(map_hash);

  AcquireSRWLockExclusive(&g_dt_lock);
  dtNavMesh *mesh = g_nav_mesh;
  if (!mesh) {
    ReleaseSRWLockExclusive(&g_dt_lock);
    InterlockedIncrement(&g_stat_fb);
    return false;
  }

  int32_t start_node = *(const int32_t *)(uintptr_t)(query + 0x20u);
  int32_t multi_n    = *(const int32_t *)(uintptr_t)(query + 0x910u);
  int32_t goal_node  = (multi_n > 0)
                           ? *(const int32_t *)(uintptr_t)(query + 0x710u)
                           : *(const int32_t *)(uintptr_t)(query + 0x24u);
  int32_t *parent_arr = (int32_t *)(uintptr_t)(*(const Bf1Addr *)(uintptr_t)(query + 0x50u));
  if (!parent_arr || start_node < 0 || start_node >= total || goal_node < 0 || goal_node >= total) {
    ReleaseSRWLockExclusive(&g_dt_lock);
    InterlockedIncrement(&g_stat_fb);
    return false;
  }

  int32_t scell = start_node / HPA_LAYERS;
  float start_pos[3] = {
    gv.origin_x + (float)(scell % gv.width) * gv.cell_size,
    gv.node_y[start_node],
    gv.origin_z + (float)(scell / gv.width) * gv.cell_size
  };

  float end_pos[3];
  bool is_rally = bf1_detour_nav_is_rally_active();
  Bf1Vec3 player_pos;
  if (is_rally && read_human_player_pos(&player_pos)) {
    /* Spread bots in a 2.5m ring around the human player so they surround cleanly without stacking */
    uint32_t seed = (uint32_t)(start_node * 2654435761u ^ (uint32_t)(query >> 4));
    float angle = (float)(seed & 0x3FFu) * (6.2831853f / 1024.0f);
    float rad   = 2.0f + (float)((seed >> 10) & 0xFFu) * (2.5f / 255.0f);
    end_pos[0] = player_pos.x + cosf(angle) * rad;
    end_pos[1] = player_pos.y;
    end_pos[2] = player_pos.z + sinf(angle) * rad;
  } else {
    is_rally = false;
    int32_t gcell = goal_node / HPA_LAYERS;
    end_pos[0] = gv.origin_x + (float)(gcell % gv.width) * gv.cell_size;
    end_pos[1] = gv.node_y[goal_node];
    end_pos[2] = gv.origin_z + (float)(gcell / gv.width) * gv.cell_size;
  }

  LARGE_INTEGER qpc0, qpc1, qpf;
  QueryPerformanceCounter(&qpc0);

  float straight[256 * 3];
  int nstraight = 0;
  bool ok = solve_detour_straight(mesh, start_pos, end_pos, straight, 256, &nstraight);
  ReleaseSRWLockExclusive(&g_dt_lock);

  QueryPerformanceCounter(&qpc1);
  QueryPerformanceFrequency(&qpf);
  LONG64 us = (qpf.QuadPart > 0) ? ((qpc1.QuadPart - qpc0.QuadPart) * 1000000LL / qpf.QuadPart) : 0;

  if (!ok || nstraight < 2) {
    InterlockedIncrement(&g_stat_fb);
    return false;
  }

  /* Project Detour's funnel-smoothed 3D path onto upstream bf1bot.dll's 2.5D parent_arr chain,
   * guaranteeing 1-cell 8-neighbor continuity so upstream path validator never rejects the path. */
  int32_t trace[1024];
  int32_t tlen = 0;
  trace[tlen++] = start_node;

  const float sample_step = (gv.cell_size > 0.5f) ? (gv.cell_size * 0.45f) : 0.9f;
  for (int seg = 0; seg + 1 < nstraight && tlen < 1020; ++seg) {
    float x0 = straight[seg * 3 + 0], y0 = straight[seg * 3 + 1], z0 = straight[seg * 3 + 2];
    float x1 = straight[(seg + 1) * 3 + 0], y1 = straight[(seg + 1) * 3 + 1], z1 = straight[(seg + 1) * 3 + 2];
    float dx = x1 - x0, dy = y1 - y0, dz = z1 - z0;
    float dist = sqrtf(dx * dx + dz * dz);
    int steps = (int)ceilf(dist / sample_step);
    if (steps < 1) steps = 1;
    if (steps > 512) steps = 512;

    for (int s = 1; s <= steps && tlen < 1020; ++s) {
      float t = (float)s / (float)steps;
      float px = x0 + dx * t;
      float py = y0 + dy * t;
      float pz = z0 + dz * t;
      int32_t target_nid = bf1_portals_snap_node(&gv, px, py, pz, 2);
      if (target_nid < 0 || target_nid >= total || target_nid == trace[tlen - 1]) continue;

      /* Bridge any multi-cell gap with 1-cell 8-direction steps */
      int32_t cur_nid = trace[tlen - 1];
      int32_t cx = (cur_nid / HPA_LAYERS) % gv.width;
      int32_t cz = (cur_nid / HPA_LAYERS) / gv.width;
      int32_t tx = (target_nid / HPA_LAYERS) % gv.width;
      int32_t tz = (target_nid / HPA_LAYERS) / gv.width;
      float cur_y = gv.node_y[cur_nid];

      int guard = 0;
      while ((cx != tx || cz != tz) && tlen < 1020 && guard++ < 16) {
        if (cx < tx) cx++; else if (cx > tx) cx--;
        if (cz < tz) cz++; else if (cz > tz) cz--;
        int32_t step_nid = (cx == tx && cz == tz)
                               ? target_nid
                               : bf1_portals_snap_node(&gv,
                                                       gv.origin_x + (float)cx * gv.cell_size,
                                                       cur_y,
                                                       gv.origin_z + (float)cz * gv.cell_size, 0);
        if (step_nid < 0 || step_nid >= total || step_nid == trace[tlen - 1]) continue;
        bool dup = false;
        for (int32_t k = 0; k < tlen; ++k) {
          if (trace[k] == step_nid) { dup = true; break; }
        }
        if (!dup) {
          trace[tlen++] = step_nid;
          cur_y = gv.node_y[step_nid];
        }
      }
    }
  }

  /* Ensure final node connects to requested goal_node if within 2 cells (non-rally) */
  if (!is_rally && tlen > 1 && tlen < 1022 && trace[tlen - 1] != goal_node) {
    int32_t lx = (trace[tlen - 1] / HPA_LAYERS) % gv.width;
    int32_t lz = (trace[tlen - 1] / HPA_LAYERS) / gv.width;
    int32_t gx = (goal_node / HPA_LAYERS) % gv.width;
    int32_t gz = (goal_node / HPA_LAYERS) / gv.width;
    if (abs(lx - gx) <= 2 && abs(lz - gz) <= 2) {
      bool dup = false;
      for (int32_t k = 0; k < tlen; ++k) {
        if (trace[k] == goal_node) { dup = true; break; }
      }
      if (!dup) trace[tlen++] = goal_node;
    }
  }

  if (tlen < 2) {
    InterlockedIncrement(&g_stat_fb);
    return false;
  }

  parent_arr[trace[0]] = -1;
  for (int32_t i = 1; i < tlen; ++i) {
    parent_arr[trace[i]] = trace[i - 1];
  }
  *(int32_t *)(uintptr_t)(query + 0x24u) = trace[tlen - 1];
  *(int32_t *)(uintptr_t)(query + 0x38u) = tlen;
  *(int32_t *)(uintptr_t)(query + 0x3cu) = 1;

  InterlockedIncrement(&g_stat_hits);
  if (is_rally) InterlockedIncrement(&g_stat_rally);
  InterlockedAdd64(&g_stat_us, us);
  *out_state = 1;
  return true;
}

bool bf1_detour_nav_steer_bot(uint32_t bot_slot, const Bf1Vec3 *bot_pos,
                              float dt, Bf1MoveCmd *cmd) {
  (void)dt;
  if (g_cfg_nav_mode != BF1_NAV_MODE_DETOUR) return false;
  if (!bot_pos || !cmd || bot_slot >= 256u) return false;
  if (!std::isfinite(bot_pos->x) || !std::isfinite(bot_pos->y) || !std::isfinite(bot_pos->z)) return false;

  /* Currently active whenever F6 Rally is ON; lets bots follow 0.16m 3D Detour
   * waypoints straight through 1.2m doorways, corridors, and multi-floor stairs. */
  if (!bf1_detour_nav_is_rally_active()) return false;

  /* If native combat is enabled and bot is actively shooting/aiming, don't override aim */
  if (!g_cfg_suppress_cbt && (cmd->fire || cmd->aim)) return false;

  Bf1Vec3 goal;
  if (!read_human_player_pos(&goal)) return false;

  /* Ensure navmesh is loaded even if detour_nav_step hasn't run yet */
  AcquireSRWLockShared(&g_dt_lock);
  bool has_mesh = (g_nav_mesh != nullptr);
  ReleaseSRWLockShared(&g_dt_lock);
  if (!has_mesh) {
    ensure_navmesh_loaded(0x9fbe53fcULL);
    AcquireSRWLockShared(&g_dt_lock);
    has_mesh = (g_nav_mesh != nullptr);
    ReleaseSRWLockShared(&g_dt_lock);
    if (!has_mesh) return false;
  }

  uint64_t now_ms = GetTickCount64();
  uint32_t gen = bf1_hal_generation();
  BotSteerState *st = &g_steer_bots[bot_slot];

  if (st->last_gen != gen) {
    memset(st, 0, sizeof(*st));
    st->last_gen    = gen;
    st->strafe_sign = (bot_slot & 1u) ? 1.0f : -1.0f;
  }

  float goal_dx = goal.x - bot_pos->x;
  float goal_dy = goal.y - bot_pos->y;
  float goal_dz = goal.z - bot_pos->z;
  float goal_hd = hypotf(goal_dx, goal_dz);

  /* Arrived cleanly around the human player */
  float stop_r = 2.1f + (float)(bot_slot & 7u) * 0.25f;
  if (goal_hd < stop_r && fabsf(goal_dy) < 1.8f) {
    cmd->throttle = 0.0f;
    cmd->strafe   = 0.0f;
    cmd->yaw      = -atan2f(goal_dx, goal_dz);
    cmd->pitch    = 0.0f;
    cmd->sprint   = 0;
    cmd->jump     = 0;
    st->stuck_ref_pos = *bot_pos;
    st->stuck_ref_ms  = now_ms;
    InterlockedIncrement(&g_stat_steer);
    return true;
  }

  /* If bot is committed to a wall/railing vault, hold steady forward heading toward
   * the far-side landing point without repathing or strafing so BF1 never bounces it back! */
  if (now_ms < st->vault_until_ms) {
    float vdx = st->vault_target.x - bot_pos->x;
    float vdy = st->vault_target.y - bot_pos->y;
    float vdz = st->vault_target.z - bot_pos->z;
    float vhd = hypotf(vdx, vdz);
    if (vhd < 0.70f && fabsf(vdy) < 1.2f) {
      st->vault_until_ms = 0;
      st->next_repath_ms = now_ms;
    } else {
      cmd->throttle = 1.0f;
      cmd->strafe   = 0.0f;
      cmd->yaw      = -atan2f(vdx, vdz);
      cmd->pitch    = 0.0f;
      cmd->fire     = 0;
      cmd->aim      = 0;
      cmd->sprint   = 0;
      cmd->jump     = (((now_ms / 180u) & 1u) != 0) ? 1u : 0u;
      st->stuck_ref_pos = *bot_pos;
      st->stuck_ref_ms  = now_ms;
      InterlockedIncrement(&g_stat_steer);
      return true;
    }
  }

  /* Check if we need a fresh 3D Detour straight path */
  float gmove = hypotf(goal.x - st->last_goal.x, goal.z - st->last_goal.z) +
                fabsf(goal.y - st->last_goal.y);
  bool need_repath = (st->count <= 0 || st->cur >= st->count ||
                      now_ms >= st->next_repath_ms || gmove > 2.2f);

  if (need_repath) {
    float sp[3] = { bot_pos->x, bot_pos->y, bot_pos->z };
    float ep[3] = { goal.x,     goal.y,     goal.z     };
    float pts[64 * 3];
    uint8_t areas[64];
    uint8_t sflags[64];
    int cnt = 0;

    AcquireSRWLockExclusive(&g_dt_lock);
    bool ok = g_nav_mesh && solve_detour_straight_ex(g_nav_mesh, sp, ep, pts, areas, sflags, 64, &cnt);
    ReleaseSRWLockExclusive(&g_dt_lock);

    if (ok && cnt > 0) {
      st->count = cnt;
      for (int i = 0; i < cnt; ++i) {
        st->waypoints[i].x = pts[i * 3 + 0];
        st->waypoints[i].y = pts[i * 3 + 1];
        st->waypoints[i].z = pts[i * 3 + 2];
        st->areas[i]       = areas[i];
        st->sflags[i]      = sflags[i];
      }
      st->cur            = (cnt > 1) ? 1 : 0;
      st->last_goal      = goal;
      st->next_repath_ms = now_ms + 500u + (uint64_t)(bot_slot % 10u) * 45u;
    } else {
      st->next_repath_ms = now_ms + 600u;
      if (st->count <= 0 || st->cur >= st->count) {
        return false; /* Let native fallback handle completely off-mesh bots */
      }
    }
  }

  /* Advance through reached 3D waypoints (0.55m precision for 1.2m doorways!) */
  while (st->cur + 1 < st->count) {
    const Bf1Vec3 &wp = st->waypoints[st->cur];
    float wx = wp.x - bot_pos->x;
    float wy = wp.y - bot_pos->y;
    float wz = wp.z - bot_pos->z;
    float hd = hypotf(wx, wz);
    if (hd < 0.58f && fabsf(wy) < 1.6f) {
      st->cur++;
      continue;
    }
    /* Skip waypoint if bot already passed it toward the next corner */
    if (hd < 1.25f && fabsf(wy) < 1.6f) {
      const Bf1Vec3 &nx = st->waypoints[st->cur + 1];
      float seg_x = nx.x - wp.x;
      float seg_z = nx.z - wp.z;
      if (wx * seg_x + wz * seg_z < 0.0f) {
        st->cur++;
        continue;
      }
    }
    break;
  }

  const Bf1Vec3 &wp = st->waypoints[st->cur];
  uint8_t cur_area  = st->areas[st->cur];
  uint8_t prev_area = (st->cur > 0) ? st->areas[st->cur - 1] : cur_area;
  uint8_t cur_flag  = st->sflags[st->cur];
  uint8_t prev_flag = (st->cur > 0) ? st->sflags[st->cur - 1] : 0u;

  float dx = wp.x - bot_pos->x;
  float dy = wp.y - bot_pos->y;
  float dz = wp.z - bot_pos->z;
  float hd = hypotf(dx, dz);

  /* Stuck detector: if displacement < 0.50m over 900ms, pulse jump + door-interact + gentle strafe */
  if (st->stuck_ref_ms == 0) {
    st->stuck_ref_pos = *bot_pos;
    st->stuck_ref_ms  = now_ms;
  } else {
    float moved = hypotf(bot_pos->x - st->stuck_ref_pos.x, bot_pos->z - st->stuck_ref_pos.z);
    if (moved > 0.50f) {
      st->stuck_ref_pos = *bot_pos;
      st->stuck_ref_ms  = now_ms;
    } else if (now_ms - st->stuck_ref_ms > 900u) {
      st->stuck_ref_pos     = *bot_pos;
      st->stuck_ref_ms      = now_ms;
      st->jump_until_ms     = now_ms + 220u;
      st->interact_until_ms = now_ms + 260u;
      st->strafe_sign       = -st->strafe_sign;
      st->strafe_until_ms   = now_ms + 420u;
      st->next_repath_ms    = now_ms; /* Force immediate repath */
    }
  }

  /* Exact BF1 yaw & pitch */
  float yaw   = -atan2f(dx, dz);
  float pitch = atan2f(dy, (hd > 0.30f) ? hd : 0.30f);
  if (pitch >  0.35f) pitch =  0.35f;
  if (pitch < -0.35f) pitch = -0.35f;

  bool is_indoor   = (cur_area == BF1_AREA_INDOOR || prev_area == BF1_AREA_INDOOR);
  bool is_offmesh  = ((cur_flag  & DT_STRAIGHTPATH_OFFMESH_CONNECTION) != 0) ||
                     ((prev_flag & DT_STRAIGHTPATH_OFFMESH_CONNECTION) != 0);
  bool is_climb    = (cur_area == BF1_AREA_CLIMB || prev_area == BF1_AREA_CLIMB || is_offmesh);
  bool near_corner = (hd < 1.7f && st->cur + 1 < st->count);

  /* Engage Vault Commit Lock right as the bot reaches an Off-Mesh vault start or steep climb */
  if (is_offmesh && hd < 1.35f) {
    Bf1Vec3 land = (st->cur + 1 < st->count && (cur_flag & DT_STRAIGHTPATH_OFFMESH_CONNECTION))
                       ? st->waypoints[st->cur + 1]
                       : wp;
    st->vault_target   = land;
    st->vault_until_ms = now_ms + 1450u;
    if (st->cur + 1 < st->count) st->cur++;
  }

  cmd->throttle = 1.0f;
  cmd->strafe   = (now_ms < st->strafe_until_ms) ? (st->strafe_sign * 0.65f) : 0.0f;
  cmd->yaw      = yaw;
  cmd->pitch    = pitch;
  cmd->fire     = 0;
  cmd->aim      = 0;

  /* Turn off sprint indoors or right before a corner/doorway so bots turn on a dime */
  cmd->sprint   = (!is_indoor && !near_corner && goal_hd > 4.5f && now_ms >= st->strafe_until_ms) ? 1u : 0u;

  /* BF1 vaulting/climbing edge-triggers on EIAJump press while walking into a wall or railing.
   * Pulse jump every ~180ms while crossing an Off-Mesh vault link or Climb area so BF1 catches
   * the rising edge right as the soldier contacts the wall/railing! */
  bool want_vault = (is_climb && hd < 2.4f) || (hd < 1.6f && dy > 0.45f) || (now_ms < st->jump_until_ms);
  bool jump_pulse = ((now_ms / 160u) & 1u) != 0;
  cmd->jump       = (want_vault && jump_pulse) ? 1u : 0u;

  /* Auto-interact to push open closed doors when entering/moving indoors or recovering from stuck */
  bool door_crossing = (cur_area != prev_area && hd < 1.8f);
  if (door_crossing || now_ms < st->interact_until_ms) {
    bf1_hal_input_set_bool(bot_slot, BF1_EIA_INTERACT, true);
  }

  InterlockedIncrement(&g_stat_steer);
  if (is_indoor) InterlockedIncrement(&g_stat_steer_in);
  return true;
}

void bf1_detour_nav_get_stats(Bf1DetourNavStats *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  AcquireSRWLockShared(&g_dt_lock);
  out->loaded     = (g_nav_mesh != nullptr);
  out->tile_count = g_tile_count;
  ReleaseSRWLockShared(&g_dt_lock);
  out->hits         = (int32_t)InterlockedCompareExchange(&g_stat_hits, 0, 0);
  out->rally_hits   = (int32_t)InterlockedCompareExchange(&g_stat_rally, 0, 0);
  out->fallbacks    = (int32_t)InterlockedCompareExchange(&g_stat_fb, 0, 0);
  out->steer_hits   = (int32_t)InterlockedCompareExchange(&g_stat_steer, 0, 0);
  out->steer_indoor = (int32_t)InterlockedCompareExchange(&g_stat_steer_in, 0, 0);
  out->total_us     = (int64_t)__atomic_load_n(&g_stat_us, __ATOMIC_RELAXED);
  out->rally_active = bf1_detour_nav_is_rally_active();
}

} // extern "C"
