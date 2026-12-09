#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <wchar.h>
#include "bf1_config.h"

static Bf1ProBotConfig g_cfg;
static bool g_cfg_init = false;

const char *bf1_nav_mode_name(Bf1NavMode mode) {
  switch (mode) {
    case BF1_NAV_MODE_DETOUR:    return "detour";
    case BF1_NAV_MODE_HYBRID:    return "hybrid";
    case BF1_NAV_MODE_HPA:       return "hpa";
    case BF1_NAV_MODE_FLOWFIELD: return "flowfield";
    default:                     return "native";
  }
}

void bf1_config_defaults(Bf1ProBotConfig *cfg) {
  if (!cfg) return;
  cfg->enable_multibot_lod     = true;
  cfg->enable_ray_cache        = true;
  cfg->enable_snap_worker      = true;
  cfg->boost_sim_thread        = true;
  cfg->snap_interval_ms        = 100u;

  cfg->nav_mode                = BF1_NAV_MODE_HYBRID;
  cfg->enable_hpa_nav          = true;
  cfg->hpa_nav_smoothing       = true;
  cfg->hpa_nav_crowd_spread    = true;
  cfg->flow_fallback_to_hpa    = true;
  cfg->flow_disk_cache         = true;
  cfg->dump_navgrid            = false;
  cfg->enable_portal_editor    = true;

  cfg->suppress_all            = false;
  cfg->suppress_combat_scan    = false;
  cfg->suppress_raycast        = false;
  cfg->suppress_infantry_nav   = false;
  cfg->suppress_vehicle_nav    = false;
  cfg->suppress_objective_goal = false;
  cfg->suppress_supply         = false;
  cfg->suppress_vehicle_claim  = false;
  cfg->suppress_fixed_weapons  = false;
}

bool bf1_config_load_ini(Bf1ProBotConfig *cfg, const wchar_t *ini_path) {
  if (!cfg) return false;
  bf1_config_defaults(cfg);
  if (!ini_path || !ini_path[0]) return false;
  if (GetFileAttributesW(ini_path) == INVALID_FILE_ATTRIBUTES) return false;

  cfg->enable_multibot_lod  = GetPrivateProfileIntW(L"performance", L"enable_multibot_lod", 1, ini_path) != 0;
  cfg->enable_ray_cache     = GetPrivateProfileIntW(L"performance", L"enable_ray_cache", 1, ini_path) != 0;
  cfg->enable_snap_worker   = GetPrivateProfileIntW(L"performance", L"enable_snap_worker", 1, ini_path) != 0;
  cfg->boost_sim_thread     = GetPrivateProfileIntW(L"performance", L"boost_sim_thread", 1, ini_path) != 0;
  UINT interval             = GetPrivateProfileIntW(L"performance", L"snap_interval_ms", 100, ini_path);
  if (interval < 20u) interval = 20u;
  if (interval > 1000u) interval = 1000u;
  cfg->snap_interval_ms     = (uint32_t)interval;

  cfg->enable_hpa_nav       = GetPrivateProfileIntW(L"navigation", L"enable_hpa_nav", 1, ini_path) != 0;
  cfg->hpa_nav_smoothing    = GetPrivateProfileIntW(L"navigation", L"hpa_nav_smoothing", 1, ini_path) != 0;
  cfg->hpa_nav_crowd_spread = GetPrivateProfileIntW(L"navigation", L"hpa_nav_crowd_spread", 1, ini_path) != 0;
  cfg->flow_fallback_to_hpa = GetPrivateProfileIntW(L"navigation", L"flow_fallback_to_hpa", 1, ini_path) != 0;
  cfg->flow_disk_cache      = GetPrivateProfileIntW(L"navigation", L"flow_disk_cache", 1, ini_path) != 0;
  cfg->dump_navgrid         = GetPrivateProfileIntW(L"navigation", L"dump_navgrid", 0, ini_path) != 0;
  cfg->enable_portal_editor = GetPrivateProfileIntW(L"portals",    L"enable_portal_editor", 1, ini_path) != 0;

  wchar_t mode_buf[32];
  GetPrivateProfileStringW(L"navigation", L"nav_mode", L"", mode_buf, 32, ini_path);
  if (_wcsicmp(mode_buf, L"detour") == 0 || _wcsicmp(mode_buf, L"navmesh") == 0) {
    cfg->nav_mode = BF1_NAV_MODE_DETOUR;
  } else if (_wcsicmp(mode_buf, L"hybrid") == 0) {
    cfg->nav_mode = BF1_NAV_MODE_HYBRID;
  } else if (_wcsicmp(mode_buf, L"flowfield") == 0 || _wcsicmp(mode_buf, L"flow") == 0) {
    cfg->nav_mode = BF1_NAV_MODE_FLOWFIELD;
  } else if (_wcsicmp(mode_buf, L"native") == 0 || _wcsicmp(mode_buf, L"vanilla") == 0) {
    cfg->nav_mode = BF1_NAV_MODE_NATIVE;
  } else if (_wcsicmp(mode_buf, L"hpa") == 0) {
    cfg->nav_mode = BF1_NAV_MODE_HPA;
  } else {
    cfg->nav_mode = cfg->enable_hpa_nav ? BF1_NAV_MODE_HYBRID : BF1_NAV_MODE_NATIVE;
  }

  cfg->suppress_all            = GetPrivateProfileIntW(L"suppress", L"suppress_all", 0, ini_path) != 0;
  cfg->suppress_combat_scan    = GetPrivateProfileIntW(L"suppress", L"suppress_combat_scan", 0, ini_path) != 0;
  cfg->suppress_raycast        = GetPrivateProfileIntW(L"suppress", L"suppress_raycast", 0, ini_path) != 0;
  cfg->suppress_infantry_nav   = GetPrivateProfileIntW(L"suppress", L"suppress_infantry_nav", 0, ini_path) != 0;
  cfg->suppress_vehicle_nav    = GetPrivateProfileIntW(L"suppress", L"suppress_vehicle_nav", 0, ini_path) != 0;
  cfg->suppress_objective_goal = GetPrivateProfileIntW(L"suppress", L"suppress_objective_goal", 0, ini_path) != 0;
  cfg->suppress_supply         = GetPrivateProfileIntW(L"suppress", L"suppress_supply", 0, ini_path) != 0;
  cfg->suppress_vehicle_claim  = GetPrivateProfileIntW(L"suppress", L"suppress_vehicle_claim", 0, ini_path) != 0;
  cfg->suppress_fixed_weapons  = GetPrivateProfileIntW(L"suppress", L"suppress_fixed_weapons", 0, ini_path) != 0;
  return true;
}

const Bf1ProBotConfig *bf1_config_get(void) {
  if (!g_cfg_init) {
    bf1_config_defaults(&g_cfg);
    g_cfg_init = true;
  }
  return &g_cfg;
}

void bf1_config_set(const Bf1ProBotConfig *cfg) {
  if (!cfg) return;
  g_cfg = *cfg;
  g_cfg_init = true;
}
