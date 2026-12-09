#ifndef BF1_FLOW_NAV_H
#define BF1_FLOW_NAV_H

#include "bf1_hal_types.h"
#include "bf1_config.h"
#include "bf1_portals.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  int32_t  hits;
  int32_t  cache_builds;
  int32_t  cache_hits;
  int32_t  disk_hits;
  int32_t  disk_saves;
  int32_t  fallbacks;
  int64_t  total_us;
  uint32_t active_fields;
} Bf1FlowNavStats;

void bf1_flow_nav_init(const Bf1ProBotConfig *cfg);
void bf1_flow_nav_shutdown(void);

/* Drop in-memory Flow Fields (e.g. after F8/F9/F10 portal edits) so next query rebuilds/reloads */
void bf1_flow_nav_invalidate_cache(void);

/* Attempt to solve a native PathQuery step via cached 2.5D Flow Field.
 * Returns true and writes *out_state = 1 on success; false to fall back. */
bool bf1_flow_nav_try_step(Bf1Addr query, int32_t *out_state);

/* Offline/unit-test entry point on an arbitrary NavGridView (with optional custom portals) */
bool bf1_flow_nav_solve_grid(const Bf1NavGridView *gv,
                             int32_t start_node, int32_t goal_node,
                             int32_t *out_path, int32_t max_out, int32_t *out_len);

bool bf1_flow_nav_solve_grid_with_portals(const Bf1NavGridView *gv,
                                          const Bf1PortalTable *portals,
                                          int32_t start_node, int32_t goal_node,
                                          int32_t *out_path, int32_t max_out, int32_t *out_len);

/* RLE .bf1ff disk cache helpers (exposed for unit tests & offline precompute tools) */
bool bf1_flow_save_rle_file(const wchar_t *path, const uint8_t *best_dir, int32_t total_nodes,
                            uint32_t width, uint32_t height, int32_t goal_node,
                            uint64_t map_hash, uint64_t goal_key, uint32_t portal_version);
bool bf1_flow_load_rle_file(const wchar_t *path, uint8_t *out_best_dir, int32_t total_nodes,
                            uint32_t width, uint32_t height, int32_t expected_goal_node,
                            uint64_t expected_map_hash, uint32_t expected_portal_version);

void bf1_flow_nav_get_stats(Bf1FlowNavStats *out);

#ifdef __cplusplus
}
#endif

#endif /* BF1_FLOW_NAV_H */
