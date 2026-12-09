#ifndef BF1_NAV_ROUTER_H
#define BF1_NAV_ROUTER_H

#include "bf1_hal_types.h"
#include "bf1_config.h"
#include "bf1_flow_nav.h"
#include "bf1_hpa_nav.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Unified Hybrid Navigation Router for BF1 Pro Bot.
 *
 * Routing policy in BF1_NAV_MODE_HYBRID (default):
 *   - BF1_NAV_INTENT_MACRO_OBJECTIVE -> Flow Field primary (wide-front skirmish advance),
 *                                       automatic fallback to HPA* when needed.
 *   - BF1_NAV_INTENT_FLANK / COVER_TRANSFER / REVIVE / PURSUIT / VEHICLE
 *                                    -> HPA* direct (point-to-point, string-pulling,
 *                                       doorway special-links, strict vehicle parity).
 */
typedef enum {
  BF1_NAV_INTENT_MACRO_OBJECTIVE = 0,
  BF1_NAV_INTENT_FLANK           = 1,
  BF1_NAV_INTENT_COVER_TRANSFER  = 2,
  BF1_NAV_INTENT_REVIVE          = 3,
  BF1_NAV_INTENT_PURSUIT         = 4,
  BF1_NAV_INTENT_VEHICLE         = 5
} Bf1NavIntent;

typedef enum {
  BF1_NAV_BACKEND_NONE      = 0,
  BF1_NAV_BACKEND_FLOWFIELD = 1,
  BF1_NAV_BACKEND_HPA       = 2
} Bf1NavBackendUsed;

typedef struct {
  int32_t          *nodes;      /* caller-provided buffer */
  int32_t           capacity;   /* max nodes caller buffer can hold */
  int32_t           length;     /* actual path node count written */
  Bf1NavBackendUsed backend;    /* which backend solved this request */
  bool              ok;
} Bf1NavPathResult;

typedef struct {
  Bf1NavMode      mode;
  Bf1FlowNavStats flow;
  Bf1HpaNavStats  hpa;
  int32_t         hybrid_flow_served;
  int32_t         hybrid_hpa_served;
} Bf1NavRouterStats;

void       bf1_nav_router_init(const Bf1ProBotConfig *cfg);
void       bf1_nav_router_shutdown(void);

void       bf1_nav_router_set_mode(Bf1NavMode mode);
Bf1NavMode bf1_nav_router_get_mode(void);

/* Native PathQuery hook entry point (used by dinput8_proxy MOD_NAV_STEP / MOD_VEH_NAV_STEP).
 * Returns true if solved (*out_state = 1); false to fall back to native 0x120e0. */
bool bf1_nav_router_try_step(Bf1Addr query, Bf1NavIntent intent, int32_t *out_state);

/* Exposed point-to-point navigation API for upcoming micro-tactical AI modules
 * (flanking, cover transfer, medic revive, pursuit, custom squad waypoints).
 * Uses Flow Field for MACRO_OBJECTIVE and HPA* for all micro-tactical intents. */
bool bf1_nav_router_solve_point_to_point(const Bf1NavGridView *gv,
                                         int32_t start_node, int32_t goal_node,
                                         Bf1NavIntent intent,
                                         Bf1NavPathResult *out_result);

/* Unified tactical heatmap hooks */
void bf1_nav_router_add_danger(float wx, float wz, float amount);
void bf1_nav_router_decay_heatmaps(float danger_decay, float crowd_decay);

void bf1_nav_router_get_stats(Bf1NavRouterStats *out);

#ifdef __cplusplus
}
#endif

#endif /* BF1_NAV_ROUTER_H */
