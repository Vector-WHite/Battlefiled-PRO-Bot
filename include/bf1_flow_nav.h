#ifndef BF1_FLOW_NAV_H
#define BF1_FLOW_NAV_H

#include "bf1_hal_types.h"
#include "bf1_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  int32_t  hits;
  int32_t  cache_builds;
  int32_t  cache_hits;
  int32_t  fallbacks;
  int64_t  total_us;
  uint32_t active_fields;
} Bf1FlowNavStats;

void bf1_flow_nav_init(const Bf1ProBotConfig *cfg);
void bf1_flow_nav_shutdown(void);

/* Attempt to solve a native PathQuery step via cached 2.5D Flow Field.
 * Returns true and writes *out_state = 1 on success; false to fall back. */
bool bf1_flow_nav_try_step(Bf1Addr query, int32_t *out_state);

/* Offline/unit-test entry point on an arbitrary NavGridView */
bool bf1_flow_nav_solve_grid(const Bf1NavGridView *gv,
                             int32_t start_node, int32_t goal_node,
                             int32_t *out_path, int32_t max_out, int32_t *out_len);

void bf1_flow_nav_get_stats(Bf1FlowNavStats *out);

#ifdef __cplusplus
}
#endif

#endif /* BF1_FLOW_NAV_H */
