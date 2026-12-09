#include <windows.h>
#include "bf1_suppress.h"

static volatile LONG g_suppress_mask = 0;

void bf1_suppress_init(const Bf1ProBotConfig *cfg) {
  if (!cfg) {
    InterlockedExchange(&g_suppress_mask, 0);
    return;
  }
  uint32_t mask = 0u;
  if (cfg->suppress_all) {
    mask = BF1_SUPPRESS_ALL;
  } else {
    if (cfg->suppress_combat_scan)    mask |= BF1_SUPPRESS_COMBAT_SCAN;
    if (cfg->suppress_raycast)        mask |= BF1_SUPPRESS_RAYCAST;
    if (cfg->suppress_infantry_nav)   mask |= BF1_SUPPRESS_INFANTRY_NAV;
    if (cfg->suppress_vehicle_nav)    mask |= BF1_SUPPRESS_VEHICLE_NAV;
    if (cfg->suppress_objective_goal) mask |= BF1_SUPPRESS_OBJECTIVE_GOAL;
    if (cfg->suppress_supply)         mask |= BF1_SUPPRESS_SUPPLY;
    if (cfg->suppress_vehicle_claim)  mask |= BF1_SUPPRESS_VEHICLE_CLAIM;
    if (cfg->suppress_fixed_weapons)  mask |= BF1_SUPPRESS_FIXED_WEAPONS;
  }
  InterlockedExchange(&g_suppress_mask, (LONG)mask);
}

void bf1_suppress_set_mask(uint32_t mask) {
  InterlockedExchange(&g_suppress_mask, (LONG)(mask & BF1_SUPPRESS_ALL));
}

uint32_t bf1_suppress_get_mask(void) {
  return (uint32_t)InterlockedCompareExchange(&g_suppress_mask, 0, 0);
}

void bf1_suppress_enable(Bf1SuppressFlags flag) {
  uint32_t cur = bf1_suppress_get_mask();
  bf1_suppress_set_mask(cur | (uint32_t)flag);
}

void bf1_suppress_disable(Bf1SuppressFlags flag) {
  uint32_t cur = bf1_suppress_get_mask();
  bf1_suppress_set_mask(cur & ~(uint32_t)flag);
}

bool bf1_suppress_is_set(Bf1SuppressFlags flag) {
  return (bf1_suppress_get_mask() & (uint32_t)flag) != 0u;
}
