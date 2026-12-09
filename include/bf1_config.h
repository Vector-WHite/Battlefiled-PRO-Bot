#ifndef BF1_CONFIG_H
#define BF1_CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  BF1_NAV_MODE_NATIVE    = 0, /* Vanilla 2.5D 8-dir A* */
  BF1_NAV_MODE_HPA       = 1, /* Hierarchical HPA* + String-Pulling */
  BF1_NAV_MODE_FLOWFIELD = 2, /* Cached 2.5D Multi-Goal Flow Field */
  BF1_NAV_MODE_HYBRID    = 3, /* Flow Field core (macro) + HPA* (micro/vehicle/fallback) */
  BF1_NAV_MODE_DETOUR    = 4  /* High-precision 0.16m Recast/Detour .navmesh (fallback to HPA*) */
} Bf1NavMode;

typedef struct {
  /* [performance] */
  bool       enable_multibot_lod;
  bool       enable_ray_cache;
  bool       enable_snap_worker;
  bool       boost_sim_thread;
  uint32_t   snap_interval_ms;

  /* [navigation] */
  Bf1NavMode nav_mode;
  bool       enable_hpa_nav;
  bool       hpa_nav_smoothing;
  bool       hpa_nav_crowd_spread;
  bool       flow_fallback_to_hpa;
  bool       flow_disk_cache;
  bool       dump_navgrid;

  /* [portals] — in-game F7/F8/F9/F10 indoor/outdoor doorway editor */
  bool       enable_portal_editor;

  /* [suppress] — disable specific upstream bf1bot.dll behaviors for isolated testing */
  bool       suppress_all;
  bool       suppress_combat_scan;
  bool       suppress_raycast;
  bool       suppress_infantry_nav;
  bool       suppress_vehicle_nav;
  bool       suppress_objective_goal;
  bool       suppress_supply;
  bool       suppress_vehicle_claim;
  bool       suppress_fixed_weapons;
} Bf1ProBotConfig;

void                   bf1_config_defaults(Bf1ProBotConfig *cfg);
bool                   bf1_config_load_ini(Bf1ProBotConfig *cfg, const wchar_t *ini_path);
const Bf1ProBotConfig *bf1_config_get(void);
void                   bf1_config_set(const Bf1ProBotConfig *cfg);
const char            *bf1_nav_mode_name(Bf1NavMode mode);

#ifdef __cplusplus
}
#endif

#endif /* BF1_CONFIG_H */
