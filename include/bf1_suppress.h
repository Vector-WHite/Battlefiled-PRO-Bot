#ifndef BF1_SUPPRESS_H
#define BF1_SUPPRESS_H

#include <stdint.h>
#include <stdbool.h>
#include "bf1_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  BF1_SUPPRESS_NONE           = 0u,
  BF1_SUPPRESS_COMBAT_SCAN    = (1u << 0), /* Blocks MOD_SCAN & clears MOD_COMBAT target/fire */
  BF1_SUPPRESS_RAYCAST        = (1u << 1), /* Forces MOD_RAY to return false */
  BF1_SUPPRESS_INFANTRY_NAV   = (1u << 2), /* Blocks infantry path init & step */
  BF1_SUPPRESS_VEHICLE_NAV    = (1u << 3), /* Blocks vehicle path init & step */
  BF1_SUPPRESS_OBJECTIVE_GOAL = (1u << 4), /* Blocks upstream macro objective selection */
  BF1_SUPPRESS_SUPPLY         = (1u << 5), /* Blocks upstream ammo/support supply trigger */
  BF1_SUPPRESS_VEHICLE_CLAIM  = (1u << 6), /* Blocks upstream tank/vehicle claiming & boarding */
  BF1_SUPPRESS_FIXED_WEAPONS  = (1u << 7), /* Blocks on-foot bots entering fixed/stationary weapons */
  BF1_SUPPRESS_ALL            = 0xFFu
} Bf1SuppressFlags;

void     bf1_suppress_init(const Bf1ProBotConfig *cfg);
void     bf1_suppress_set_mask(uint32_t mask);
uint32_t bf1_suppress_get_mask(void);
void     bf1_suppress_enable(Bf1SuppressFlags flag);
void     bf1_suppress_disable(Bf1SuppressFlags flag);
bool     bf1_suppress_is_set(Bf1SuppressFlags flag);

#ifdef __cplusplus
}
#endif

#endif /* BF1_SUPPRESS_H */
