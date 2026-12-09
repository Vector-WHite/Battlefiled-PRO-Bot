#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <string.h>
#include <limits.h>
#include "bf1_hook_engine.h"

static bool hook_read_exact(Bf1Addr addr, void *out, size_t len) {
  SIZE_T got = 0;
  return addr && ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, out, len, &got) && got == len;
}

static unsigned char *alloc_near_relay(Bf1Addr base, size_t bytes) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  const Bf1Addr gran = (Bf1Addr)si.dwAllocationGranularity;
  Bf1Addr scan = (base + gran - 1u) & ~(gran - 1u);
  Bf1Addr end = (base <= UINTPTR_MAX - (Bf1Addr)0x70000000u)
                    ? (base + (Bf1Addr)0x70000000u)
                    : UINTPTR_MAX;
  MEMORY_BASIC_INFORMATION mbi;
  while (scan < end && VirtualQuery((LPCVOID)scan, &mbi, sizeof(mbi))) {
    Bf1Addr region_end = (Bf1Addr)mbi.BaseAddress + mbi.RegionSize;
    if (mbi.State == MEM_FREE && region_end >= scan && (region_end - scan) >= bytes) {
      unsigned char *p = (unsigned char *)VirtualAlloc(
          (LPVOID)scan, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (p) return p;
    }
    Bf1Addr next = (region_end + gran - 1u) & ~(gran - 1u);
    if (next <= scan) break;
    scan = next;
  }
  return NULL;
}

void bf1_hook_table_init(Bf1HookTable *tbl, Bf1Addr module_base) {
  if (!tbl) return;
  memset(tbl, 0, sizeof(*tbl));
  tbl->module_base = module_base;
}

bool bf1_hook_table_add_callsite(Bf1HookTable *tbl, const char *name,
                                 uint32_t callsite_rva, uint32_t expected_target_rva,
                                 Bf1Addr detour) {
  if (!tbl || !callsite_rva || !detour || tbl->count >= BF1_HOOK_MAX_SITES) return false;
  Bf1CallHookSpec *s = &tbl->sites[tbl->count++];
  memset(s, 0, sizeof(*s));
  s->name = name ? name : "unnamed";
  s->callsite_rva = callsite_rva;
  s->expected_target_rva = expected_target_rva;
  s->detour = detour;
  return true;
}

bool bf1_hook_table_install_all(Bf1HookTable *tbl) {
  if (!tbl || !tbl->module_base || tbl->count == 0) return false;

  /* Preflight: verify every callsite is an E8 rel32 CALL matching expected target */
  for (unsigned i = 0; i < tbl->count; ++i) {
    Bf1CallHookSpec *s = &tbl->sites[i];
    if (!hook_read_exact(tbl->module_base + s->callsite_rva, s->original_bytes, 5)) {
      return false;
    }
    if (s->original_bytes[0] != 0xe8u) {
      return false;
    }
    if (s->expected_target_rva != 0) {
      int32_t rel = 0;
      memcpy(&rel, s->original_bytes + 1, sizeof(rel));
      int64_t actual_target = (int64_t)s->callsite_rva + 5 + (int64_t)rel;
      if (actual_target != (int64_t)s->expected_target_rva) {
        return false;
      }
    }
  }

  SYSTEM_INFO si;
  GetSystemInfo(&si);
  size_t page_sz = (size_t)si.dwPageSize;
  size_t need = (size_t)tbl->count * 16u;
  size_t relay_bytes = (need + page_sz - 1u) & ~(page_sz - 1u);

  unsigned char *relay = alloc_near_relay(tbl->module_base, relay_bytes);
  if (!relay) return false;

  /* Build FF 25 00 00 00 00 <abs64> stubs and E8 <rel32> patch bytes */
  for (unsigned i = 0; i < tbl->count; ++i) {
    Bf1CallHookSpec *s = &tbl->sites[i];
    unsigned char *stub = relay + (size_t)i * 16u;
    intptr_t delta = (intptr_t)(Bf1Addr)stub - (intptr_t)(tbl->module_base + s->callsite_rva + 5u);
    if (delta < INT32_MIN || delta > INT32_MAX) {
      VirtualFree(relay, 0, MEM_RELEASE);
      return false;
    }
    stub[0] = 0xffu;
    stub[1] = 0x25u;
    stub[2] = 0x00u;
    stub[3] = 0x00u;
    stub[4] = 0x00u;
    stub[5] = 0x00u;
    memcpy(stub + 6, &s->detour, sizeof(Bf1Addr));

    int32_t disp = (int32_t)delta;
    s->patched_bytes[0] = 0xe8u;
    memcpy(s->patched_bytes + 1, &disp, sizeof(disp));
  }

  DWORD old_prot = 0;
  if (!VirtualProtect(relay, relay_bytes, PAGE_EXECUTE_READ, &old_prot)) {
    VirtualFree(relay, 0, MEM_RELEASE);
    return false;
  }
  FlushInstructionCache(GetCurrentProcess(), relay, relay_bytes);

  /* Unprotect unique target code pages (atomic all-or-nothing) */
  Bf1Addr pages[BF1_HOOK_MAX_SITES];
  DWORD saved_prot[BF1_HOOK_MAX_SITES];
  unsigned npages = 0;

  for (unsigned i = 0; i < tbl->count; ++i) {
    Bf1Addr page = (tbl->module_base + tbl->sites[i].callsite_rva) & ~((Bf1Addr)page_sz - 1u);
    unsigned j = 0;
    for (; j < npages && pages[j] != page; ++j) {}
    if (j == npages) {
      if (!VirtualProtect((LPVOID)page, page_sz, PAGE_EXECUTE_READWRITE, &saved_prot[npages])) {
        goto rollback;
      }
      pages[npages++] = page;
    }
  }

  /* Commit 5-byte patches */
  for (unsigned i = 0; i < tbl->count; ++i) {
    Bf1CallHookSpec *s = &tbl->sites[i];
    unsigned char *dst = (unsigned char *)(tbl->module_base + s->callsite_rva);
    memcpy(dst, s->patched_bytes, 5);
    FlushInstructionCache(GetCurrentProcess(), dst, 5);
    s->installed = true;
  }

  while (npages > 0) {
    --npages;
    VirtualProtect((LPVOID)pages[npages], page_sz, saved_prot[npages], &old_prot);
  }

  tbl->relay_page = relay;
  tbl->relay_size = relay_bytes;
  return true;

rollback:
  while (npages > 0) {
    --npages;
    VirtualProtect((LPVOID)pages[npages], page_sz, saved_prot[npages], &old_prot);
  }
  VirtualFree(relay, 0, MEM_RELEASE);
  return false;
}

unsigned bf1_hook_table_verify_intact(const Bf1HookTable *tbl) {
  if (!tbl || !tbl->module_base) return 0;
  unsigned intact = 0;
  for (unsigned i = 0; i < tbl->count; ++i) {
    const Bf1CallHookSpec *s = &tbl->sites[i];
    if (!s->installed) continue;
    uint8_t cur[5];
    if (hook_read_exact(tbl->module_base + s->callsite_rva, cur, 5) &&
        memcmp(cur, s->patched_bytes, 5) == 0) {
      ++intact;
    }
  }
  return intact;
}

void bf1_hook_table_uninstall_all(Bf1HookTable *tbl) {
  if (!tbl || !tbl->module_base) return;
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  size_t page_sz = (size_t)si.dwPageSize;

  for (unsigned i = 0; i < tbl->count; ++i) {
    Bf1CallHookSpec *s = &tbl->sites[i];
    if (!s->installed) continue;
    Bf1Addr page = (tbl->module_base + s->callsite_rva) & ~((Bf1Addr)page_sz - 1u);
    DWORD old_prot = 0, dummy = 0;
    if (VirtualProtect((LPVOID)page, page_sz, PAGE_EXECUTE_READWRITE, &old_prot)) {
      unsigned char *dst = (unsigned char *)(tbl->module_base + s->callsite_rva);
      memcpy(dst, s->original_bytes, 5);
      FlushInstructionCache(GetCurrentProcess(), dst, 5);
      VirtualProtect((LPVOID)page, page_sz, old_prot, &dummy);
    }
    s->installed = false;
  }
  if (tbl->relay_page) {
    VirtualFree(tbl->relay_page, 0, MEM_RELEASE);
    tbl->relay_page = NULL;
    tbl->relay_size = 0;
  }
}
