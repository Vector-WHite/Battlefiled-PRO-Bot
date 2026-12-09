#ifndef BF1_DETOUR_NAV_H
#define BF1_DETOUR_NAV_H

#include <stdbool.h>
#include <stdint.h>
#include <wchar.h>
#include "bf1_hal_types.h"
#include "bf1_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  bool    loaded;
  int32_t tile_count;
  int32_t hits;
  int32_t rally_hits;
  int32_t fallbacks;
  int32_t steer_hits;
  int32_t steer_indoor;
  int64_t total_us;
  bool    rally_active;
} Bf1DetourNavStats;

void bf1_detour_nav_init(const Bf1ProBotConfig *cfg);
void bf1_detour_nav_shutdown(void);

/* Load a Detour MSET .navmesh file directly (also auto-loaded on first nav step) */
bool bf1_detour_nav_load_file(const wchar_t *path);

/* Hotkey F6 toggle: rally all infantry bots to the local human player's live position */
void bf1_detour_nav_set_rally(bool active);
bool bf1_detour_nav_toggle_rally(void);
bool bf1_detour_nav_is_rally_active(void);
bool bf1_detour_nav_get_rally_target(Bf1Addr query_seed, Bf1Vec3 *out_pos);

/* Attempt to solve a native bf1bot.dll path query using the loaded Detour NavMesh */
bool bf1_detour_nav_try_step(Bf1Addr query, int32_t *out_state);

/* Direct 3D precision waypoint follower (bypasses upstream 2.0m grid quantization).
 * Returns true if it took over *cmd for this simulation tick. */
bool bf1_detour_nav_steer_bot(uint32_t bot_slot, const Bf1Vec3 *bot_pos,
                              float dt, Bf1MoveCmd *cmd);

/* Direct 3D straight-path query API for upper-level AI modules */
bool bf1_detour_nav_find_straight_path(const Bf1Vec3 *start_pos, const Bf1Vec3 *end_pos,
                                       Bf1Vec3 *out_pts, int32_t max_pts, int32_t *out_count);

void bf1_detour_nav_get_stats(Bf1DetourNavStats *out);

#ifdef __cplusplus
}
#endif

#endif /* BF1_DETOUR_NAV_H */
