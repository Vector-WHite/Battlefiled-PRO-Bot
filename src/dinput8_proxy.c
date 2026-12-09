#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>
#include "bf1_hal.h"
#include "bf1_config.h"
#include "bf1_perf_lod.h"
#include "bf1_nav_dump.h"
#include "bf1_hpa_nav.h"
#include "bf1_flow_nav.h"
#include "bf1_detour_nav.h"
#include "bf1_nav_router.h"
#include "bf1_portals.h"
#include "bf1_zone_map.h"
#include "bf1_suppress.h"

typedef HRESULT (WINAPI *PFN_DirectInput8Create)(HINSTANCE, DWORD, const IID *, LPVOID *, LPUNKNOWN);
typedef void *(WINAPI *PFN_GetdfDIJoystick)(void);
typedef HRESULT (WINAPI *PFN_DllCanUnloadNow)(void);
typedef HRESULT (WINAPI *PFN_DllGetClassObject)(const IID *, const IID *, LPVOID *);
typedef HRESULT (WINAPI *PFN_DllRegisterServer)(void);
typedef HRESULT (WINAPI *PFN_DllUnregisterServer)(void);

#define HAL_PATH_CAP 4096

static HMODULE   g_self = NULL;
static HMODULE   g_real = NULL;
static INIT_ONCE g_real_once = INIT_ONCE_STATIC_INIT;
static LONG      g_started = 0;
static SRWLOCK   g_log_lock = SRWLOCK_INIT;
static WCHAR     g_base_dir[HAL_PATH_CAP];
static WCHAR     g_data_dir[HAL_PATH_CAP];
static WCHAR     g_log_path[HAL_PATH_CAP];
static WCHAR     g_ini_path[HAL_PATH_CAP];
static WCHAR     g_mod_path[HAL_PATH_CAP];

static void hlog(const char *fmt, ...) {
  char buf[1024];
  SYSTEMTIME st;
  GetLocalTime(&st);
  int n = snprintf(buf, sizeof(buf) - 2, "[%02u:%02u:%02u.%03u pid=%lu] ",
                   st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());
  if (n < 0) n = 0;
  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(buf + n, sizeof(buf) - (size_t)n - 2, fmt, ap);
  va_end(ap);
  size_t total = (m > 0 && (size_t)(n + m) < sizeof(buf) - 2) ? (size_t)(n + m) : (size_t)n;
  buf[total++] = '\r';
  buf[total++] = '\n';
  buf[total] = '\0';

  AcquireSRWLockExclusive(&g_log_lock);
  if (g_log_path[0]) {
    HANDLE h = CreateFileW(g_log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
      DWORD written = 0;
      WriteFile(h, buf, (DWORD)total, &written, NULL);
      CloseHandle(h);
    }
  } else {
    OutputDebugStringA(buf);
  }
  ReleaseSRWLockExclusive(&g_log_lock);
}

static bool init_paths(void) {
  DWORD n = GetModuleFileNameW(g_self, g_base_dir, HAL_PATH_CAP);
  if (n == 0 || n >= HAL_PATH_CAP) return false;
  while (n > 0 && g_base_dir[n - 1] != L'\\' && g_base_dir[n - 1] != L'/') --n;
  g_base_dir[n] = 0;

  _snwprintf(g_data_dir, HAL_PATH_CAP, L"%lsbf1_pro_bot_data\\", g_base_dir);
  g_data_dir[HAL_PATH_CAP - 1] = 0;

  WCHAR logs_dir[HAL_PATH_CAP], dumps_dir[HAL_PATH_CAP];
  _snwprintf(logs_dir,  HAL_PATH_CAP, L"%lslogs\\",     g_data_dir);
  _snwprintf(dumps_dir, HAL_PATH_CAP, L"%lsnavdumps\\", g_data_dir);
  logs_dir[HAL_PATH_CAP - 1]  = 0;
  dumps_dir[HAL_PATH_CAP - 1] = 0;

  CreateDirectoryW(g_data_dir, NULL);
  CreateDirectoryW(logs_dir,   NULL);
  CreateDirectoryW(dumps_dir,  NULL);

  _snwprintf(g_log_path, HAL_PATH_CAP, L"%lsbf1_pro_bot.log", logs_dir);
  _snwprintf(g_ini_path, HAL_PATH_CAP, L"%lsbf1_pro_bot.ini", g_base_dir);
  _snwprintf(g_mod_path, HAL_PATH_CAP, L"%lsbf1bot.dll",      g_base_dir);
  g_log_path[HAL_PATH_CAP - 1] = 0;
  g_ini_path[HAL_PATH_CAP - 1] = 0;
  g_mod_path[HAL_PATH_CAP - 1] = 0;
  return true;
}

/* ================= Foundation Module Callback Wiring ================= */

static bool cb_combat_scan(Bf1Addr player, uint32_t bot_idx,
                           const Bf1Vec3 *origin, const Bf1Vec3 *eye, float heading,
                           uintptr_t *out_ret, void *user_data) {
  (void)player; (void)eye; (void)heading; (void)user_data;
  if (bf1_suppress_is_set(BF1_SUPPRESS_COMBAT_SCAN)) {
    bf1_hal_clear_combat_state(bot_idx);
    if (out_ret) *out_ret = 0;
    return false;
  }
  if (bf1_perf_lod_should_skip_scan(bot_idx, origin)) {
    if (out_ret) *out_ret = 0;
    return false;
  }
  return true;
}

static bool cb_raycast(const Bf1Vec3 *from, const Bf1Vec3 *to,
                       Bf1Addr owner, Bf1Addr target, float tolerance,
                       uint64_t *out_key, bool *out_clear, void *user_data) {
  (void)tolerance; (void)user_data;
  if (bf1_suppress_is_set(BF1_SUPPRESS_RAYCAST)) {
    if (out_key)   *out_key   = 0;
    if (out_clear) *out_clear = false;
    return true;
  }
  return bf1_perf_ray_lookup(from, to, owner, target, out_key, out_clear);
}

static void cb_raycast_post(uint64_t key, bool clear, void *user_data) {
  (void)user_data;
  bf1_perf_ray_store(key, clear);
}

static bool cb_nav_init(Bf1Addr query, Bf1Addr filter,
                        float sx, float sy, float sz,
                        float gx, float gy, float gz,
                        int32_t *out_ret, void *user_data) {
  (void)filter; (void)sx; (void)sy; (void)sz;
  (void)gx; (void)gy; (void)gz; (void)user_data;
  if (bf1_suppress_is_set(BF1_SUPPRESS_INFANTRY_NAV)) {
    if (out_ret) *out_ret = 0;
    return false;
  }
  bf1_nav_dump_maybe_capture(query);
  Bf1Addr grid = bf1_hal_read_ptr(query);
  if (grid) {
    bf1_zone_sync_grid_async(grid, bf1_hal_read_u32(grid + 0x70u));
  }
  return true;
}

static bool cb_nav_step(Bf1Addr query, int32_t max_nodes, double max_ms,
                        int32_t *out_state, void *user_data) {
  (void)max_nodes; (void)max_ms; (void)user_data;
  if (bf1_suppress_is_set(BF1_SUPPRESS_INFANTRY_NAV)) {
    if (out_state) *out_state = -1;
    return true;
  }
  return bf1_nav_router_try_step(query, BF1_NAV_INTENT_MACRO_OBJECTIVE, out_state);
}

static bool cb_veh_nav_init(Bf1Addr query, Bf1Addr filter,
                            float sx, float sy, float sz,
                            float gx, float gy, float gz,
                            int32_t *out_ret, void *user_data) {
  (void)query; (void)filter; (void)sx; (void)sy; (void)sz;
  (void)gx; (void)gy; (void)gz; (void)user_data;
  if (bf1_suppress_is_set(BF1_SUPPRESS_VEHICLE_NAV)) {
    if (out_ret) *out_ret = 0;
    return false;
  }
  return true;
}

static bool cb_veh_nav_step(Bf1Addr query, int32_t max_nodes, double max_ms,
                            int32_t *out_state, void *user_data) {
  (void)max_nodes; (void)max_ms; (void)user_data;
  if (bf1_suppress_is_set(BF1_SUPPRESS_VEHICLE_NAV)) {
    if (out_state) *out_state = -1;
    return true;
  }
  return bf1_nav_router_try_step(query, BF1_NAV_INTENT_VEHICLE, out_state);
}

static bool cb_objective_goal(Bf1Addr player, int32_t *out_goal, void *user_data) {
  (void)player; (void)user_data;
  if (bf1_suppress_is_set(BF1_SUPPRESS_OBJECTIVE_GOAL)) {
    if (out_goal) *out_goal = -1;
    return false;
  }
  return true;
}

static bool cb_supply_begin(Bf1Addr task, uint32_t bot, void *user_data) {
  (void)task; (void)bot; (void)user_data;
  return !bf1_suppress_is_set(BF1_SUPPRESS_SUPPLY);
}

static bool cb_tank_claim(const char *const *keys, uint32_t count, uint32_t team, uint32_t seat,
                          const char **out_key, void *user_data) {
  (void)keys; (void)count; (void)team; (void)seat; (void)user_data;
  if (bf1_suppress_is_set(BF1_SUPPRESS_VEHICLE_CLAIM)) {
    if (out_key) *out_key = NULL;
    return false;
  }
  return true;
}

static bool cb_board_snapshot(Bf1Addr entity, Bf1Addr snapshot_out,
                              const char *model_or_null, void *user_data) {
  (void)entity; (void)snapshot_out; (void)user_data;
  /* Pre-check: if vehicle claiming/boarding is suppressed globally, block all on-foot boarding */
  if (!model_or_null) {
    return !bf1_suppress_is_set(BF1_SUPPRESS_VEHICLE_CLAIM);
  }
  /* Post-check: if fixed weapons are suppressed, reject any fixed/stationary weapon model */
  if (bf1_suppress_is_set(BF1_SUPPRESS_FIXED_WEAPONS)) {
    if (bf1_hal_fixed_weapon_kind(model_or_null) != 0u) {
      return false;
    }
  }
  return true;
}

/* Optional extension hooks: define these in upper-level AI modules to plug in
 * without modifying dinput8_proxy.c. */
__attribute__((weak)) void bf1_ai_on_attach(void) {}
__attribute__((weak)) void bf1_ai_on_detach(void) {}

static void get_host_exe_name(char *out, size_t cap) {
  WCHAR exe[HAL_PATH_CAP];
  DWORD n = GetModuleFileNameW(NULL, exe, HAL_PATH_CAP);
  if (n == 0 || n >= HAL_PATH_CAP) {
    snprintf(out, cap, "unknown");
    return;
  }
  const WCHAR *base = exe + n;
  while (base > exe && base[-1] != L'\\' && base[-1] != L'/') --base;
  snprintf(out, cap, "%ls", base);
}

static DWORD WINAPI stats_watchdog_worker(LPVOID unused) {
  (void)unused;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  for (;;) {
    Sleep(30000);
    if (!bf1_hal_is_ready()) break;
    Bf1PerfMetrics pm;
    bf1_perf_drain_metrics(&pm);
    Bf1HpaNavStats hs;
    bf1_hpa_nav_get_stats(&hs);
    Bf1FlowNavStats fs;
    bf1_flow_nav_get_stats(&fs);
    Bf1DetourNavStats ds;
    bf1_detour_nav_get_stats(&ds);
    Bf1PortalTable pt;
    bf1_portals_get_snapshot(&pt);
    Bf1ZoneStats zs;
    bf1_zone_get_stats(&zs);
    int32_t active = bf1_perf_active_count();
    unsigned intact = bf1_hal_verify_hooks();
    int64_t hpa_avg_us    = (hs.hits > 0) ? (hs.total_us / hs.hits) : 0;
    int64_t flow_avg_us   = (fs.hits > 0) ? (fs.total_us / fs.hits) : 0;
    int64_t detour_avg_us = (ds.hits > 0) ? (ds.total_us / ds.hits) : 0;
    hlog("stats mode=%s active=%d scan_skips=%d ray_hits=%d ray_misses=%d "
         "detour=%d(t=%d,r=%d,st=%d,in=%d,on=%d)/%lldus hpa=%d/%lldus flow=%d(b=%d,c=%d,dh=%d,ds=%d)/%lldus "
         "portals=%u zones(in=%u,dr=%u,rf=%u,d=%d) suppress=0x%x hooks=%u",
         bf1_nav_mode_name(bf1_config_get()->nav_mode),
         active, pm.scan_skips, pm.ray_hits, pm.ray_misses,
         ds.hits, ds.tile_count, ds.rally_hits, ds.steer_hits, ds.steer_indoor,
         (int)ds.rally_active, (long long)detour_avg_us,
         hs.hits, (long long)hpa_avg_us,
         fs.hits, fs.cache_builds, fs.cache_hits, fs.disk_hits, fs.disk_saves, (long long)flow_avg_us,
         pt.count, zs.indoor_nodes, zs.doorway_nodes, zs.roof_nodes, (int)zs.loaded_from_disk,
         bf1_suppress_get_mask(), intact);
  }
  return 0;
}

static void on_portals_changed(void) {
  bf1_flow_nav_invalidate_cache();
  bf1_zone_invalidate();
}

static DWORD WINAPI hal_attach_worker(LPVOID arg) {
  HMODULE mod = (HMODULE)arg;
  Bf1Addr game_base = (Bf1Addr)GetModuleHandleW(NULL);

  bf1_hal_set_base_dir(g_base_dir);
  bf1_hal_set_data_dir(g_data_dir);

  Bf1ProBotConfig cfg;
  bool ini_loaded = bf1_config_load_ini(&cfg, g_ini_path);
  bf1_config_set(&cfg);

  if (mod) {
    for (int attempt = 0; attempt < 40; ++attempt) {
      if (bf1_hal_init(game_base, (Bf1Addr)mod) && bf1_hal_mod_version() != BF1_MOD_UNKNOWN) {
        break;
      }
      Sleep(250);
    }
  } else {
    bf1_hal_init(game_base, 0);
  }

  bf1_perf_init(&cfg);
  bf1_nav_dump_init(&cfg);
  bf1_portals_init(&cfg);
  bf1_zone_init(&cfg);
  bf1_portals_set_on_change(on_portals_changed);
  bf1_nav_router_init(&cfg);
  bf1_suppress_init(&cfg);

  Bf1HookCallbacks cbs = {
    .on_combat_scan    = cb_combat_scan,
    .on_raycast        = cb_raycast,
    .on_raycast_post   = cb_raycast_post,
    .on_nav_init       = cb_nav_init,
    .on_nav_step       = cb_nav_step,
    .on_veh_nav_init   = cb_veh_nav_init,
    .on_veh_nav_step   = cb_veh_nav_step,
    .on_objective_goal = cb_objective_goal,
    .on_supply_begin   = cb_supply_begin,
    .on_tank_claim     = cb_tank_claim,
    .on_board_snapshot = cb_board_snapshot,
    .user_data         = NULL
  };
  bf1_hal_set_callbacks(&cbs);

  Bf1ModVersion ver = bf1_hal_mod_version();
  hlog("bf1_pro_bot attached game=%p mod=%p version=%d ini=%d nav_mode=%s lod=%d ray=%d smooth=%d crowd=%d dump=%d suppress=0x%x",
       (void *)game_base, (void *)mod, (int)ver, (int)ini_loaded,
       bf1_nav_mode_name(cfg.nav_mode),
       (int)cfg.enable_multibot_lod, (int)cfg.enable_ray_cache,
       (int)cfg.hpa_nav_smoothing, (int)cfg.hpa_nav_crowd_spread,
       (int)cfg.dump_navgrid, bf1_suppress_get_mask());

  if (ver != BF1_MOD_UNKNOWN) {
    bool ok = bf1_hal_install_mod_hooks();
    hlog("bf1_pro_bot mod_hooks installed=%d intact=%u", (int)ok, bf1_hal_verify_hooks());
    if (ok) {
      bf1_perf_start_worker();
      bf1_portals_start_editor();
      HANDLE wth = CreateThread(NULL, 0, stats_watchdog_worker, NULL, 0, NULL);
      if (wth) CloseHandle(wth);
    }
  } else {
    hlog("bf1_pro_bot running in standalone bf1.exe HAL mode");
  }

  bf1_ai_on_attach();
  return 0;
}

static void init_proxy(void) {
  if (InterlockedExchange(&g_started, 1) != 0) return;
  init_paths();

  HMODULE pinned = NULL;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                     (LPCWSTR)g_self, &pinned);

  char exe_name[128];
  get_host_exe_name(exe_name, sizeof(exe_name));
  hlog("bf1_pro_bot dinput8 proxy init exe=%s", exe_name);
  HMODULE mod = LoadLibraryW(g_mod_path);
  if (!mod || mod == g_self) {
    hlog("adjacent bf1bot.dll not present (err=%lu); initializing standalone bf1.exe HAL",
         GetLastError());
    mod = NULL;
  }
  HANDLE th = CreateThread(NULL, 0, hal_attach_worker, mod, 0, NULL);
  if (th) CloseHandle(th);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
  (void)reserved;
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(hinst);
    g_self = (HMODULE)hinst;
    init_proxy();
  } else if (reason == DLL_PROCESS_DETACH) {
    bf1_ai_on_detach();
    bf1_portals_shutdown();
    bf1_zone_shutdown();
    bf1_perf_shutdown();
    bf1_nav_router_shutdown();
    bf1_hal_shutdown();
  }
  return TRUE;
}

/* ================= System32 dinput8.dll Export Forwarding ================= */

static BOOL CALLBACK init_real(PINIT_ONCE once, PVOID arg, PVOID *context) {
  (void)once; (void)arg; (void)context;
  WCHAR path[MAX_PATH];
  UINT n = GetSystemDirectoryW(path, MAX_PATH);
  if (!n || n + 14 >= MAX_PATH) return FALSE;
  if (path[n - 1] == L'\\') --n;
  wcscpy(path + n, L"\\dinput8.dll");
  g_real = LoadLibraryW(path);
  if (g_real == g_self) g_real = NULL;
  return g_real != NULL;
}

static HMODULE real_dinput8(void) {
  return InitOnceExecuteOnce(&g_real_once, init_real, NULL, NULL) ? g_real : NULL;
}

HRESULT WINAPI DirectInput8Create(HINSTANCE hinst, DWORD dwVersion, const IID *riidltf,
                                  LPVOID *ppvOut, LPUNKNOWN punkOuter) {
  HMODULE r = real_dinput8();
  if (!r) return E_FAIL;
  PFN_DirectInput8Create f = (PFN_DirectInput8Create)(void (*)(void))GetProcAddress(r, "DirectInput8Create");
  return f ? f(hinst, dwVersion, riidltf, ppvOut, punkOuter) : E_FAIL;
}

void *WINAPI GetdfDIJoystick(void) {
  HMODULE r = real_dinput8();
  if (!r) return NULL;
  PFN_GetdfDIJoystick f = (PFN_GetdfDIJoystick)(void (*)(void))GetProcAddress(r, "GetdfDIJoystick");
  return f ? f() : NULL;
}

HRESULT WINAPI DllCanUnloadNow(void) {
  HMODULE r = real_dinput8();
  if (!r) return S_FALSE;
  PFN_DllCanUnloadNow f = (PFN_DllCanUnloadNow)(void (*)(void))GetProcAddress(r, "DllCanUnloadNow");
  return f ? f() : S_FALSE;
}

HRESULT WINAPI DllGetClassObject(const IID *rclsid, const IID *riid, LPVOID *ppv) {
  HMODULE r = real_dinput8();
  if (!r) return E_FAIL;
  PFN_DllGetClassObject f = (PFN_DllGetClassObject)(void (*)(void))GetProcAddress(r, "DllGetClassObject");
  return f ? f(rclsid, riid, ppv) : E_FAIL;
}

HRESULT WINAPI DllRegisterServer(void) {
  HMODULE r = real_dinput8();
  if (!r) return E_FAIL;
  PFN_DllRegisterServer f = (PFN_DllRegisterServer)(void (*)(void))GetProcAddress(r, "DllRegisterServer");
  return f ? f() : E_FAIL;
}

HRESULT WINAPI DllUnregisterServer(void) {
  HMODULE r = real_dinput8();
  if (!r) return E_FAIL;
  PFN_DllUnregisterServer f = (PFN_DllUnregisterServer)(void (*)(void))GetProcAddress(r, "DllUnregisterServer");
  return f ? f() : E_FAIL;
}
