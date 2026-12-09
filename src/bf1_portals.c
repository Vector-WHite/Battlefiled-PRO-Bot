#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include "bf1_portals.h"
#include "bf1_detour_nav.h"
#include "bf1_hal.h"
#include "bf1_perf_lod.h"
#include "hpa_nav_core.h"

typedef SHORT (WINAPI *PFN_GetAsyncKeyState)(int vKey);

static bool             g_editor_enabled = true;
static SRWLOCK          g_portal_lock    = SRWLOCK_INIT;
static Bf1PortalTable   g_table;
static Bf1Addr          g_active_grid    = 0;
static uint32_t         g_active_serial  = 0;
static volatile LONG    g_worker_started = 0;
static volatile LONG    g_worker_stop    = 0;
static void           (*g_on_change)(void) = NULL;

/* Pending F7 outdoor marker awaiting F8 indoor pair */
static bool             g_has_pending_out = false;
static Bf1Vec3          g_pending_out     = {0};

uint64_t bf1_nav_compute_map_hash(const Bf1NavGridView *gv) {
  if (!gv) return 0ULL;
  uint32_t ix = 0, iz = 0, ic = 0;
  memcpy(&ix, &gv->origin_x, 4);
  memcpy(&iz, &gv->origin_z, 4);
  memcpy(&ic, &gv->cell_size, 4);
  uint64_t k = ((uint64_t)(uint32_t)gv->width << 32) | (uint32_t)gv->height;
  k ^= ((uint64_t)ix << 17) ^ ((uint64_t)iz << 3) ^ ic;
  k *= UINT64_C(0xbf58476d1ce4e5b9);
  return k ^ (k >> 31);
}

int32_t bf1_portals_snap_node(const Bf1NavGridView *gv, float wx, float wy, float wz, int search_radius_cells) {
  if (!gv || !gv->node_y || !gv->node_flags || gv->cell_size <= 0.0f) return -1;
  int cx = (int)floorf((wx - gv->origin_x) / gv->cell_size + 0.5f);
  int cz = (int)floorf((wz - gv->origin_z) / gv->cell_size + 0.5f);
  if (search_radius_cells < 1) search_radius_cells = 3;

  int32_t best = -1;
  float best_d2 = FLT_MAX;

  for (int dz = -search_radius_cells; dz <= search_radius_cells; ++dz) {
    int gz = cz + dz;
    if (gz < 0 || gz >= gv->height) continue;
    for (int dx = -search_radius_cells; dx <= search_radius_cells; ++dx) {
      int gx = cx + dx;
      if (gx < 0 || gx >= gv->width) continue;
      float nx = gv->origin_x + (float)gx * gv->cell_size;
      float nz = gv->origin_z + (float)gz * gv->cell_size;
      float h2 = (nx - wx) * (nx - wx) + (nz - wz) * (nz - wz);
      int32_t base = (gz * gv->width + gx) * HPA_LAYERS;
      for (int l = 0; l < HPA_LAYERS; ++l) {
        int32_t nid = base + l;
        if ((gv->node_flags[nid] & 1u) == 0) continue;
        float dy = gv->node_y[nid] - wy;
        if (fabsf(dy) > 2.5f) continue;
        float d2 = h2 + dy * dy * 4.0f;
        if (d2 < best_d2) {
          best_d2 = d2;
          best = nid;
        }
      }
    }
  }
  return best;
}

static bool build_portal_csv_path(uint64_t map_hash, wchar_t *out, size_t cap) {
  const wchar_t *data_dir = bf1_hal_data_dir();
  if (!data_dir || !data_dir[0]) return false;
  wchar_t pdir[4096];
  _snwprintf(pdir, 4096, L"%lsportals\\", data_dir);
  pdir[4095] = 0;
  CreateDirectoryW(data_dir, NULL);
  CreateDirectoryW(pdir, NULL);
  if (map_hash) {
    _snwprintf(out, cap, L"%lsportals_%08llx.csv", pdir, (unsigned long long)(map_hash & 0xffffffffULL));
  } else {
    _snwprintf(out, cap, L"%lsportals_pending.csv", pdir);
  }
  out[cap - 1] = 0;
  return true;
}

static void resnap_all_locked(const Bf1NavGridView *gv) {
  if (!gv) return;
  for (uint32_t i = 0; i < g_table.count; ++i) {
    Bf1PortalLink *p = &g_table.links[i];
    p->out_node = bf1_portals_snap_node(gv, p->out_x, p->out_y, p->out_z, 4);
    p->in_node  = bf1_portals_snap_node(gv, p->in_x,  p->in_y,  p->in_z,  4);
    float dx = p->in_x - p->out_x;
    float dy = p->in_y - p->out_y;
    float dz = p->in_z - p->out_z;
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    p->cost = (dist > 0.5f) ? dist : 1.0f;
  }
}

bool bf1_portals_save_csv(const wchar_t *csv_path) {
  if (!csv_path || !csv_path[0]) return false;
  Bf1PortalTable snap;
  bf1_portals_get_snapshot(&snap);

  FILE *f = _wfopen(csv_path, L"wb");
  if (!f) return false;
  fprintf(f, "# BF1 Pro Bot Custom Indoor/Outdoor Portals (map_hash=%08llx)\n",
          (unsigned long long)(snap.map_hash & 0xffffffffULL));
  fprintf(f, "# out_x,out_y,out_z,in_x,in_y,in_z,bidirectional\n");
  for (uint32_t i = 0; i < snap.count; ++i) {
    const Bf1PortalLink *p = &snap.links[i];
    fprintf(f, "%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u\n",
            p->out_x, p->out_y, p->out_z,
            p->in_x,  p->in_y,  p->in_z,
            (unsigned)p->bidirectional);
  }
  fclose(f);
  return true;
}

bool bf1_portals_load_csv(const wchar_t *csv_path, const Bf1NavGridView *gv_or_null) {
  if (!csv_path || !csv_path[0]) return false;
  FILE *f = _wfopen(csv_path, L"rb");
  if (!f) return false;

  Bf1PortalLink tmp[BF1_MAX_CUSTOM_PORTALS];
  uint32_t n = 0;
  char line[256];
  while (fgets(line, sizeof(line), f) && n < BF1_MAX_CUSTOM_PORTALS) {
    if (line[0] == '#' || line[0] == '\r' || line[0] == '\n') continue;
    float ox, oy, oz, ix, iy, iz;
    unsigned bi = 1u;
    int got = sscanf(line, "%f,%f,%f,%f,%f,%f,%u", &ox, &oy, &oz, &ix, &iy, &iz, &bi);
    if (got >= 6 && isfinite(ox) && isfinite(oy) && isfinite(oz) &&
        isfinite(ix) && isfinite(iy) && isfinite(iz)) {
      Bf1PortalLink *p = &tmp[n++];
      memset(p, 0, sizeof(*p));
      p->out_x = ox; p->out_y = oy; p->out_z = oz;
      p->in_x  = ix; p->in_y  = iy; p->in_z  = iz;
      p->out_node = -1;
      p->in_node  = -1;
      p->bidirectional = (bi != 0) ? 1u : 0u;
    }
  }
  fclose(f);

  AcquireSRWLockExclusive(&g_portal_lock);
  g_table.count = n;
  if (n > 0) memcpy(g_table.links, tmp, (size_t)n * sizeof(Bf1PortalLink));
  if (gv_or_null) {
    g_table.map_hash = bf1_nav_compute_map_hash(gv_or_null);
    resnap_all_locked(gv_or_null);
  }
  g_table.version++;
  ReleaseSRWLockExclusive(&g_portal_lock);
  return true;
}

void bf1_portals_sync_grid(const Bf1NavGridView *gv) {
  if (!gv) return;
  uint64_t mh = bf1_nav_compute_map_hash(gv);

  AcquireSRWLockShared(&g_portal_lock);
  bool same = (g_table.map_hash == mh && g_active_grid == gv->grid_ptr && g_active_serial == gv->serial);
  ReleaseSRWLockShared(&g_portal_lock);
  if (same) return;

  /* Preserve any solo-recorded portals (when map_hash was 0) and promote them to this map */
  Bf1PortalLink pending[BF1_MAX_CUSTOM_PORTALS];
  uint32_t pending_n = 0;
  AcquireSRWLockExclusive(&g_portal_lock);
  if (g_table.map_hash == 0 && g_table.count > 0) {
    pending_n = g_table.count;
    memcpy(pending, g_table.links, (size_t)pending_n * sizeof(Bf1PortalLink));
  }
  g_table.map_hash = mh;
  g_table.count    = 0;
  g_active_grid    = gv->grid_ptr;
  g_active_serial  = gv->serial;
  g_table.version++;
  ReleaseSRWLockExclusive(&g_portal_lock);

  wchar_t csv[4096];
  bool has_csv = build_portal_csv_path(mh, csv, 4096);
  if (has_csv) {
    bf1_portals_load_csv(csv, gv);
  }
  if (pending_n > 0) {
    AcquireSRWLockExclusive(&g_portal_lock);
    for (uint32_t i = 0; i < pending_n && g_table.count < BF1_MAX_CUSTOM_PORTALS; ++i) {
      g_table.links[g_table.count++] = pending[i];
    }
    resnap_all_locked(gv);
    g_table.version++;
    ReleaseSRWLockExclusive(&g_portal_lock);
    if (has_csv) bf1_portals_save_csv(csv);
  }
}

void bf1_portals_get_snapshot(Bf1PortalTable *out) {
  if (!out) return;
  AcquireSRWLockShared(&g_portal_lock);
  *out = g_table;
  ReleaseSRWLockShared(&g_portal_lock);
}

uint32_t bf1_portals_version(void) {
  AcquireSRWLockShared(&g_portal_lock);
  uint32_t v = g_table.version;
  ReleaseSRWLockShared(&g_portal_lock);
  return v;
}

bool bf1_portals_add(const Bf1NavGridView *gv,
                     Bf1Vec3 outdoor_pos, Bf1Vec3 indoor_pos,
                     bool bidirectional) {
  AcquireSRWLockExclusive(&g_portal_lock);
  if (g_table.count >= BF1_MAX_CUSTOM_PORTALS) {
    ReleaseSRWLockExclusive(&g_portal_lock);
    return false;
  }
  Bf1PortalLink *p = &g_table.links[g_table.count++];
  memset(p, 0, sizeof(*p));
  p->out_x = outdoor_pos.x; p->out_y = outdoor_pos.y; p->out_z = outdoor_pos.z;
  p->in_x  = indoor_pos.x;  p->in_y  = indoor_pos.y;  p->in_z  = indoor_pos.z;
  p->bidirectional = bidirectional ? 1u : 0u;
  if (gv) {
    g_table.map_hash = bf1_nav_compute_map_hash(gv);
    p->out_node = bf1_portals_snap_node(gv, p->out_x, p->out_y, p->out_z, 4);
    p->in_node  = bf1_portals_snap_node(gv, p->in_x,  p->in_y,  p->in_z,  4);
  } else {
    p->out_node = -1;
    p->in_node  = -1;
  }
  float dx = p->in_x - p->out_x, dy = p->in_y - p->out_y, dz = p->in_z - p->out_z;
  float dist = sqrtf(dx * dx + dy * dy + dz * dz);
  p->cost = (dist > 0.5f) ? dist : 1.0f;
  g_table.version++;
  uint64_t mh = g_table.map_hash;
  ReleaseSRWLockExclusive(&g_portal_lock);

  wchar_t csv[4096];
  if (build_portal_csv_path(mh, csv, 4096)) {
    bf1_portals_save_csv(csv);
  }
  if (g_on_change) g_on_change();
  return true;
}

bool bf1_portals_undo(void) {
  AcquireSRWLockExclusive(&g_portal_lock);
  if (g_table.count == 0) {
    ReleaseSRWLockExclusive(&g_portal_lock);
    return false;
  }
  g_table.count--;
  g_table.version++;
  uint64_t mh = g_table.map_hash;
  ReleaseSRWLockExclusive(&g_portal_lock);

  wchar_t csv[4096];
  if (build_portal_csv_path(mh, csv, 4096)) {
    bf1_portals_save_csv(csv);
  }
  if (g_on_change) g_on_change();
  return true;
}

void bf1_portals_set_on_change(void (*cb)(void)) {
  g_on_change = cb;
}

/* ================= In-Game F7 / F8 / F9 / F10 Hotkey Recorder ================= */

static bool read_local_player_pos(Bf1Vec3 *out_pos) {
  const Bf1SoldierSnap *snap = bf1_perf_snap_acquire();
  bool ok = snap && snap->has_local &&
            isfinite(snap->local_pos.x) && isfinite(snap->local_pos.y) && isfinite(snap->local_pos.z);
  if (ok) *out_pos = snap->local_pos;
  bf1_perf_snap_release();
  return ok;
}

static DWORD WINAPI portal_editor_worker(LPVOID unused) {
  (void)unused;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

  /* Resolve GetAsyncKeyState dynamically so static imports stay KERNEL32 + ucrtbase only */
  HMODULE u32 = GetModuleHandleW(L"user32.dll");
  if (!u32) u32 = LoadLibraryW(L"user32.dll");
  PFN_GetAsyncKeyState fn_key = u32 ? (PFN_GetAsyncKeyState)(void (*)(void))GetProcAddress(u32, "GetAsyncKeyState") : NULL;
  if (!fn_key) return 0;

  bool prev_f6 = false, prev_f7 = false, prev_f8 = false, prev_f9 = false, prev_f10 = false;

  while (InterlockedCompareExchange(&g_worker_stop, 0, 0) == 0) {
    Sleep(50);
    if (!bf1_hal_is_ready()) continue;

    /* F6: Toggle Rally All Bots to Player (always active regardless of portal editor flag) */
    bool f6 = (fn_key(VK_F6) & 0x8000) != 0;
    if (f6 && !prev_f6) {
      bool on = bf1_detour_nav_toggle_rally();
      if (on) {
        Beep(1047, 65);
        Beep(1568, 85); /* Rising high double beep: Rally ON (all bots -> player) */
      } else {
        Beep(523, 120); /* Low single beep: Rally OFF */
      }
    }
    prev_f6 = f6;

    if (!g_editor_enabled) continue;

    bool f7  = (fn_key(VK_F7)  & 0x8000) != 0;
    bool f8  = (fn_key(VK_F8)  & 0x8000) != 0;
    bool f9  = (fn_key(VK_F9)  & 0x8000) != 0;
    bool f10 = (fn_key(VK_F10) & 0x8000) != 0;

    if (f7 && !prev_f7) {
      Bf1Vec3 pos;
      if (read_local_player_pos(&pos)) {
        g_pending_out = pos;
        g_has_pending_out = true;
        Beep(880, 60); /* Single mid tone: Outdoor A recorded */
      }
    }
    if (f8 && !prev_f8 && g_has_pending_out) {
      Bf1Vec3 in_pos;
      if (read_local_player_pos(&in_pos)) {
        Bf1NavGridView gv;
        Bf1NavGridView *gvp = NULL;
        AcquireSRWLockShared(&g_portal_lock);
        Bf1Addr cur_grid = g_active_grid;
        ReleaseSRWLockShared(&g_portal_lock);
        if (cur_grid && bf1_hal_read_navgrid(cur_grid, &gv)) {
          gvp = &gv;
        }
        if (bf1_portals_add(gvp, g_pending_out, in_pos, true)) {
          g_has_pending_out = false;
          Beep(1175, 50);
          Beep(1568, 70); /* Rising double tone: Portal A <-> B saved! */
        }
      }
    }
    if (f9 && !prev_f9) {
      if (bf1_portals_undo()) {
        Beep(440, 100); /* Low tone: Undid last portal */
      }
    }
    if (f10 && !prev_f10) {
      if (g_on_change) g_on_change();
      Beep(1320, 80); /* Confirm tone: Flow Field cache reloaded */
    }

    prev_f7 = f7; prev_f8 = f8; prev_f9 = f9; prev_f10 = f10;
  }
  return 0;
}

void bf1_portals_init(const Bf1ProBotConfig *cfg) {
  g_editor_enabled = cfg ? cfg->enable_portal_editor : true;
  AcquireSRWLockExclusive(&g_portal_lock);
  memset(&g_table, 0, sizeof(g_table));
  g_active_grid = 0;
  g_active_serial = 0;
  ReleaseSRWLockExclusive(&g_portal_lock);
  g_has_pending_out = false;
}

void bf1_portals_start_editor(void) {
  /* Always start hotkey thread so F6 rally works even if portal editor is off */
  if (InterlockedCompareExchange(&g_worker_started, 1, 0) != 0) return;
  InterlockedExchange(&g_worker_stop, 0);
  HANDLE h = CreateThread(NULL, 0, portal_editor_worker, NULL, 0, NULL);
  if (h) CloseHandle(h);
}

void bf1_portals_shutdown(void) {
  InterlockedExchange(&g_worker_stop, 1);
}
