#ifndef BF1_HPA_NAV_H
#define BF1_HPA_NAV_H

#include "bf1_hal_types.h"
#include "bf1_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  int32_t  hits;
  int32_t  veh_hits;
  int32_t  fallbacks;
  int64_t  total_us;
  uint32_t chunks;
  uint32_t portals;
  bool     index_ready;
} Bf1HpaNavStats;

void bf1_hpa_nav_init(const Bf1ProBotConfig *cfg);
void bf1_hpa_nav_shutdown(void);

/* Attempt to solve a native PathQuery step via HPA*.
 * Returns true and writes *out_state = 1 when solved; returns false to fall back to native 0x120e0. */
bool bf1_hpa_nav_try_step(Bf1Addr query, int32_t *out_state);

/* Dynamic heatmap API exposed for upper-level AI / blackboard modules */
void bf1_hpa_nav_add_danger(float wx, float wz, float amount);
void bf1_hpa_nav_decay_heatmaps(float danger_decay, float crowd_decay);

void bf1_hpa_nav_get_stats(Bf1HpaNavStats *out);

#ifdef __cplusplus
}
#endif

#endif /* BF1_HPA_NAV_H */
