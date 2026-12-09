#ifndef BF1_NAV_DUMP_H
#define BF1_NAV_DUMP_H

#include "bf1_hal_types.h"
#include "bf1_config.h"

#ifdef __cplusplus
extern "C" {
#endif

void bf1_nav_dump_init(const Bf1ProBotConfig *cfg);
void bf1_nav_dump_maybe_capture(Bf1Addr query_ptr);

#ifdef __cplusplus
}
#endif

#endif /* BF1_NAV_DUMP_H */
