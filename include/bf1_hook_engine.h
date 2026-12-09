#ifndef BF1_HOOK_ENGINE_H
#define BF1_HOOK_ENGINE_H

#include "bf1_hal_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Lightweight x64 rel32 CALL-site relay hooker.
 * Allocates a near executable relay page within +/-2GB of module base, writes
 * FF 25 00 00 00 00 <abs64> stubs, and patches 5-byte E8 <rel32> call sites
 * atomically with expected-byte preflight verification and full rollback on failure.
 */

#define BF1_HOOK_MAX_SITES 32

typedef struct {
  const char *name;
  uint32_t    callsite_rva;
  uint32_t    expected_target_rva; /* if non-zero, verifies existing E8 target == expected_target_rva */
  Bf1Addr     detour;
  uint8_t     original_bytes[5];
  uint8_t     patched_bytes[5];
  bool        installed;
} Bf1CallHookSpec;

typedef struct {
  Bf1Addr         module_base;
  unsigned char  *relay_page;
  size_t          relay_size;
  Bf1CallHookSpec sites[BF1_HOOK_MAX_SITES];
  unsigned        count;
} Bf1HookTable;

void     bf1_hook_table_init(Bf1HookTable *tbl, Bf1Addr module_base);
bool     bf1_hook_table_add_callsite(Bf1HookTable *tbl, const char *name,
                                     uint32_t callsite_rva, uint32_t expected_target_rva,
                                     Bf1Addr detour);
bool     bf1_hook_table_install_all(Bf1HookTable *tbl);
unsigned bf1_hook_table_verify_intact(const Bf1HookTable *tbl);
void     bf1_hook_table_uninstall_all(Bf1HookTable *tbl);

#ifdef __cplusplus
}
#endif

#endif /* BF1_HOOK_ENGINE_H */
