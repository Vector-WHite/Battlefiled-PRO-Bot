// dinput8.dll proxy loader + byte patcher for BF1BOT mod
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <math.h>
#include <wchar.h>
#include <errno.h>

typedef HRESULT (WINAPI *PFN_DirectInput8Create)(HINSTANCE, DWORD, const IID *, LPVOID *, LPUNKNOWN);
typedef void *(WINAPI *PFN_GetdfDIJoystick)(void);
typedef HRESULT (WINAPI *PFN_DllCanUnloadNow)(void);
typedef HRESULT (WINAPI *PFN_DllGetClassObject)(const IID *, const IID *, LPVOID *);
typedef HRESULT (WINAPI *PFN_DllRegisterServer)(void);
typedef HRESULT (WINAPI *PFN_DllUnregisterServer)(void);
typedef int (WINAPI *PFN_MessageBoxW)(HWND, LPCWSTR, LPCWSTR, UINT);

#define PATH_CAP 32768
#ifndef BF1BOT_PATCH_REV
#define BF1BOT_PATCH_REV unknown
#endif
#ifndef BF1BOT_PRODUCT_VERSION
#define BF1BOT_PRODUCT_VERSION "unknown"
#endif
#ifndef BF1BOT_GIT_COMMIT
#define BF1BOT_GIT_COMMIT "unknown"
#endif
#define PATCH_STRING_INNER(value) #value
#define PATCH_STRING(value) PATCH_STRING_INNER(value)
static HMODULE g_self = NULL;
static HMODULE g_real = NULL;
static INIT_ONCE g_real_once = INIT_ONCE_STATIC_INIT;
static LONG g_mod_started = 0;

static WCHAR g_selfpath[PATH_CAP];
static WCHAR g_exepath[PATH_CAP];
static WCHAR g_modpath[PATH_CAP];
static WCHAR g_logpath[PATH_CAP];
static WCHAR g_patchpath[PATH_CAP];
static WCHAR g_spotpath[PATH_CAP];
static WCHAR g_tweakpath[PATH_CAP];
static WCHAR g_namespath[PATH_CAP];
static WCHAR g_aim_live_path[PATH_CAP];
static WCHAR g_temp_log[PATH_CAP];
static WCHAR g_warn_msg[1024];

static bool read_exact(const void *addr, void *out, SIZE_T length) {
  SIZE_T got;
  return ReadProcessMemory(GetCurrentProcess(), addr, out, length, &got) && got == length;
}

static bool mapped_pe(HMODULE m, IMAGE_NT_HEADERS64 *nt) {
  IMAGE_DOS_HEADER dos;
  return m && read_exact(m, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
    dos.e_lfanew >= (LONG)sizeof(dos) && dos.e_lfanew <= 0x10000 &&
    read_exact((const BYTE *)m + dos.e_lfanew, nt, sizeof(*nt)) && nt->Signature == IMAGE_NT_SIGNATURE &&
    nt->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
    nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC;
}

#define MAXPATCH 512
#define MAXLEN 96

typedef struct {
  unsigned int rva;
  unsigned char expect[MAXLEN];
  unsigned char before[MAXLEN];
  unsigned char mask[MAXLEN];    /* 1 = must match, 0 = wildcard */
  unsigned char repl[MAXLEN];
  unsigned char hasrepl[MAXLEN]; /* 1 = replace with repl, 0 = keep */
  int len;
  char why[160];
  int applied;
} PATCH;

typedef struct {
  BYTE *addr;
  DWORD prior;
} WritablePage;

static PATCH g_patches[MAXPATCH];
static WritablePage g_patch_pages[2 * MAXPATCH];
static int g_npatch = 0;
static SRWLOCK g_logcs = SRWLOCK_INIT;

static bool append_log(const WCHAR *path, const char *buf, DWORD length) {
  HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  bool ok = WriteFile(h, buf, length, &written, NULL) && written == length;
  CloseHandle(h);
  return ok;
}

static void plog(const char *fmt, ...) {
  /* The attach line includes the complete SemVer build metadata. */
  char buf[1280 + sizeof(BF1BOT_PRODUCT_VERSION)];
  SYSTEMTIME st;
  GetLocalTime(&st);
  int n = snprintf(buf, sizeof(buf) - 2, "[%02u:%02u:%02u.%03u pid=%lu] ",
                   st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(buf) - 2) n = (int)(sizeof(buf) - 3);

  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(buf + n, sizeof(buf) - (size_t)n - 2, fmt, ap);
  va_end(ap);

  size_t total;
  if (m < 0) {
    total = (size_t)n;
  } else if ((size_t)m >= sizeof(buf) - (size_t)n - 2) {
    total = sizeof(buf) - 3;
  } else {
    total = (size_t)n + (size_t)m;
  }
  buf[total++] = '\r';
  buf[total++] = '\n';
  buf[total] = '\0';

  AcquireSRWLockExclusive(&g_logcs);
  DWORD length = (DWORD)total;
  DWORD attr = g_logpath[0] ? GetFileAttributesW(g_logpath) : INVALID_FILE_ATTRIBUTES;
  bool readonly = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY);
  if ((!g_logpath[0] || readonly || !append_log(g_logpath, buf, length)) &&
      (!g_temp_log[0] || !append_log(g_temp_log, buf, length))) {
    OutputDebugStringA(buf);
  }
  ReleaseSRWLockExclusive(&g_logcs);
}

static int hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/* parse hex byte list, "??" -> wildcard, returns count or -1 */
static int parse_bytes(const char *s, unsigned char *out, unsigned char *wild, int maxlen) {
  int n = 0;
  const char *p = s;
  while (*p && n < maxlen) {
    while (*p == ' ' || *p == '\t' || *p == ',') p++;
    if (!*p) break;
    if (p[0] == '?' && p[1] == '?') { out[n] = 0; wild[n] = 1; p += 2; n++; continue; }
    int hi = hexval(p[0]);
    int lo = hi >= 0 ? hexval(p[1]) : -1;
    if (hi < 0 || lo < 0) return -1;
    out[n] = (unsigned char)((hi << 4) | lo);
    wild[n] = 0;
    p += 2;
    n++;
  }
  while (*p == ' ' || *p == '\t' || *p == ',') p++;
  return *p ? -1 : n;
}

static void trim(char *s) {
  size_t n = strlen(s);
  while (n && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
}

static int load_patches(void) {
  g_npatch = 0;
  FILE *f = _wfopen(g_patchpath, L"r");
  if (!f) {
    plog("patches: cannot read adjacent bf1bot_patches.txt (errno=%d)", errno);
    return 0;
  }
  char line[1024];
  bool first = true, explicit_empty = false;
  while (fgets(line, sizeof(line), f)) {
    if (!strchr(line, '\n') && !feof(f)) goto bad_table;
    if (first && !strncmp(line, "\xef\xbb\xbf", 3)) memmove(line, line + 3, strlen(line + 3) + 1);
    trim(line);
    if (first) {
      const char *zero = strstr(line, " / 0 entries:");
      explicit_empty = !strncmp(line, "# Target BF1BOT ", 16) && zero &&
                       !strcmp(zero, " / 0 entries: RVA | EXPECT | BYTES | WHY");
      first = false;
    }
    if (!line[0] || line[0] == '#' || line[0] == ';') continue;
    char *bar1 = strchr(line, '|');
    if (!bar1) goto bad_table;
    *bar1 = 0;
    char *bar2 = strchr(bar1 + 1, '|');
    if (!bar2) goto bad_table;
    *bar2 = 0;
    char *bar3 = strchr(bar2 + 1, '|');
    char *why = "";
    if (bar3) { *bar3 = 0; why = bar3 + 1; }
    if (g_npatch >= MAXPATCH) goto bad_table;
    PATCH *p = &g_patches[g_npatch];
    memset(p, 0, sizeof(*p));
    char *end = NULL;
    errno = 0;
    unsigned long rva_val = strtoul(line, &end, 16);
    if (end == line || !rva_val || errno == ERANGE || end[strspn(end, " \t")]) goto bad_table;
    p->rva = (unsigned int)rva_val;
    unsigned char w1[MAXLEN], w2[MAXLEN];
    int ne = parse_bytes(bar1 + 1, p->expect, w1, MAXLEN);
    int nr = parse_bytes(bar2 + 1, p->repl, w2, MAXLEN);
    if (ne < 0 || nr < 0 || ne != nr || ne == 0) {
      plog("patches: bad line rva=0x%X ne=%d nr=%d", p->rva, ne, nr);
      goto bad_table;
    }
    for (int i = 0; i < ne; i++) {
      p->mask[i] = w1[i] ? 0 : 1;
      p->hasrepl[i] = w2[i] ? 0 : 1;
    }
    p->len = ne;
    snprintf(p->why, sizeof(p->why), "%s", why);
    g_npatch++;
  }
  if (ferror(f)) goto bad_table;
  fclose(f);
  plog("patches: loaded %d entries from adjacent bf1bot_patches.txt", g_npatch);
  return g_npatch != 0 || explicit_empty;
bad_table:
  fclose(f);
  plog("invalid patch table near entry %d; nothing applied", g_npatch + 1);
  return 0;
}

/* readiness probe: first 16 bytes of sub_18011CB90 in the unpacked image */
static const unsigned char g_probe[16] = {
  0x4C,0x89,0x44,0x24,0x18,0x89,0x54,0x24,0x10,0x48,0x89,0x4C,0x24,0x08,0x55,0x53
};

static bool module_ready(HMODULE m, DWORD size) {
  unsigned char p[sizeof(g_probe)];
  return size >= 0x11cb90 + sizeof(p) && read_exact((BYTE *)m + 0x11cb90, p, sizeof(p)) &&
         !memcmp(p, g_probe, sizeof(p));
}

static bool patch_preflight(HMODULE m, DWORD size, PATCH *p) {
  unsigned char cur[MAXLEN];
  if ((SIZE_T)p->rva + p->len > size || !read_exact((BYTE *)m + p->rva, cur, p->len)) {
    plog("patch 0x%X: unreadable or outside BF1BOT image", p->rva);
    return false;
  }
  bool match = true, already = true;
  for (int i = 0; i < p->len; ++i) {
    if (p->mask[i] && cur[i] != p->expect[i]) match = false;
    if (p->hasrepl[i] ? cur[i] != p->repl[i] : p->mask[i] && cur[i] != p->expect[i]) already = false;
  }
  if (already) { p->applied = 2; return true; }
  if (!match) {
    char exp[80] = "", got[80] = "";
    for (int i = 0; i < p->len && i < 24; ++i) {
      snprintf(exp + 3 * i, 4, "%02X ", p->expect[i]);
      snprintf(got + 3 * i, 4, "%02X ", cur[i]);
    }
    plog("patch 0x%X: MISMATCH expect=[%s] found=[%s] (%s)", p->rva, exp, got, p->why);
  } else {
    memcpy(p->before, cur, p->len);
  }
  return match;
}

static bool allow_page(WritablePage *list, unsigned *n, BYTE *page, SIZE_T page_size) {
  for (unsigned i = 0; i < *n; ++i) if (list[i].addr == page) return true;
  if (*n >= 2 * MAXPATCH) return false;
  if (!VirtualProtect(page, page_size, PAGE_EXECUTE_READWRITE, &list[*n].prior)) return false;
  list[(*n)++].addr = page;
  return true;
}

static bool restore_pages(WritablePage *pages, unsigned n, SIZE_T page_size) {
  bool ok = true;
  while (n) {
    DWORD discard = 0;
    WritablePage p = pages[--n];
    if (!VirtualProtect(p.addr, page_size, p.prior, &discard)) {
      plog("restore protection failed at %p (win32=%lu)", (void *)p.addr, GetLastError());
      ok = false;
    }
  }
  return ok;
}

static bool patch_commit_rows(HMODULE mod, PATCH *rows, int count) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  SIZE_T page_size = si.dwPageSize;
  unsigned np = 0;
  for (int i = 0; i < count; ++i) {
    PATCH *p = rows + i;
    if (p->applied == 2) continue;
    uintptr_t start = (uintptr_t)mod + p->rva;
    BYTE *first = (BYTE *)(start & ~(page_size - 1));
    BYTE *last = (BYTE *)((start + p->len - 1) & ~(page_size - 1));
    if (!allow_page(g_patch_pages, &np, first, page_size) ||
        !allow_page(g_patch_pages, &np, last, page_size)) {
      plog("patch 0x%X: cannot make pages writable (win32=%lu); nothing written", p->rva, GetLastError());
      restore_pages(g_patch_pages, np, page_size);
      return false;
    }
  }
  bool ok = true;
  for (int i = 0; i < count; ++i) {
    PATCH *p = rows + i;
    if (p->applied == 2) continue;
    BYTE *at = (BYTE *)mod + p->rva, data[MAXLEN];
    SIZE_T wrote = 0;
    for (int k = 0; k < p->len; ++k) data[k] = p->hasrepl[k] ? p->repl[k] : p->before[k];
    p->applied = 1;
    if (!WriteProcessMemory(GetCurrentProcess(), at, data, p->len, &wrote) || wrote != (SIZE_T)p->len ||
        !FlushInstructionCache(GetCurrentProcess(), at, p->len)) {
      plog("patch 0x%X: write failed (win32=%lu); rolling back batch", p->rva, GetLastError());
      for (int j = i; j >= 0; --j) {
        PATCH *row = rows + j;
        if (row->applied != 1) continue;
        BYTE *dst = (BYTE *)mod + row->rva;
        if (!WriteProcessMemory(GetCurrentProcess(), dst, row->before, row->len, &wrote) ||
            wrote != (SIZE_T)row->len || !FlushInstructionCache(GetCurrentProcess(), dst, row->len))
          plog("patch 0x%X: rollback failed (win32=%lu)", row->rva, GetLastError());
        row->applied = 0;
      }
      ok = false;
      break;
    }
  }
  bool protections = restore_pages(g_patch_pages, np, page_size);
  if (!ok || !protections) return false;
  for (int i = 0; i < count; ++i) {
    PATCH *p = rows + i;
    plog("patch 0x%X: %s (%s)", p->rva, p->applied == 2 ? "already patched" : "OK", p->why);
  }
  return true;
}

static bool patch_commit(HMODULE mod) {
  return patch_commit_rows(mod, g_patches, g_npatch);
}

/* The native comparison skips only the paired bots_motion/bots_weapon readings
   and formats. Both modulo operations keep the bot index as the sampling phase. */
static void configure_motion_log_sampling(HMODULE mod, DWORD image_size) {
  if (GetPrivateProfileIntW(L"performance", L"sample_bot_motion_logs", 1, g_tweakpath) != 1) return;
  static const BYTE native_gate[] =
    "\xb8\x89\x88\x88\x88\xf7\xe6\xc1\xea\x04\x6b\xc2\x1e\x44\x2b\xc0"
    "\x48\xb8\x89\x88\x88\x88\x88\x88\x88\x88\x48\xf7\xe1\x48\xc1\xea\x04"
    "\x48\x6b\xc2\x1e\x48\x2b\xc8\x49\x3b\xc8\x0f\x85\x12\x01\x00\x00";
  PATCH row = {.rva=0x1347c9, .len=sizeof(native_gate)-1, .why="sample bots_motion and bots_weapon every 120 bot ticks"};
  memcpy(row.expect, native_gate, row.len);
  memset(row.mask, 1, row.len);
  /* The unsigned /30 and /120 multipliers coincide. Change the two final
     shifts and the factors that reconstruct the 32- and 64-bit remainders. */
  row.repl[9] = row.repl[32] = 6;
  row.repl[12] = row.repl[36] = 120;
  row.hasrepl[9] = row.hasrepl[12] = row.hasrepl[32] = row.hasrepl[36] = 1;
  if (!patch_preflight(mod, image_size, &row) || !patch_commit_rows(mod, &row, 1))
    plog("motion_log_sampling unavailable");
}

/* Native spotting is optional and runs only inside the mod's game-thread LOS calls. */
typedef uintptr_t Addr;
typedef struct { float x, y, z; } SpotVec;
typedef struct { float time; uint32_t type; Addr begin, end; } SpotNative;
typedef struct { Addr key; ULONGLONG until; } SpotRecent;
enum { SPOT_INF, SPOT_VEH, SPOT_AA, SPOT_TYPES };
enum {
  GAME_CONTEXT=0x39c92e0, SERVER_WORLD=0x39c92e8, PLAYER_VT=0x2b4c5c0, SOLDIER_VT=0x2c6f538,
  VEHICLE_VT=0x2b49d30, SOLDIER_HP_VT=0x2cc9230, VEHICLE_HP_VT=0x2cda528,
  VEHICLE_HP=0xd2f760, FIND_COMPONENT=0xd7fb90, SPOT_TYPEINFO=0x3ea5830,
  SPOT_TYPEDATA=0x3ea57c0, SPOT_COMPONENT_VT=0x2cbcae8, ACTIVE_SPOT=0x153dc00,
  MOD_COMBAT=0x629f50, MOD_TICK=0xcb08f8, MOD_GENERATION=0xcb0908,
  MOD_SOLDIER_COUNT=0xb7f8a8, MOD_SOLDIER_ROWS=0xb80ca0,
  MOD_LOCAL_ID=0xe7a308, MOD_SCAN=0x66e60, MOD_RAY=0x80780, MOD_CACHED_RAY=0xc7390,
  MOD_VEHICLE=0x104060, MOD_FIXED_KIND=0xaaf40, MOD_SIGHT_DEFERRED=0x7edfb6
};
static Addr spot_game, spot_mod;
static SRWLOCK spot_lock = SRWLOCK_INIT;
static LONG spot_hooks_on;
static volatile LONG spot_engine;
static ULONG spot_generation;
static ULONGLONG spot_sample = ~(ULONGLONG)0;
static ULONGLONG spot_bot_until[256], spot_priority_until[SPOT_TYPES];
static unsigned spot_count[SPOT_TYPES];
static SpotRecent spot_recent[128];
static Addr spot_player[255], spot_context;
static unsigned spot_players, spot_local_team;
static int spot_enabled;
static float spot_ranges[SPOT_TYPES] = {175.0f,425.0f,500.0f};
static unsigned spot_bot_cooldown_ms = 6000, spot_target_cooldown_ms = 7500;
/* v3.5 perf limiters; every value may be set to 0 to disable that limiter. */
static unsigned spot_max_per_sec = 6, spot_min_interval_ms = 150;
static unsigned spot_fail_cooldown_ms = 2500, spot_mounted_interval_ms = 250;

enum PerfKind { PERF_SPOT, PERF_VEHICLE, PERF_REPAIR, PERF_PATH, PERF_KINDS };
typedef struct {
  LONG64 ticks[PERF_KINDS];
  LONG calls[PERF_KINDS];
  LONG throttled;
} HookPerf;
/* Isolate writers on different logical CPUs. CPU migration or another
   processor group can share a slot safely. Readers run once per 30 s. */
typedef struct { _Alignas(64) HookPerf totals; } PerfStripe;
static PerfStripe perf_stripes[64];
static volatile LONG spot_native, spot_fail_cd;
static HookPerf *perf_local(void) {
  return &perf_stripes[GetCurrentProcessorNumber()%64].totals;
}
static HookPerf perf_drain(void) {
  HookPerf result={0};
  for (unsigned i=0;i<64;++i) {
    HookPerf *p=&perf_stripes[i].totals;
    for (unsigned k=0;k<PERF_KINDS;++k) {
      result.ticks[k]+=__atomic_exchange_n(&p->ticks[k],0,__ATOMIC_RELAXED);
      result.calls[k]+=InterlockedExchange(&p->calls[k],0);
    }
    result.throttled+=InterlockedExchange(&p->throttled,0);
  }
  return result;
}

/* Cheap per-bot and per-ray gates: no RPM and no lock before these pass. */
static ULONGLONG spot_idx_until[256];
static ULONGLONG spot_mount_at;
static ULONGLONG spot_roster_at;
static bool spot_roster_stale = true;

/* Native-call budget, guarded by spot_lock. */
static ULONGLONG spot_rate_sec, spot_last_native;
static unsigned spot_rate_count;

#define SPOT_ROSTER_MS 100
#define SPOT_REJECT_GATE_MS 100   /* stop re-validating a bot that cannot spot yet */

static LONG64 spot_enter(void) {
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return c.QuadPart;
}
static void perf_exit(LONG64 start, enum PerfKind kind) {
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  HookPerf *p=perf_local();
  __atomic_fetch_add(&p->ticks[kind],c.QuadPart-start,__ATOMIC_RELAXED);
  InterlockedIncrement(&p->calls[kind]);
}
static void spot_exit(LONG64 start) {
  perf_exit(start,PERF_SPOT);
}
static void perf_lod_drain(LONG *skips, LONG *ray_hits, LONG *ray_misses);

/* The watchdog takes a snapshot every 30 s. File I/O stays off the game hooks. */
static void spot_flush(void) {
  HookPerf window=perf_drain();
  LONG calls=window.calls[PERF_SPOT], vcalls=window.calls[PERF_VEHICLE], rcalls=window.calls[PERF_REPAIR];
  LONG64 qpc=window.ticks[PERF_SPOT], vqpc=window.ticks[PERF_VEHICLE], rqpc=window.ticks[PERF_REPAIR];
  LONG samples=window.calls[PERF_PATH];
  LONG lod_skips=0, lod_ray_hits=0, lod_ray_misses=0;
  perf_lod_drain(&lod_skips, &lod_ray_hits, &lod_ray_misses);
  if (!calls && !vcalls && !rcalls && !samples && !qpc && !vqpc && !rqpc && !window.throttled &&
      !lod_skips && !lod_ray_hits && !lod_ray_misses) return;
  if (calls && __atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE) == 1) {
    unsigned c[SPOT_TYPES];
    for (unsigned i = 0; i < SPOT_TYPES; ++i)
      c[i] = __atomic_exchange_n(&spot_count[i], 0, __ATOMIC_RELAXED);
    plog("spot_stats total=%u infantry=%u vehicle=%u aa=%u", c[0] + c[1] + c[2], c[0], c[1], c[2]);
  }
  LONG native = InterlockedExchange(&spot_native, 0);
  LONG fails = InterlockedExchange(&spot_fail_cd, 0);
  LONG throttled=window.throttled;
  LARGE_INTEGER frequency;
  QueryPerformanceFrequency(&frequency);
  double freq = (double)frequency.QuadPart;
  double us = freq ? (double)qpc * 1000000.0 / freq : 0.0;
  double vus = freq ? (double)vqpc * 1000000.0 / freq : 0.0;
  double rus = freq ? (double)rqpc * 1000000.0 / freq : 0.0;
  plog("perf_stats spot_calls=%ld spot_native=%ld spot_fail_cd=%ld spot_throttled=%ld spot_us=%.0f "
       "veh_calls=%ld veh_us=%.0f v35_calls=%ld v35_us=%.0f path_samples=%ld path_mean_us=%.2f "
       "lod_scan_skip=%ld lod_ray_hit=%ld lod_ray_miss=%ld",
       calls, native, fails, throttled, us, vcalls, vus, rcalls, rus,samples,
       freq && samples ? window.ticks[PERF_PATH]*1000000.0/freq/samples : 0.0,
       lod_skips, lod_ray_hits, lod_ray_misses);
}

static unsigned spot_ini_uint(const WCHAR *ini, const WCHAR *key, unsigned fallback,
                              long minimum, long maximum) {
  WCHAR value[64], *end;
  DWORD n = GetPrivateProfileStringW(L"bf1bot", key, L"", value,
                                     (DWORD)(sizeof(value) / sizeof(value[0])), ini);
  if (!n || n == (DWORD)(sizeof(value) / sizeof(value[0])) - 1) return fallback;
  errno = 0;
  long number = wcstol(value, &end, 10);
  if (end == value) return fallback;
  while (*end == L' ' || *end == L'\t') ++end;
  if (*end && *end != L';' && *end != L'#') return fallback;
  if (errno == ERANGE) return number < 0 ? (unsigned)minimum : (unsigned)maximum;
  if (number < minimum) return (unsigned)minimum;
  if (number > maximum) return (unsigned)maximum;
  return (unsigned)number;
}

static void spot_load_config(const WCHAR *ini) {
  spot_enabled = GetPrivateProfileIntW(L"bf1bot", L"enable_auto_spot", 0, ini) == 1;
  spot_ranges[SPOT_INF] = (float)spot_ini_uint(ini, L"spot_infantry_range_m", 175, 30, 350);
  spot_ranges[SPOT_VEH] = (float)spot_ini_uint(ini, L"spot_vehicle_range_m", 425, 50, 800);
  spot_ranges[SPOT_AA] = (float)spot_ini_uint(ini, L"spot_aa_range_m", 500, 50, 1000);
  spot_bot_cooldown_ms = spot_ini_uint(ini, L"spot_bot_cooldown_ms", 6000, 1000, 30000);
  spot_target_cooldown_ms = spot_ini_uint(ini, L"spot_target_cooldown_ms", 7500, 1000, 30000);
  spot_max_per_sec = spot_ini_uint(ini, L"spot_max_per_sec", 6, 0, 240);
  spot_min_interval_ms = spot_ini_uint(ini, L"spot_min_interval_ms", 150, 0, 5000);
  spot_fail_cooldown_ms = spot_ini_uint(ini, L"spot_fail_cooldown_ms", 2500, 0, 30000);
  spot_mounted_interval_ms = spot_ini_uint(ini, L"spot_mounted_interval_ms", 250, 0, 5000);
}
static bool spot_read(Addr a, void *out, SIZE_T length) {
  SIZE_T got;
  return a >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), (const void *)a, out, length, &got)
         && got == length;
}
static Addr spot_ptr(Addr a) {
  Addr v = 0;
  return spot_read(a, &v, sizeof(v)) ? v : 0;
}
/* Avoid probing an unreadable page beyond a short, terminated asset name. */
static bool read_game_string(Addr name, char *path, size_t capacity) {
  for (size_t pos = 0; name && pos < capacity;) {
    size_t n = 4096 - ((name + pos) & 4095);
    if (n > capacity - pos) n = capacity - pos;
    if (!spot_read(name + pos, path + pos, n)) return false;
    if (memchr(path + pos, 0, n)) return true;
    pos += n;
  }
  return false;
}
static uint32_t spot_int(Addr a) {
  uint32_t v;
  return spot_read(a, &v, sizeof(v)) ? v : UINT32_MAX;
}
static bool spot_bytes(Addr a, const void *expected, size_t n) {
  unsigned char b[32];
  return n <= sizeof(b) && spot_read(a, b, n) && !memcmp(b, expected, n);
}
static bool spot_executable(Addr address) {
  MEMORY_BASIC_INFORMATION b;
  return VirtualQuery((void *)address, &b, sizeof(b)) && b.State == MEM_COMMIT
    && (Addr)b.AllocationBase == spot_game && b.Type == MEM_IMAGE
    && !(b.Protect & PAGE_GUARD) && (b.Protect & (PAGE_EXECUTE|PAGE_EXECUTE_READ|PAGE_EXECUTE_READWRITE|PAGE_EXECUTE_WRITECOPY));
}

static bool spot_host_is_bf1offline(void) {
  WCHAR *slash = wcsrchr(g_exepath, L'\\');
  if (!slash) slash = wcsrchr(g_exepath, L'/');
  const WCHAR *name = slash ? slash + 1 : g_exepath;
  return name[0] && _wcsicmp(name, L"BF1OFFLINE.exe") == 0;
}

/* Stage 2 check: runs once in-game after BF1OFFLINE.exe unpacks and initializes static pointers. */
static unsigned spot_bad_signature(void) {
  static const struct { unsigned rva, len; unsigned char bytes[12]; } sites[] = {
    {ACTIVE_SPOT, 5, {0xe9,0xdb,0x4c,0x4b,0x06}},
    {FIND_COMPONENT, 5, {0xe9,0x3b,0x6c,0x63,0x05}},
    {VEHICLE_HP, 5, {0xe9,0x1b,0x32,0x5a,0x05}},
    {0x79f28e0, 10, {0x48,0x89,0x5c,0x24,0x18,0x57,0x48,0x83,0xec,0x20}},
    {0x63b67d0, 12, {0x48,0x8d,0x05,0xb9,0xf3,0xaa,0xfd,0x48,0x39,0xc2,0x75,0x08}},
    {0x62d2980, 9, {0x48,0x8b,0x49,0x78,0x48,0x85,0xc9,0x0f,0x85}}
  };
  for (unsigned i = 0; i < sizeof(sites) / sizeof(*sites); ++i) {
    Addr a = spot_game + sites[i].rva;
    if (!spot_executable(a) || !spot_bytes(a, sites[i].bytes, sites[i].len)) return sites[i].rva;
  }
  Addr ti = spot_ptr(spot_game + SPOT_TYPEINFO);
  return (ti && ti == spot_game + SPOT_TYPEDATA) ? 0 : SPOT_TYPEINFO;
}

static bool spot_check_engine(void) {
  LONG state = __atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE);
  if (state) return state == 1;
  if (!spot_game || spot_ptr(spot_mod + 0xeca360) != spot_game) return false;
  if (!spot_host_is_bf1offline()) {
    __atomic_store_n(&spot_engine, -1, __ATOMIC_RELEASE);
    plog("spot_engine disabled: host process is not BF1OFFLINE.exe");
    return false;
  }
  unsigned bad = spot_bad_signature();
  if (bad) {
    __atomic_store_n(&spot_engine, -1, __ATOMIC_RELEASE);
    plog("spot_engine disabled: signature mismatch at BF1OFFLINE.exe+0x%X", bad);
    return false;
  }
  __atomic_store_n(&spot_engine, 1, __ATOMIC_RELEASE);
  plog("spot_engine ready native_active=0x153DC00");
  return true;
}

/* These globals and the fixed combat rows live in bf1bot.dll for the entire
   hook lifetime. Player, soldier and engine-owned pointers still use safe reads. */
static void spot_frame(void) {
  ULONGLONG tick = __atomic_load_n((uint64_t *)(spot_mod + MOD_TICK), __ATOMIC_RELAXED);
  if (tick == spot_sample) return;
  spot_sample = tick;
  ULONG generation = __atomic_load_n((unsigned *)(spot_mod + MOD_GENERATION), __ATOMIC_RELAXED);
  Addr context = spot_ptr(spot_game + GAME_CONTEXT);
  if (generation != spot_generation || context != spot_context) {
    memset(spot_recent, 0, sizeof(spot_recent));
    memset(spot_bot_until, 0, sizeof(spot_bot_until));
    memset(spot_priority_until, 0, sizeof(spot_priority_until));
    for (unsigned i=0;i<256;i++) __atomic_store_n(&spot_idx_until[i],0,__ATOMIC_RELAXED);
    spot_generation = generation;
    spot_context = context;
    spot_roster_stale = true;
  }
}

/* Lazy roster refresh: one bulk read per player at most every SPOT_ROSTER_MS. */
static bool spot_ensure_roster(ULONGLONG now) {
  if (!spot_roster_stale && now - spot_roster_at < SPOT_ROSTER_MS) return spot_players != 0;
  spot_roster_at = now;
  spot_roster_stale = false;
  spot_players = spot_local_team = 0;
  Addr context = spot_context;
  if (!context || !spot_game) return false;
  Addr manager = spot_ptr(context + 104), roster = spot_ptr(manager + 0x2c0);
  unsigned n = spot_int(manager + 16);
  Addr local = spot_ptr(spot_mod + MOD_LOCAL_ID);
  if (!spot_ptr(spot_game + SERVER_WORLD) || !local || n > 255 || !n ||
      !spot_read(roster, spot_player, n * sizeof(*spot_player))) return false;
  spot_players = n;
  for (unsigned i = 0; i < n; ++i) {
    Addr p = spot_player[i];
    unsigned char row[0x40];                      /* vt at +0, entity id at +0x38 */
    Addr vt, id;
    if (!p || !spot_read(p, row, sizeof(row))) continue;
    memcpy(&vt, row, sizeof(vt));
    memcpy(&id, row + 0x38, sizeof(id));
    if (id != local || vt != spot_game + PLAYER_VT) continue;
    if (spot_int(p + 0x1d08) != i) continue;
    unsigned team = spot_int(p + 0x1c34);
    if (team == 1 || team == 2) spot_local_team = team;
    break;
  }
  return spot_local_team != 0;
}

static bool spot_player_valid(Addr player, unsigned team, unsigned *slot) {
  unsigned id = spot_int(player + 0x1d08);
  if (id >= spot_players || spot_player[id] != player || spot_ptr(player) != spot_game + PLAYER_VT
      || spot_int(player + 0x1c34) != team) return false;
  *slot = id;
  return true;
}
static bool spot_soldier_alive(Addr soldier) {
  if (spot_ptr(soldier) != spot_game + SOLDIER_VT) return false;
  Addr health = spot_ptr(soldier + 0x210);
  float hp;
  return spot_ptr(health) == spot_game + SOLDIER_HP_VT && spot_read(health + 0x20, &hp, sizeof(hp))
      && isfinite(hp) && hp > 0;
}
static bool spot_bot_valid(Addr player, Addr mount, unsigned *slot, unsigned *bot_index) {
  if (!spot_local_team || !spot_player_valid(player, spot_local_team, slot)) return false;
  uint64_t id = spot_ptr(player + 0x38);
  if ((id & UINT64_C(0xffffffffffffff00)) != UINT64_C(0x4246314400000000) || !(id & 255)) return false;
  if (bot_index) *bot_index=(unsigned)(id & 255)-1;
  return (!mount || spot_ptr(player + 0x1d58) == mount) && spot_soldier_alive(spot_ptr(player + 0x1d18));
}
static int spot_vehicle_kind(Addr target, unsigned team) {
  if (spot_ptr(target) != spot_game + VEHICLE_VT) return -1;
  Addr health = spot_ptr(target + 0x210);
  Addr vt = spot_ptr(health);
  if (vt != spot_game + VEHICLE_HP_VT || spot_ptr(vt + 0xf0) != spot_game + VEHICLE_HP) return -1;
  float hp = ((float (*)(Addr))(spot_game + VEHICLE_HP))(health);
  if (!(isfinite(hp) && hp > 0)) return -1;
  _Alignas(16) unsigned char info[352] = {0};
  if (!((unsigned char (*)(Addr, void *))(spot_mod + MOD_VEHICLE))(target, info)) return -1;
  unsigned owner;
  memcpy(&owner, info + 20, sizeof(owner));
  if (owner != 3 - team) return -1;
  info[sizeof(info) - 1] = 0;
  return ((unsigned (*)(const char *))(spot_mod + MOD_FIXED_KIND))((const char *)info + 0x80) == 1 ? SPOT_AA : SPOT_VEH;
}

static SpotRecent *spot_cooldown(Addr target, unsigned slot, unsigned kind, ULONGLONG now) {
  if (now < spot_bot_until[slot] || now < spot_priority_until[kind]) return NULL;
  SpotRecent *free_slot = NULL;
  for (unsigned i = 0; i < sizeof(spot_recent) / sizeof(*spot_recent); ++i) {
    SpotRecent *p = spot_recent + i;
    if (p->key == target && p->until > now) return NULL;
    if (!free_slot && p->until <= now) free_slot = p;
  }
  return free_slot;
}
static bool spot_within(SpotVec a, SpotVec b, float range) {
  float x=a.x-b.x, y=a.y-b.y, z=a.z-b.z;
  return x*x+y*y+z*z <= range*range;
}

static bool spot_near(SpotVec a, SpotVec b, unsigned kind) {
  return spot_within(a,b,spot_ranges[kind]);
}

/* Native-call budget; always evaluated while spot_lock is held. */
static bool spot_rate_take(ULONGLONG now) {
  if (spot_min_interval_ms && spot_last_native && now - spot_last_native < spot_min_interval_ms) return false;
  if (spot_max_per_sec) {
    ULONGLONG sec = now / 1000;
    if (sec != spot_rate_sec) { spot_rate_sec = sec; spot_rate_count = 0; }
    if (spot_rate_count >= spot_max_per_sec) return false;
    ++spot_rate_count;
  }
  spot_last_native = now;
  return true;
}

static unsigned pro_spot_cooldown(unsigned bot,unsigned base);

static void spot_apply(Addr player, unsigned slot, unsigned bot_index, Addr target, unsigned kind,
                       SpotVec src, SpotVec dst, ULONGLONG now) {
  if (!spot_near(src, dst, kind)) return;
  SpotRecent *recent = spot_cooldown(target, slot, kind, now);
  if (!recent) {
    /* Window closed: skip this bot's per-tick re-validation for ~6 ticks. */
    __atomic_store_n(&spot_idx_until[bot_index],now+SPOT_REJECT_GATE_MS,__ATOMIC_RELAXED);
    InterlockedIncrement(&perf_local()->throttled);
    return;
  }
  Addr list = spot_ptr(target + 0x38), vt = spot_ptr(target);
  if (!list || spot_ptr(vt + 0x118) != spot_game + FIND_COMPONENT) return;
  Addr comp = ((Addr (*)(Addr, Addr))(spot_game + FIND_COMPONENT))(target, spot_game + SPOT_TYPEINFO);
  if (spot_ptr(comp) != spot_game + SPOT_COMPONENT_VT || spot_ptr(comp + 8) != list) return;
  SpotNative before, after;
  float duration;
  Addr data = spot_ptr(comp + 0x10);
  if (!spot_read(data + 0x84, &duration, sizeof(duration)) || !isfinite(duration) || duration <= 0
      || !spot_read(comp + 0x70, &before, sizeof(before)) || !isfinite(before.time)
      || before.type >= 5 || before.type == 2 || before.begin != comp + 0x98
      || before.end < before.begin || before.end > before.begin + 64 || ((before.end - before.begin) & 7)) return;
  /* Native-call budget: hard cap before the engine is touched. */
  if (!spot_rate_take(now)) {
    /* Do not re-validate this bot on every tick while the budget is exhausted. */
    __atomic_store_n(&spot_idx_until[bot_index],now+(spot_min_interval_ms ? spot_min_interval_ms : 200),
                     __ATOMIC_RELAXED);
    InterlockedIncrement(&perf_local()->throttled);
    return;
  }
  /* The native setter owns weak references, the Active timer and the replicated dirty state. */
  ((void (*)(Addr,Addr))(spot_game+ACTIVE_SPOT))(comp,player);
  InterlockedIncrement(&spot_native);
  bool accepted = spot_read(comp+0x70,&after,sizeof(after)) && after.type==1 && after.time>before.time;
  if (accepted) {
    *recent = (SpotRecent){target,now+spot_target_cooldown_ms};
    unsigned delay=pro_spot_cooldown(bot_index,spot_bot_cooldown_ms);
    spot_bot_until[slot]=now+delay;
    __atomic_store_n(&spot_idx_until[bot_index],now+delay,__ATOMIC_RELAXED);
    spot_priority_until[kind]=now+(kind==SPOT_INF ? 500 : 250);
    if (kind==SPOT_AA) {
      spot_priority_until[SPOT_INF]=now+1000;
      spot_priority_until[SPOT_VEH]=now+500;
    }
    __atomic_fetch_add(&spot_count[kind], 1, __ATOMIC_RELAXED);
  } else if (spot_fail_cooldown_ms) {
    /* A silent native rejection must never retry every tick. */
    unsigned fail = spot_fail_cooldown_ms;
    *recent = (SpotRecent){target,now+fail};
    spot_bot_until[slot]=now+fail;
    __atomic_store_n(&spot_idx_until[bot_index],now+fail,__ATOMIC_RELAXED);
    InterlockedIncrement(&spot_fail_cd);
  }
}

static Addr spot_mounted_bot(Addr mount, unsigned *slot, unsigned *bot_index, ULONGLONG now) {
  if (spot_ptr(mount) != spot_game + VEHICLE_VT || !spot_local_team) return 0;
  Addr begin = spot_ptr(mount + 0x1c0), end = spot_ptr(mount + 0x1c8);
  if (!begin || end <= begin || end - begin > 0x200 || ((end - begin) & 7)) return 0;
  for (Addr it = begin; it < end; it += 8) {
    Addr player = spot_ptr(spot_ptr(it) + 0xa8);
    if (player && spot_bot_valid(player, mount, slot, bot_index) && now >= spot_bot_until[*slot]) return player;
  }
  return 0;
}

#include "perf_lod.inc"
#include "nav_dump.inc"
#include "hpa_nav.inc"

static uintptr_t spot_after_scan(Addr player, unsigned idx, const SpotVec *origin, const SpotVec *eye, float heading) {
  typedef uintptr_t (*Scan)(Addr, unsigned, const SpotVec *, const SpotVec *, float);
  if (perf_lod_skip_scan(idx, origin)) return 0;
  uintptr_t result = ((Scan)(spot_mod + MOD_SCAN))(player, idx, origin, eye, heading);
  if (!spot_enabled) return result;
  LONG64 started = spot_enter();
  do {
    LONG engine = __atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE);
    if (engine < 0 || idx >= 255) break;
    ULONGLONG now = GetTickCount64();
    /* Cheap per-bot gate: no RPM and no lock while this bot is cooling down. */
    if (now < __atomic_load_n(&spot_idx_until[idx], __ATOMIC_RELAXED)) {
      InterlockedIncrement(&perf_local()->throttled);
      break;
    }
    Addr row = spot_mod + MOD_COMBAT + 504u * idx;
    if (engine == 1 && (__atomic_load_n((unsigned *)(row + 0x5c), __ATOMIC_RELAXED) & 0xffff) != 1)
      break;
    if (!TryAcquireSRWLockExclusive(&spot_lock)) break;
    if (spot_check_engine()) {
      spot_frame();
      unsigned slot, enemy_slot;
      Addr enemy = __atomic_load_n((Addr *)row, __ATOMIC_RELAXED);
      Addr body = __atomic_load_n((Addr *)(row + 8), __ATOMIC_RELAXED);
      SpotVec dst;
      if ((__atomic_load_n((unsigned *)(row + 0x5c), __ATOMIC_RELAXED) & 0xffff) == 1 &&
          __atomic_load_n((uint64_t *)(row + 0x50), __ATOMIC_RELAXED) == spot_sample &&
          spot_ensure_roster(now) &&
          spot_bot_valid(player, 0, &slot, NULL) && now >= spot_bot_until[slot] &&
          spot_player_valid(enemy, 3 - spot_local_team, &enemy_slot) &&
          spot_ptr(enemy + 0x1d18) == body && spot_soldier_alive(body)) {
        memcpy(&dst,(const void *)(row + 384),sizeof(dst));
        Addr mount = spot_ptr(enemy + 0x1d58);
        int kind = mount && mount != body ? spot_vehicle_kind(mount, spot_local_team) : SPOT_INF;
        if (kind >= 0) spot_apply(player, slot, idx, kind == SPOT_INF ? body : mount, (unsigned)kind, *origin, dst, now);
      }
    }
    ReleaseSRWLockExclusive(&spot_lock);
  } while (0);
  spot_exit(started);
  return result;
}

/* Rows are read once into a static buffer while spot_lock is held (no 16 KB stack copy). */
static bool spot_mounted_enemy_soldier(Addr target) {
  static unsigned char rows[255 * 64];
  unsigned n = spot_int(spot_mod + MOD_SOLDIER_COUNT);
  if (n > 255 || !n || !spot_read(spot_mod + MOD_SOLDIER_ROWS, rows, n * 64)) return false;
  for (unsigned i = 0; i < n; ++i) {
    Addr player, body;
    memcpy(&player, rows + 64 * i, sizeof(player));
    memcpy(&body, rows + 64 * i + sizeof(Addr), sizeof(body));
    if (body != target) continue;
    unsigned slot;
    return spot_player_valid(player, 3 - spot_local_team, &slot)
      && spot_ptr(player + 0x1d18) == target && spot_soldier_alive(target);
  }
  return false;
}

static bool spot_mount_due(ULONGLONG now) {
  if (!spot_mounted_interval_ms) return true;
  return now - __atomic_load_n(&spot_mount_at, __ATOMIC_RELAXED) >= spot_mounted_interval_ms;
}
static bool spot_mount_take(ULONGLONG now) {
  if (!spot_mounted_interval_ms) return true;
  ULONGLONG last = __atomic_load_n(&spot_mount_at, __ATOMIC_RELAXED);
  if (now - last < spot_mounted_interval_ms) return false;
  return __atomic_compare_exchange_n(&spot_mount_at, &last, now, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

static void spot_mounted(Addr owner, Addr target, const SpotVec *a, const SpotVec *b, ULONGLONG now) {
  if (__atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE) < 0) return;
  float range = fmaxf(spot_ranges[SPOT_INF], fmaxf(spot_ranges[SPOT_VEH], spot_ranges[SPOT_AA]));
  if (!spot_within(*a, *b, range)) return;
  if (!spot_mount_take(now)) { InterlockedIncrement(&perf_local()->throttled); return; }
  if (!TryAcquireSRWLockExclusive(&spot_lock)) return;
  if (spot_check_engine()) {
    spot_frame();
    unsigned slot, bot_index;
    Addr vt = spot_ptr(target);
    bool inf = vt == spot_game + SOLDIER_VT;
    bool eligible = inf ? now >= spot_priority_until[SPOT_INF] && spot_near(*a, *b, SPOT_INF) :
      vt == spot_game + VEHICLE_VT && (now >= spot_priority_until[SPOT_VEH] || now >= spot_priority_until[SPOT_AA]);
    Addr player = 0;
    if (eligible && spot_ensure_roster(now)) player = spot_mounted_bot(owner, &slot, &bot_index, now);
    if (player) {
      int kind = inf ? (spot_mounted_enemy_soldier(target) ? SPOT_INF : -1) : spot_vehicle_kind(target, spot_local_team);
      if (kind >= 0) spot_apply(player, slot, bot_index, target, (unsigned)kind, *a, *b, now);
    }
  }
  ReleaseSRWLockExclusive(&spot_lock);
}

static bool spot_after_ray(const SpotVec *a, const SpotVec *b, Addr owner, Addr target, float tolerance) {
  typedef bool (*Ray)(const SpotVec *, const SpotVec *, Addr, Addr, float);
  uint64_t ray_key = 0;
  bool clear = false;
  if (!perf_ray_lookup(a, b, owner, target, &ray_key, &clear)) {
    clear = ((Ray)(spot_mod + MOD_RAY))(a, b, owner, target, tolerance);
    if (ray_key) perf_ray_store(ray_key, clear);
  }
  if (!spot_enabled) return clear;
  LONG64 started = spot_enter();
  if (clear && __atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE) >= 0) {
    ULONGLONG now = GetTickCount64();          /* interval gate before any RPM or lock */
    if (!spot_mount_due(now)) InterlockedIncrement(&perf_local()->throttled);
    else if (!__atomic_load_n((BYTE *)(spot_mod + MOD_SIGHT_DEFERRED), __ATOMIC_RELAXED))
      spot_mounted(owner, target, a, b, now);
  }
  spot_exit(started);
  return clear;
}
static unsigned char spot_after_cached_ray(Addr cache, const SpotVec *a, const SpotVec *b,
                                           Addr owner, Addr target, Addr sensor, float tolerance) {
  typedef unsigned char (*Ray)(Addr, const SpotVec *, const SpotVec *, Addr, Addr, Addr, float);
  unsigned char clear = ((Ray)(spot_mod + MOD_CACHED_RAY))(cache, a, b, owner, target, sensor, tolerance);
  if (!spot_enabled) return clear;
  LONG64 started = spot_enter();
  /* A cached hit is valid for combat smoothing but is not sufficient for a new spot. */
  if (clear && __atomic_load_n(&spot_engine, __ATOMIC_ACQUIRE) >= 0) {
    ULONGLONG now = GetTickCount64();          /* interval gate before any RPM or lock */
    if (!spot_mount_due(now)) InterlockedIncrement(&perf_local()->throttled);
    else if (!__atomic_load_n((BYTE *)(spot_mod + MOD_SIGHT_DEFERRED), __ATOMIC_RELAXED) &&
             spot_ptr(cache + 56) == __atomic_load_n((uint64_t *)(spot_mod + MOD_TICK), __ATOMIC_RELAXED))
      spot_mounted(owner, target, a, b, now);
  }
  spot_exit(started);
  return clear;
}

typedef struct { unsigned rva; unsigned char expect[5]; Addr dest; unsigned char applied[5]; } SpotHook;
static SpotHook spot_hooks[] = {
  {0x0b9c01, {0xe8,0x5a,0xd2,0xfa,0xff}, (Addr)spot_after_scan, {0}},
  {0x058dac, {0xe8,0xdf,0xe5,0x06,0x00}, (Addr)spot_after_cached_ray, {0}},
  {0x058e43, {0xe8,0x38,0x79,0x02,0x00}, (Addr)spot_after_ray, {0}}
};
#define SPOT_NHOOK (sizeof(spot_hooks) / sizeof(*spot_hooks))

static unsigned char *spot_relay(Addr base, size_t bytes) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  const Addr gran = si.dwAllocationGranularity;
  Addr scan = (base + gran - 1) & ~(gran - 1);
  Addr end = (base <= UINTPTR_MAX - (Addr)0x70000000u) ? (base + (Addr)0x70000000u) : UINTPTR_MAX;
  MEMORY_BASIC_INFORMATION b;
  while (scan < end && VirtualQuery((void *)scan, &b, sizeof(b))) {
    if (b.State == MEM_FREE && (Addr)b.BaseAddress + b.RegionSize - scan >= bytes) {
      unsigned char *p = VirtualAlloc((void *)scan, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (p) return p;
    }
    Addr next = ((Addr)b.BaseAddress + b.RegionSize + gran - 1) & ~(gran - 1);
    if (next <= scan) break;
    scan = next;
  }
  return NULL;
}

static bool spot_install_hooks(Addr mod) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  for (unsigned i = 0; i < SPOT_NHOOK; i++)
    if (!spot_bytes(mod + spot_hooks[i].rva, spot_hooks[i].expect, 5)) return false;
  unsigned char *relay = spot_relay(mod,si.dwPageSize);
  if (!relay) return false;
  Addr pages[SPOT_NHOOK];
  DWORD prot[SPOT_NHOOK], old;
  unsigned np = 0;
  for (unsigned i = 0; i < SPOT_NHOOK; i++) {
    unsigned char *p = relay + 16 * i;
    intptr_t d = (intptr_t)(Addr)p - (intptr_t)(mod + spot_hooks[i].rva + 5);
    if (d < INT32_MIN || d > INT32_MAX) {
      VirtualFree(relay, 0, MEM_RELEASE);
      return false;
    }
    memcpy(p, "\xff\x25\x00\x00\x00\x00", 6);
    memcpy(p + 6, &spot_hooks[i].dest, sizeof(Addr));
    int32_t disp = (int32_t)d;
    spot_hooks[i].applied[0] = 0xe8;
    memcpy(spot_hooks[i].applied + 1, &disp, sizeof(disp));
  }
  if (!VirtualProtect(relay, si.dwPageSize, PAGE_EXECUTE_READ, &old)) goto rollback;
  FlushInstructionCache(GetCurrentProcess(), relay, si.dwPageSize);
  for (unsigned i = 0; i < SPOT_NHOOK; i++) {
    Addr page = (mod + spot_hooks[i].rva) & ~((Addr)si.dwPageSize - 1);
    unsigned j;
    for (j = 0; j < np && pages[j] != page; j++);
    if (j == np) {
      if (!VirtualProtect((void *)page, si.dwPageSize, PAGE_EXECUTE_READWRITE, prot + np)) goto rollback;
      pages[np++] = page;
    }
  }
  spot_mod = mod;
  for (unsigned i = 0; i < SPOT_NHOOK; i++) {
    unsigned char *addr = (unsigned char *)(mod + spot_hooks[i].rva);
    memcpy(addr, spot_hooks[i].applied, 5);
    FlushInstructionCache(GetCurrentProcess(), addr, 5);
  }
  while (np) { --np; VirtualProtect((void *)pages[np], si.dwPageSize, prot[np], &old); }
  InterlockedExchange(&spot_hooks_on, 1);
  return true;
rollback:
  while (np) { --np; VirtualProtect((void *)pages[np], si.dwPageSize, prot[np], &old); }
  VirtualFree(relay, 0, MEM_RELEASE);
  return false;
}

/* Stage 1 install: check INI flag and BF1BOT's 3 CALL sites only; native EXE checks are deferred until Stage 2. */
static void spot_install(HMODULE mod) {
  spot_load_config(g_spotpath);
  plog("spot_config inf=%u veh=%u aa=%u bot_cd=%u target_cd=%u max_ps=%u min_ms=%u fail_cd=%u mount_ms=%u",
       (unsigned)spot_ranges[SPOT_INF], (unsigned)spot_ranges[SPOT_VEH],
       (unsigned)spot_ranges[SPOT_AA], spot_bot_cooldown_ms, spot_target_cooldown_ms,
       spot_max_per_sec, spot_min_interval_ms, spot_fail_cooldown_ms, spot_mounted_interval_ms);
  perf_lod_enabled = GetPrivateProfileIntW(L"performance", L"enable_multibot_lod", 1, g_tweakpath) == 1;
  nav_dump_enabled = GetPrivateProfileIntW(L"performance", L"dump_navgrid", 0, g_tweakpath) == 1;
  hpa_nav_enabled = GetPrivateProfileIntW(L"performance", L"enable_hpa_nav", 1, g_tweakpath) == 1;
  hpa_nav_smoothing = GetPrivateProfileIntW(L"performance", L"hpa_nav_smoothing", 1, g_tweakpath) == 1;
  hpa_nav_crowd_spread = GetPrivateProfileIntW(L"performance", L"hpa_nav_crowd_spread", 1, g_tweakpath) == 1;
  hpa_nav_hot_enabled = GetPrivateProfileIntW(L"performance", L"hpa_nav_hot", 1, g_tweakpath) == 1;
  hpa_nav_trail_enabled = GetPrivateProfileIntW(L"performance", L"hpa_nav_trail", 1, g_tweakpath) == 1;
  hpa_nav_trace_enabled = GetPrivateProfileIntW(L"performance", L"hpa_nav_trace", 0, g_tweakpath) == 1;
  unsigned hot_ms = (unsigned)GetPrivateProfileIntW(L"performance", L"hpa_nav_hot_log_ms", 2000, g_tweakpath);
  if (hot_ms >= 500 && hot_ms <= 30000) hpa_nav_hot_log_ms = hot_ms;
  plog("perf_lod enabled=%d adaptive=1 min_bots=%u ray_slots=%u ray_stripes=%u nav_dump=%d hpa_nav=%d smooth=%d crowd=%d hot=%d trail=%d trace=%d hot_ms=%u",
       (int)perf_lod_enabled, (unsigned)PERF_LOD_MIN_BOTS, (unsigned)PERF_RAY_SLOTS,
       (unsigned)PERF_RAY_STRIPES, (int)nav_dump_enabled,
       (int)hpa_nav_enabled, (int)hpa_nav_smoothing, (int)hpa_nav_crowd_spread,
       (int)hpa_nav_hot_enabled, (int)hpa_nav_trail_enabled, (int)hpa_nav_trace_enabled, hpa_nav_hot_log_ms);
  if (!spot_enabled && !perf_lod_enabled) {
    plog("spot_hooks disabled: enable_auto_spot and enable_multibot_lod are off");
    return;
  }
  if (spot_install_hooks((Addr)mod)) {
    if (perf_lod_enabled) perf_lod_start_worker();
    plog("spot_hooks installed=%u", (unsigned)SPOT_NHOOK);
  } else plog("spot_hooks disabled: BF1BOT EXPECT or relay protection failed");
}

static void spot_watchdog(void) {
  if (!InterlockedCompareExchange(&spot_hooks_on, 0, 0)) return;
  unsigned ok = 0;
  for (unsigned i = 0; i < SPOT_NHOOK; i++)
    ok += spot_bytes(spot_mod + spot_hooks[i].rva, spot_hooks[i].applied, 5);
  plog("spot_hooks watchdog intact=%u total=%u", ok, (unsigned)SPOT_NHOOK);
}

/* The two relays run inside native AutoBoard, after its activity/retreat gates. */
static Addr vehicle_mod;
static bool vehicle_hooks_on, passenger_approach, repair_takeover;
static SRWLOCK vehicle_track_lock = SRWLOCK_INIT;
static struct {
  Addr world, vehicle, driver;
  uint64_t tick;
  SpotVec pos;
  bool slow;
} vehicle_track;

static bool vehicle_slow(Addr world, Addr vehicle, Addr driver, uint64_t tick, SpotVec pos) {
  AcquireSRWLockExclusive(&vehicle_track_lock);
  uint64_t elapsed = tick - vehicle_track.tick;
  if (vehicle_track.world != world || vehicle_track.vehicle != vehicle ||
      vehicle_track.driver != driver || elapsed > 90) {
    vehicle_track.world = world;
    vehicle_track.vehicle = vehicle;
    vehicle_track.driver = driver;
    vehicle_track.tick = tick;
    vehicle_track.pos = pos;
    vehicle_track.slow = false;
  } else if (elapsed >= 12) {
    float x = pos.x - vehicle_track.pos.x, y = pos.y - vehicle_track.pos.y;
    float z = pos.z - vehicle_track.pos.z;
    float travel = 2.5f * (float)elapsed / 60.0f;
    vehicle_track.slow = x*x + y*y + z*z <= travel*travel;
    vehicle_track.pos = pos;
    vehicle_track.tick = tick;
  }
  bool slow = vehicle_track.slow;
  ReleaseSRWLockExclusive(&vehicle_track_lock);
  return slow;
}

typedef struct {
  Addr entity, seats;
  unsigned count, team;
  BYTE transform[0x38];
  SpotVec pos;
  BYTE reserved[0x24];
  char model[0xc0];
} CrewSnapshot;
_Static_assert(offsetof(CrewSnapshot, pos) == 0x50 && offsetof(CrewSnapshot, model) == 0x80,
               "native vehicle snapshot layout");

typedef Addr (*CrewRead)(Addr);
typedef BYTE (*CrewPredicate)(Addr);
typedef unsigned (*CrewClass)(const char *, const char *);

/* ---- vehicle hot-path caches: one RPM per 8 ms instead of one per hook call ---- */
static ULONGLONG veh_cache_at;
static Addr veh_cache_mod, veh_cache_world;
static uint64_t veh_cache_tick;

static void veh_cache_refresh(Addr mod) {
  if (!mod) return;
  ULONGLONG now = GetTickCount64();
  if (veh_cache_at && veh_cache_mod == mod && now - veh_cache_at < 8) return;
  Addr world = spot_ptr(mod + 0xbadbe8);
  uint64_t tick = (uint64_t)spot_ptr(mod + MOD_TICK);
  if (world) { veh_cache_mod = mod; veh_cache_world = world; veh_cache_at = now; }
  if (tick) { veh_cache_mod = mod; veh_cache_tick = tick; veh_cache_at = now; }
}
static Addr world_now(Addr mod) {
  if (!mod) return 0;
  veh_cache_refresh(mod);
  return veh_cache_mod == mod ? veh_cache_world : spot_ptr(mod + 0xbadbe8);
}
static uint64_t tick_now(Addr mod) {
  veh_cache_refresh(mod);
  return veh_cache_tick;
}

/* Per (vehicle, driver, bot, tick) memo. 0x6CBD1 and 0x6CF55 evaluate the same slot in
   one AI tick, so the second pass reuses the first one instead of re-running it. */
typedef struct {
  Addr entity, driver, mod;
  unsigned bot;
  uint64_t tick;
  unsigned char model_valid, model_ok;
  unsigned char ent_valid, ent_ok;
  unsigned char target_valid, target_ok, in_range;
} CrewMemo;
#define CREW_MEMO 64
static CrewMemo crew_memo[CREW_MEMO];

static CrewMemo *crew_memo_get(const CrewSnapshot *v, Addr driver, const BYTE *frame) {
  unsigned bot = 0;
  memcpy(&bot, frame + 0x74, sizeof(bot));
  uint64_t tick = tick_now(vehicle_mod);
  CrewMemo *m = crew_memo + (((v->entity >> 4) ^ (v->entity >> 11) ^ (driver >> 4) ^ bot) & (CREW_MEMO - 1));
  if (!tick || m->entity != v->entity || m->driver != driver || m->bot != bot || m->tick != tick) {
    memset(m, 0, sizeof(*m));
    m->entity = v->entity;
    m->driver = driver;
    m->bot = bot;
    m->tick = tick;
  }
  return m;
}
static bool crew_model_ok(Addr mod, const CrewSnapshot *v, CrewMemo *m) {
  if (!mod) return false;
  if (m && m->mod == mod && m->model_valid) return m->model_ok != 0;
  bool ok = !((CrewPredicate)(mod + 0x730c0))((Addr)v->model) &&
            ((CrewClass)(mod + 0x7d6a0))(v->model, NULL) == 2;
  if (m && (!m->mod || m->mod == mod)) { m->mod = mod; m->model_valid = 1; m->model_ok = ok; }
  return ok;
}
static bool driver_entity_ok(Addr driver, const CrewSnapshot *v, CrewMemo *m) {
  if (!driver) return false;
  if (m && m->ent_valid) return m->ent_ok != 0;
  bool ok = spot_ptr(driver + 0x1d38) == v->entity;
  if (m) { m->ent_valid = 1; m->ent_ok = ok; }
  return ok;
}

static bool vehicle_passenger_target(Addr driver, const CrewSnapshot *v, const BYTE *frame,
                                     bool *in_range, CrewMemo *m) {
  *in_range = false;
  if (m && m->target_valid) { *in_range = m->in_range != 0; return m->target_ok != 0; }
  bool ok = false;
  do {
    unsigned team;
    memcpy(&team, frame + 0x54, sizeof(team));
    if (!v->entity || !v->seats || v->count < 2 || v->count > 64 ||
        (team != 1 && team != 2) || (v->team && v->team != team) ||
        !v->model[0] || !memchr(v->model, 0, sizeof(v->model))) break;
    const SpotVec *bot;
    memcpy(&bot, frame + 0x78, sizeof(bot));
    const float dx = bot->x - v->pos.x, dz = bot->z - v->pos.z;
    const float d2 = dx*dx + dz*dz;
    if (!(d2 <= 18.0f * 18.0f && fabsf(bot->y - v->pos.y) < 3.0f)) break;
    if (!driver_entity_ok(driver, v, m) ||
        !((CrewPredicate)(vehicle_mod + 0xde380))(driver) ||
        ((unsigned (*)(Addr))(vehicle_mod + 0x40dd0))(driver + 0x1c34) != team ||
        !crew_model_ok(vehicle_mod, v, m)) break;

    bool vacant = false;
    for (unsigned i = 1; i < v->count && i <= 2; ++i) {
      Addr seat = 0, occupant = 0;
      if (read_exact((const void *)(v->seats + sizeof(Addr)*i), &seat, sizeof(seat)) && seat &&
          read_exact((const void *)(seat + 0xa8), &occupant, sizeof(occupant)) && !occupant) {
        vacant = true;
        break;
      }
    }
    if (!vacant) break;

    Addr world = world_now(vehicle_mod);
    uint64_t tick = tick_now(vehicle_mod);
    *in_range = d2 < 25.0f;
    ok = world && vehicle_slow(world, v->entity, driver, tick, v->pos);
  } while (0);
  if (m) { m->target_valid = 1; m->target_ok = ok; m->in_range = *in_range; }
  return ok;
}

static void observe_driver(Addr driver, const CrewSnapshot *v, const BYTE *frame, CrewMemo *m);

static Addr vehicle_candidate(Addr slot, const CrewSnapshot *v, const BYTE *frame) {
  LONG64 started = spot_enter();
  Addr driver = ((CrewRead)(vehicle_mod + 0x413e0))(slot);
  CrewMemo *m = driver ? crew_memo_get(v, driver, frame) : NULL;
  observe_driver(driver, v, frame, m);
  if (passenger_approach && driver) {
    bool in_range;
    if (vehicle_passenger_target(driver, v, frame, &in_range, m) && !in_range) driver = 0;
  }
  perf_exit(started, PERF_VEHICLE);
  return driver;
}

/* 0 = continue native checks and route; 1 = native cancellation; 2 = hand off to the next stock scan. */
static int vehicle_follow(Addr slot, const CrewSnapshot *v, const BYTE *frame, BYTE *record) {
  LONG64 started = spot_enter();
  int result = 0;
  do {
    Addr driver = ((CrewRead)(vehicle_mod + 0x413e0))(slot);
    if (!driver) { result = 0; break; }
    if (!passenger_approach) { result = 1; break; }
    CrewMemo *m = crew_memo_get(v, driver, frame);
    bool in_range;
    if (!vehicle_passenger_target(driver, v, frame, &in_range, m)) { result = 1; break; }
    if (!in_range) { result = 0; break; }

    uint64_t start, tick = tick_now(vehicle_mod);
    memcpy(&start, record + 0x40, sizeof(start));
    if (tick - start > 1800) { result = 1; break; }

    unsigned bot;
    const SpotVec *pos;
    Addr input;
    memcpy(&bot, frame + 0x74, sizeof(bot));
    memcpy(&pos, frame + 0x78, sizeof(pos));
    memcpy(&input, (const BYTE *)v - 0x10, sizeof(input));
    if (((BYTE (*)(unsigned, const SpotVec *, Addr))(vehicle_mod + 0xc8700))(bot, pos, input)) { result = 1; break; }

    ((void (*)(unsigned, const char *))(vehicle_mod + 0x76b40))(bot, "passenger_handoff");
    /* Only arrival skips the native 180-tick cancellation backoff; next scan still owns entry. */
    memcpy(record + 0x28, &tick, sizeof(tick));
    result = 2;
  } while (0);
  perf_exit(started, PERF_VEHICLE);
  return result;
}

static struct {
  unsigned rva, len;
  const char *expect;
  BYTE applied[14];
} vehicle_hooks[] = {
  {0x6cbd1, 5, "\xe8\x0a\x48\xfd\xff", {0}},
  {0x6cf55, 14, "\xe8\x86\x44\xfd\xff\x48\x85\xc0\x0f\x85\x34\x06\x00\x00", {0}},
};
#define VEHICLE_NHOOK (sizeof(vehicle_hooks) / sizeof(*vehicle_hooks))

static void vehicle_rel32(BYTE *at, Addr dest) {
  int32_t disp = (int32_t)(dest - (Addr)(at + 4));
  memcpy(at, &disp, sizeof(disp));
}

static bool vehicle_install_hooks(Addr mod) {
  for (unsigned i = 0; i < VEHICLE_NHOOK; ++i)
    if (!spot_bytes(mod + vehicle_hooks[i].rva, vehicle_hooks[i].expect, vehicle_hooks[i].len))
      return false;

  SYSTEM_INFO si;
  GetSystemInfo(&si);
  BYTE *relay = spot_relay(mod,si.dwPageSize);
  if (!relay) return false;
  /* Scan keeps the original CALL frame. Follow replaces CALL/test/jnz, so its entry RSP is pre-CALL. */
  static const BYTE scan[] =
    "\x48\x8d\x55\xf0" "\x4c\x8d\x44\x24\x08" "\xff\x25\0\0\0\0";
  static const BYTE follow[] =
    "\x48\x8d\x55\xf0" "\x49\x89\xe0" "\x4d\x89\xe9"
    "\xff\x15\x16\0\0\0" "\x83\xf8\x02" "\x0f\x84\0\0\0\0"
    "\x85\xc0" "\x0f\x85\0\0\0\0" "\xe9\0\0\0\0";
  BYTE *p = relay + 32;
  Addr scan_fn = (Addr)vehicle_candidate, follow_fn = (Addr)vehicle_follow;
  memcpy(relay, scan, sizeof(scan)-1);
  memcpy(relay + sizeof(scan)-1, &scan_fn, sizeof(scan_fn));
  memcpy(p, follow, sizeof(follow)-1);
  memcpy(p + sizeof(follow)-1, &follow_fn, sizeof(follow_fn));
  vehicle_rel32(p + 21, mod + 0x6d5a6);
  vehicle_rel32(p + 29, mod + 0x6d597);
  vehicle_rel32(p + 34, mod + 0x6cf63);

  DWORD old;
  if (!VirtualProtect(relay, si.dwPageSize, PAGE_EXECUTE_READ, &old) ||
      !FlushInstructionCache(GetCurrentProcess(), relay, si.dwPageSize)) {
    VirtualFree(relay, 0, MEM_RELEASE);
    return false;
  }
  unsigned pages = 0;
  for (unsigned i = 0; i < VEHICLE_NHOOK; ++i) {
    BYTE *at = (BYTE *)mod + vehicle_hooks[i].rva;
    size_t len = vehicle_hooks[i].len;
    Addr mask = ~((Addr)si.dwPageSize - 1);
    if (!allow_page(g_patch_pages, &pages, (BYTE *)((Addr)at & mask), si.dwPageSize) ||
        !allow_page(g_patch_pages, &pages, (BYTE *)((Addr)(at + len - 1) & mask), si.dwPageSize)) {
      restore_pages(g_patch_pages, pages, si.dwPageSize);
      VirtualFree(relay, 0, MEM_RELEASE);
      return false;
    }
    BYTE *bytes = vehicle_hooks[i].applied;
    memset(bytes, 0x90, len);
    bytes[0] = i ? 0xe9 : 0xe8;
    int32_t d = (int32_t)((Addr)(i ? p : relay) - (Addr)(at + 5));
    memcpy(bytes + 1, &d, sizeof(d));
  }
  vehicle_mod = mod;
  for (unsigned i = 0; i < VEHICLE_NHOOK; ++i) {
    BYTE *at = (BYTE *)mod + vehicle_hooks[i].rva;
    memcpy(at, vehicle_hooks[i].applied, vehicle_hooks[i].len);
    FlushInstructionCache(GetCurrentProcess(), at, vehicle_hooks[i].len);
  }
  restore_pages(g_patch_pages, pages, si.dwPageSize);
  return true;
}

static void vehicle_install(HMODULE mod) {
  passenger_approach=GetPrivateProfileIntW(L"vehicles", L"enable_passenger_approach", 1, g_tweakpath)==1;
  if (!passenger_approach && !repair_takeover) {
    plog("vehicle_hooks disabled: enable_passenger_approach is off");
    return;
  }
  vehicle_hooks_on = vehicle_install_hooks((Addr)mod);
  plog(vehicle_hooks_on ? "vehicle_hooks installed=2" : "vehicle_hooks disabled: EXPECT or relay failed");
}

static void vehicle_watchdog(void) {
  if (!vehicle_hooks_on) return;
  unsigned ok = 0;
  for (unsigned i = 0; i < VEHICLE_NHOOK; ++i)
    ok += spot_bytes(vehicle_mod + vehicle_hooks[i].rva, vehicle_hooks[i].applied, vehicle_hooks[i].len);
  plog("vehicle_hooks watchdog intact=%u total=%u%s", ok, (unsigned)VEHICLE_NHOOK,
       ok == VEHICLE_NHOOK ? "" : " REVERTED detected; live code left untouched");
}

enum { R2_TAKEOVER, R2_PROMOTE, R2_UNSTUCK, R2_SPAWN, R2_REPUSH,
       R2_UNSTUCK_OK, R2_WAIT_CREW, R2_ABORT, R2_SHORT, R2_CREW_HOLD, R2_DRIVER_HOLD, R2_BOARD_CREW,
       R2_REJOIN_REJECT, R2_CORNER_LEG, R2_ESCAPE_NO_PROGRESS, R2_SIDE_LEG, R2_NSTATS };
static bool repair_unstuck, repair_ops;
static unsigned repair_delay_ms;
/* Unstuck tuning (bf1bot_tweaks.ini [vehicles]); defaults match the shipped INI. */
static unsigned unstuck_trigger_ms = 1200, unstuck_reverse_ms = 2800, unstuck_forward_ms = 800;
static unsigned unstuck_max_attempts = 4;
static float unstuck_speed_max = 0.85f, unstuck_min_move_m = 1.5f;
static Addr repair_mod;
/* Each native search is owned by its simulation thread. Its open set lives
   across ticks, and the caller expires the request at 300 ticks. */
enum { PATH_CLOCK_NODES = 32 };
static _Thread_local struct {
  uint64_t tick;
  unsigned generation, work_units, previous_units;
} path_work;
static volatile LONG path_full_steps, path_reduced_steps;

static int infantry_path_step(Addr query, int nodes, double milliseconds, uint64_t started) {
  const uint64_t tick=__atomic_load_n((uint64_t *)(repair_mod+MOD_TICK),__ATOMIC_RELAXED);
  const unsigned generation=__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED);
  if (tick!=path_work.tick || generation!=path_work.generation) {
    path_work.previous_units=generation==path_work.generation && tick>path_work.tick &&
                             tick-path_work.tick==1 ? path_work.work_units : 0;
    path_work.tick=tick;
    path_work.generation=generation;
    path_work.work_units=0;
  }
  unsigned demand=path_work.work_units+PATH_CLOCK_NODES;
  if (path_work.previous_units>demand) demand=path_work.previous_units;
  /* Share three stock slices as contention grows. Keep making progress on
     every call, and grant the original budget for the latter half of a
     request's lifetime so a long route can finish before native expiry. */
  double budget=milliseconds;
  if (demand>3*PATH_CLOCK_NODES && started<=tick && tick-started<150) {
    double share=2.4*PATH_CLOCK_NODES/demand;
    if (share<0.25) share=0.25;
    if (share<budget) budget=share;
    /* Native time checks are 32 pops apart. Bound a busy young search to
       two such blocks; a pending search retains its heap for next tick. */
    if (budget<milliseconds && demand>=8*PATH_CLOCK_NODES && nodes>2*PATH_CLOCK_NODES)
      nodes=2*PATH_CLOCK_NODES;
  }
  InterlockedIncrement(budget<milliseconds ? &path_reduced_steps : &path_full_steps);
  typedef int (*NativeStep)(Addr,int,double);
  static _Thread_local unsigned sequence;
  LONG64 sample=(++sequence&15u)==0 ? spot_enter() : 0;
  int state=hpa_nav_try_step(query);
  if (state==HPA_NAV_FALLBACK) {
    state=((NativeStep)(repair_mod+0x120e0))(query,nodes,budget);
  }
  if (sample) perf_exit(sample,PERF_PATH);
  unsigned units=PATH_CLOCK_NODES;
  if (state==1 && started==tick) {
    /* Native A* checks elapsed time every 32 heap pops. On success the
       owned query records expanded nodes at +0x38, excluding the goal. */
    unsigned expanded;
    memcpy(&expanded,(const void *)(query+0x38),sizeof(expanded));
    if (expanded<PATH_CLOCK_NODES) units=expanded+1;
  }
  path_work.work_units+=units;
  return state;
}

static volatile LONG repair_counts[R2_NSTATS];
static void repair_metric(unsigned field) {
  InterlockedIncrement(repair_counts + field);
}

typedef struct {
  const char *reason;
  ULONGLONG ms, start_tick, end_tick;
  Addr entity;
  float dist2, spd0, spd1;
  SpotVec p0, p1;
  unsigned bot;
  LONG ready;
} RecoverySample;
static RecoverySample recovery_samples[6];
static LONG sample_count;

static void repair_summary(void) {
  static unsigned printed;
  while (printed<6 && __atomic_load_n(&recovery_samples[printed].ready,__ATOMIC_ACQUIRE)) {
    RecoverySample *d=&recovery_samples[printed++];
    plog("veh_unstuck_dbg reason=%s ms=%llu dist=%.3f spd0=%.3f spd1=%.3f bot=%u p0=(%.3f,%.3f) p1=(%.3f,%.3f) entity=%p start_tick=%llu end_tick=%llu",
         d->reason,d->ms,sqrtf(d->dist2),d->spd0,d->spd1,d->bot,
         d->p0.x,d->p0.z,d->p1.x,d->p1.z,(void *)d->entity,d->start_tick,d->end_tick);
  }
  LONG count[R2_NSTATS];
  for (unsigned i=0; i<R2_NSTATS; ++i) count[i] = InterlockedExchange(repair_counts+i, 0);
  plog("v35_stats takeover=%ld seat_promote=%ld veh_unstuck=%ld unstuck_ok=%ld wait_crew=%ld "
       "ops_spawn_override=%ld ops_repush=%ld unstuck_abort=%ld unstuck_short=%ld crew_route_grace=%ld driver_route_grace=%ld board_crew=%ld "
       "rejoin_turn_reject=%ld corner_detour_leg=%ld escape_no_progress=%ld side_detour_leg=%ld",
       count[R2_TAKEOVER],count[R2_PROMOTE],count[R2_UNSTUCK],count[R2_UNSTUCK_OK],
       count[R2_WAIT_CREW],count[R2_SPAWN],count[R2_REPUSH],count[R2_ABORT],count[R2_SHORT],count[R2_CREW_HOLD],count[R2_DRIVER_HOLD],count[R2_BOARD_CREW],
       count[R2_REJOIN_REJECT],count[R2_CORNER_LEG],count[R2_ESCAPE_NO_PROGRESS],count[R2_SIDE_LEG]);
}

static float distance_xz2(SpotVec a, SpotVec b) {
  float x=a.x-b.x, z=a.z-b.z;
  return x*x+z*z;
}

typedef struct { Addr world, vehicle, seats; ULONGLONG seen, human_at, vacant_at, retry_at;
                 unsigned char waiting; } SeatGrace;
static SeatGrace seat_grace[64];

static unsigned seat_bucket(Addr vehicle) {
  return (unsigned)((vehicle>>4)^(vehicle>>13))&63;
}
static SeatGrace *seat_state(const CrewSnapshot *v, ULONGLONG now) {
  Addr world = world_now(repair_mod);
  unsigned start=seat_bucket(v->entity);
  SeatGrace *oldest=seat_grace+(start & 63);
  for (unsigned i=0; i<64; ++i) {
    SeatGrace *s=seat_grace+((start+i) & 63);
    if (!s->vehicle) { oldest=s; break; }
    if (s->vehicle==v->entity) {
      if (world && world==s->world && v->seats==s->seats && now-s->seen<=12000) {
        s->seen=now;
        return s;
      }
      oldest=s;
      break;
    }
    if (s->seen<oldest->seen) oldest=s;
  }
  *oldest=(SeatGrace){.world=world,.vehicle=v->entity,.seats=v->seats,.seen=now};
  return oldest;
}

static bool crew_ground_m(const CrewSnapshot *v, unsigned team, Addr mod, CrewMemo *m) {
  return v->entity && v->seats && v->count && v->count<=64 && (team==1 || team==2) &&
    (!v->team || v->team==team) && v->model[0] && memchr(v->model,0,sizeof(v->model)) &&
    crew_model_ok(mod, v, m);
}

/* A missing seat object is not a free seat. */
static Addr seat_occupant(const CrewSnapshot *v, unsigned seat) {
  Addr at=spot_ptr(v->seats+8*seat), player;
  return at && spot_read(at+0xa8,&player,sizeof(player)) ? player : UINTPTR_MAX;
}

static volatile LONG seat_ready_cached;   /* 1 = verified once; never re-probed */
static ULONGLONG seat_ready_at;           /* retry throttle while not ready yet */
static bool seat_engine_ready(void) {
  if (__atomic_load_n(&seat_ready_cached, __ATOMIC_ACQUIRE) == 1) return true;
  ULONGLONG now = GetTickCount64();
  if (seat_ready_at && now - seat_ready_at < 500) return false;
  seat_ready_at = now;
  static const BYTE expected[] = {0x48,0x8b,0xc4,0x41,0x56,0x48,0x83,0xec,0x70,
                                  0x48,0xc7,0x40,0xa8,0xfe,0xff,0xff,0xff};
  Addr f = spot_game + 0xd461d0;
  bool ok = spot_game && spot_ptr(repair_mod+0xeca360)==spot_game &&
         spot_executable(f) && spot_bytes(f,expected,sizeof(expected));
  if (ok) __atomic_store_n(&seat_ready_cached, 1, __ATOMIC_RELEASE);
  return ok;
}

static void observe_driver(Addr driver, const CrewSnapshot *v, const BYTE *frame, CrewMemo *m) {
  if (!repair_takeover || !driver || !repair_mod) return;
  unsigned team;
  memcpy(&team,frame+0x54,sizeof(team));
  if (!crew_ground_m(v,team,repair_mod,m) || !driver_entity_ok(driver,v,m) ||
      !((CrewPredicate)(repair_mod+0xde380))(driver)) return;
  ULONGLONG now=GetTickCount64();
  SeatGrace *s=seat_state(v,now);
  s->human_at=now;
  s->vacant_at=0;
}

/* Called after validating a friendly ground vehicle with a vacant driver. */
static BYTE crew_has_priority(const CrewSnapshot *v) {
  ULONGLONG now=GetTickCount64();
  SeatGrace *s=seat_state(v,now);
  if (!s->vacant_at) s->vacant_at=now;
  if (s->human_at && s->vacant_at-s->human_at<12000 &&
      now-s->vacant_at<repair_delay_ms) {
    if (!s->waiting) { s->waiting=1; repair_metric(R2_WAIT_CREW); }
    return 1;
  }
  s->waiting=0;
  if (now-s->vacant_at >= repair_delay_ms+1200 || !seat_engine_ready()) return 0;
  const unsigned roster = spot_int(repair_mod+0xbadc18);
  if (roster>255) return 0;
  Addr players[255];            /* one bulk read replaces up to 255 per-seat RPMs */
  if (!roster || !spot_read(repair_mod+0xbb1c00, players, roster*sizeof(*players))) return 0;
  for (unsigned i=1; i<v->count; ++i) {
    Addr p=seat_occupant(v,i);
    if (!p || p==UINTPTR_MAX) continue;
    for (unsigned j=0; j<roster; ++j) if (players[j]==p) return 1;
  }
  return 0;
}

static BYTE repair_wait_crew_calc(const CrewSnapshot *v, unsigned team) {
  return crew_ground_m(v,team,repair_mod,NULL) && seat_occupant(v,0)==0 && crew_has_priority(v);
}

typedef BYTE (*NativeSeatEnter)(Addr,Addr,unsigned);
static bool claim_driver_allowed(Addr player,Addr entity);

/* The foot approach has already checked distance, height, combat area and the
   engine's offered seat. Some hull entrances offer only a side seat. */
static BYTE repair_board_crew(unsigned bot, const CrewSnapshot *v, Addr player, unsigned seat) {
  unsigned roster=spot_int(repair_mod+0xbadc18);
  if (!player || !seat || seat>=v->count || bot>=roster || roster>255 ||
      spot_ptr(repair_mod+0xbb1c00+8*bot)!=player) return 0;
  unsigned team=spot_int(player+0x1c34);
  Addr soldier=spot_ptr(player+0x1d18), attached=spot_ptr(player+0x1d38), controlled=spot_ptr(player+0x1d58);
  if (!soldier || (attached && attached!=soldier) || (controlled && controlled!=soldier) ||
      !crew_ground_m(v,team,repair_mod,NULL) ||
      seat_occupant(v,0)!=0 || seat_occupant(v,seat)!=0 || !seat_engine_ready() ||
      crew_has_priority(v)) return 0;
  NativeSeatEnter enter=(NativeSeatEnter)(spot_game+0xd461d0);
  if (!enter(player,v->entity,seat) || spot_ptr(player+0x1d38)!=v->entity ||
      spot_int(player+0x1d30)!=seat || seat_occupant(v,seat)!=player) return 0;

  repair_metric(R2_BOARD_CREW);
  return 1;
}

enum { CREW_NATIVE_EXIT, CREW_WAIT_DRIVER, CREW_PROMOTED };
static BYTE promote_to_driver(const CrewSnapshot *v, Addr player, ULONGLONG now,
                              NativeSeatEnter enter) {
  unsigned seat=spot_int(player+0x1d30), team=spot_int(player+0x1c34);
  if (!seat || seat>=v->count || !crew_ground_m(v,team,repair_mod,NULL) ||
      seat_occupant(v,seat)!=player || spot_ptr(player+0x1d38)!=v->entity) return CREW_NATIVE_EXIT;
  SeatGrace *s=seat_state(v,now);
  if (seat_occupant(v,0)!=0) { s->vacant_at=s->retry_at=0; return CREW_NATIVE_EXIT; }
  if (!s->vacant_at) s->vacant_at=now;
  if (!enter) return CREW_NATIVE_EXIT;
  ULONGLONG age=now-s->vacant_at;
  /* A human-reserved seat or a failed transfer leaves gunners at their
     posts for a bounded window. Different seats resume idle exit in turn. */
  unsigned stagger=100*((seat-1)%8);
  BYTE fallback=age<repair_delay_ms+1200+stagger ? CREW_WAIT_DRIVER : CREW_NATIVE_EXIT;
  if (!claim_driver_allowed(player,v->entity)) return fallback;
  if (age<repair_delay_ms || now<s->retry_at) return fallback;
  s->retry_at=now+600;
  BYTE ok=enter(player,v->entity,0);
  if (!ok || spot_int(player+0x1d30)!=0 || spot_ptr(player+0x1d38)!=v->entity ||
      seat_occupant(v,0)!=player) return fallback;
  repair_metric(R2_PROMOTE);
  return CREW_PROMOTED;
}

static void mounted_driver(unsigned bot,const CrewSnapshot *v) {
  ((void (*)(unsigned,const CrewSnapshot *))(repair_mod+0xeb1f0))(bot,v);
  if (v->count<2 || v->count>64 || !v->seats) return;
  unsigned start=seat_bucket(v->entity);
  for (unsigned i=0;i<64;++i) {
    SeatGrace *s=seat_grace+((start+i)&63);
    if (!s->vehicle) return;
    if (s->vehicle!=v->entity) continue;
    if (s->seats==v->seats && s->vacant_at) {
      Addr driver=seat_occupant(v,0);
      if (driver && driver!=UINTPTR_MAX) s->vacant_at=s->retry_at=0;
    }
    return;
  }
}

/* Only the stock "passenger has no driver" decision reaches this handler.
   Other exit reasons and ordinary gunner updates still run while waiting. */
static BYTE repair_promote_calc(unsigned bot, const CrewSnapshot *v, Addr player) {
  if (bot>=255 || spot_ptr(repair_mod+0xbb1c00+8*bot)!=player) return CREW_NATIVE_EXIT;
  NativeSeatEnter enter=seat_engine_ready() ? (NativeSeatEnter)(spot_game+0xd461d0) : NULL;
  return promote_to_driver(v,player,GetTickCount64(),enter);
}

static void repair_takeover_count_calc(unsigned confirmed, unsigned vehicle_class) {
  if (confirmed && vehicle_class==2) repair_metric(R2_TAKEOVER);
}

typedef struct { uint64_t expires; float heading; BYTE reverse; } FailedEscape;
typedef struct {
  SpotVec origin,target,blocked_at;
  uint64_t until,last_tick,remember_until;
  unsigned goal,samples,next;
  float heading,start_error;
  BYTE reverse;
  bool advanced;
  FailedEscape failed[6];
} EscapeFeedback;

typedef struct {
  Addr world,key;
  SpotVec obstruction, move_from, last_pos;
  ULONGLONG until, last, move_at, tick_at, cooldown_until;
  uint64_t start_tick, last_sample_tick;
  unsigned generation, assignment, attempt;
  unsigned long long stall_ms;
  unsigned char phase;      /* 0 idle, 1 reversing, 2 following native steering */
  bool tracking_contact;
  float turn, spd0, spd1, dist2, pivot_dir;
  EscapeFeedback escapes;
} VehicleRecovery;
static VehicleRecovery vehicle_recovery[256];

/* The native exit checks use the driver's last physical advance. A route reply
   starts a planning window, but does not itself advance that clock. */
enum { CREW_EXIT_TICKS=900, DRIVER_EXIT_TICKS=1800, ROUTE_GRACE_TICKS=240 };
enum { MOD_ROUTE_OWNER=0x613eb8, BUSY_LEG_DELAY=60, BUSY_LEG_INTERVAL=90 };
typedef struct {
  SpotVec from,hit;
  uint64_t tick,reply;
  unsigned routes;
  bool blocked,tried;
} RouteContact;
typedef struct {
  Addr entity;
  unsigned generation, slot_key;
  int goal, result;
  bool short_leg;
  SpotVec short_end;
  SpotVec failed_from,failed_goal;
  uint64_t failed_direct;
  int first_side;
  uint64_t wall_tick;
  SpotVec wall_pos;
  int wall_goal;
  unsigned wall_retries;
  RouteContact contact;
  uint64_t reply_tick, progress_tick, first_hold[2], busy_leg_due;
} RouteReply;
static RouteReply route_reply[256];
static SRWLOCK route_reply_lock=SRWLOCK_INIT;
typedef struct {
  Addr owner;
  unsigned generation,slot_key;
  int goal,count;
  uint64_t tick;
  SpotVec next[2];
} RejectedCorner;
static RejectedCorner rejected_corner[256];
static unsigned char corner_pending[256];

/* 0xb1a83 distinguishes a different driver's active search from this
   driver's own pending result. Both reach 0xb1ed7 and return -1. */
static bool other_route_owner(unsigned bot) {
  unsigned owner=__atomic_load_n((unsigned *)(repair_mod+MOD_ROUTE_OWNER),__ATOMIC_RELAXED);
  return owner<256 && owner!=bot;
}

/* 94284 is reached only after a definitive native sweep rejection. Capture
   neighbouring points before the stock driver releases its reservation and
   clears the route. The blocked corner stays in the native avoidance list. */
static void remember_rejected_corner(unsigned bot) {
  if (bot<256) {
    const BYTE *record=(const BYTE *)(repair_mod+0x522d10+bot*0xf30);
    RejectedCorner c={0};
    int cursor,count;
    memcpy(&cursor,record+0xc58,sizeof(cursor));
    memcpy(&count,record+0xc54,sizeof(count));
    memcpy(&c.owner,record,sizeof(c.owner));
    memcpy(&c.generation,record+8,sizeof(c.generation));
    memcpy(&c.slot_key,record+0xdc0,sizeof(c.slot_key));
    memcpy(&c.goal,record+0xc50,sizeof(c.goal));
    memcpy(&c.tick,(const void *)(repair_mod+MOD_TICK),sizeof(c.tick));
    if (c.owner && c.goal>=0 && cursor>=0 && count>1 && count<=256 && cursor<count-1 &&
        !record[0xc97] && !record[0xdc4] && !record[0xea2] && !record[0xf11]) {
      c.count=count-cursor-1;
      if (c.count>2) c.count=2;
      memcpy(c.next,record+0x3c+(cursor+1)*sizeof(SpotVec),c.count*sizeof(SpotVec));
    }
    AcquireSRWLockExclusive(&route_reply_lock);
    rejected_corner[bot]=c;
    __atomic_store_n(corner_pending+bot,c.count!=0,__ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&route_reply_lock);
  }
  ((void (*)(unsigned))(repair_mod+0x110a80))(bot);
}

static void remember_route_reply(const BYTE *record, unsigned bot, uint64_t tick, int result, bool short_leg) {
  if (bot>=256 || (Addr)record!=repair_mod+0x522d10+bot*0xf30) return;
  Addr entity;
  unsigned generation, slot_key;
  int goal;
  memcpy(&entity,record,sizeof(entity));
  memcpy(&generation,record+8,sizeof(generation));
  memcpy(&slot_key,record+0xdc0,sizeof(slot_key));
  if (!entity || generation!=__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED)) return;
  memcpy(&goal,record+0xc50,sizeof(goal));
  AcquireSRWLockExclusive(&route_reply_lock);
  RouteReply *r=&route_reply[bot];
  /* The driver rebuilds its row when any of these three fields changes at
     923fe..9241c. A stale callback must not rearm an older goal's window. */
  bool reset=r->entity!=entity || r->generation!=generation || r->slot_key!=slot_key;
  if (!reset && tick<r->reply_tick) {
    if (tick!=__atomic_load_n((uint64_t *)(repair_mod+MOD_TICK),__ATOMIC_RELAXED)) {
      ReleaseSRWLockExclusive(&route_reply_lock);
      return;
    }
    reset=true;
  }
  if (reset) *r=(RouteReply){.entity=entity,.generation=generation,.slot_key=slot_key};
  if (goal!=r->goal || result==1) r->contact=(RouteContact){0};
  /* A new goal invalidates the old reply, but cannot renew an unmoving vehicle's grace. */
  if (result==-1 && other_route_owner(bot)) {
    if (!r->busy_leg_due || goal!=r->goal || tick-r->reply_tick>2)
      r->busy_leg_due=tick+BUSY_LEG_DELAY;
  } else r->busy_leg_due=0;
  r->goal=goal;
  r->reply_tick=tick;
  r->result=result;
  r->short_leg=short_leg;
  r->failed_direct=0;
  __atomic_store_n(corner_pending+bot,0,__ATOMIC_RELEASE);
  if (short_leg) memcpy(&r->short_end,record+0x3c,sizeof(r->short_end));
  ReleaseSRWLockExclusive(&route_reply_lock);
}

static void repair_route_reply_calc(const BYTE *record, unsigned bot, uint64_t tick, int result) {
  remember_route_reply(record,bot,tick,result,false);
}

static bool static_route_hit(const BYTE *record) {
  unsigned kind=*(const unsigned *)(record+0xdf8);
  /* d5fdc reports a forward collision. d6146..d61db reports an actual
     floor hit outside the supported height range as kind 4. */
  return (kind==1 || kind==4) && !record[0xc95] && !record[0xea3] && !record[0xd4d] && !record[0xd4e];
}

static bool same_route_obstacle(SpotVec a,SpotVec b) {
  return distance_xz2(a,b)<4 && fabsf(a.y-b.y)<1.5f;
}

/* 94b7d..94bc7 refreshes the hit, clearance and dynamic-hit flag together. */
static void remember_route_contact(BYTE *record,unsigned bot,const CrewSnapshot *hull,uint64_t tick,
                                   bool on_route,VehicleRecovery *driver) {
  bool blocked=static_route_hit(record);
  if ((blocked ? !on_route : !driver->tracking_contact) ||
      (Addr)record!=repair_mod+0x522d10+bot*0xf30) return;
  SpotVec hit;
  memcpy(&hit,record+0xde0,sizeof(hit));
  AcquireSRWLockExclusive(&route_reply_lock);
  RouteReply *r=route_reply+bot;
  if (r->entity!=driver->key || r->generation!=driver->generation || r->slot_key!=driver->assignment) {
    driver->tracking_contact=false;
  } else if (!blocked) {
    /* Reversing can clear the nose for a few frames. A later full route
       can still return to this same obstacle, but a clear ray cannot detour. */
    r->contact.blocked=false;
    driver->tracking_contact=false;
  } else if (r->result>1 && r->goal>=0 && r->goal==*(const int *)(record+0xc50) && tick>=r->reply_tick &&
             !record[0xc97] && !record[0xdc4] && !record[0xea2] && !record[0xf11] &&
             r->generation==__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED) &&
             hull && hull->entity==r->entity && isfinite(hit.x) && isfinite(hit.y) && isfinite(hit.z) &&
             isfinite(hull->pos.x) && isfinite(hull->pos.y) && isfinite(hull->pos.z)) {
    RouteContact *c=&r->contact;
    bool same=c->routes && tick>=c->tick && tick-c->tick<=180 && same_route_obstacle(c->hit,hit) &&
              distance_xz2(c->from,hull->pos)<36 && fabsf(c->from.y-hull->pos.y)<2;
    if (!same) *c=(RouteContact){.from=hull->pos,.hit=hit,.routes=1};
    else if (c->reply!=r->reply_tick) {
      ++c->routes;
      c->tried=false;
      /* 93388 still requires an exhausted route before polling the local planner. */
      if (*(uint64_t *)(record+0xe88)>tick) *(uint64_t *)(record+0xe88)=tick;
    }
    c->reply=r->reply_tick;
    c->tick=tick;
    c->blocked=true;
    driver->tracking_contact=true;
  }
  ReleaseSRWLockExclusive(&route_reply_lock);
}

/* A physical-obstacle retry at 95d88..95ee8 releases the reservation, writes
   a 1350-tick avoidance entry, clears both route indices and queues A* for
   the next tick. Repeated retries at one location may still return full
   routes. Let that next native planning pass check a side before resubmitting. */
static void remember_wall_retry(BYTE *record,unsigned bot,const CrewSnapshot *hull,uint64_t tick) {
  if ((Addr)record!=repair_mod+0x522d10+bot*0xf30 || !hull || hull->entity!=*(const Addr *)record ||
      !isfinite(hull->pos.x) || !isfinite(hull->pos.z) ||
      *(const uint64_t *)(record+0xc68)!=tick+1 || record[0xc95] || record[0xc97] || record[0xdc4] ||
      record[0xea2] || record[0xea3] || record[0xf11] || record[0xd4d] || record[0xd4e]) return;
  unsigned writes=*(const unsigned *)(record+0xd3c), kind=*(const unsigned *)(record+0xdf8);
  if (!writes || (kind!=1 && kind!=4) ||
      *(const uint64_t *)(record+0xd18+8*((writes-1)%3))!=tick+1350) return;
  int goal=*(const int *)(record+0xc50);
  unsigned generation=*(const unsigned *)(record+8),slot=*(const unsigned *)(record+0xdc0);
  if (goal<0 || generation!=*(const unsigned *)(repair_mod+MOD_GENERATION)) return;
  AcquireSRWLockExclusive(&route_reply_lock);
  RouteReply *r=route_reply+bot;
  if (r->entity==hull->entity && r->generation==generation && r->slot_key==slot &&
      r->result>0 && r->goal==goal && tick>r->wall_tick) {
    bool repeated=r->wall_tick && tick-r->wall_tick<=900 && r->wall_goal==goal &&
                  distance_xz2(r->wall_pos,hull->pos)<4.0f;
    r->wall_retries=repeated ? r->wall_retries+1 : 1;
    r->wall_tick=tick;
    r->wall_goal=goal;
    r->wall_pos=hull->pos;
    if (repeated && *(uint64_t *)(record+0xe88)>tick+1)
      *(uint64_t *)(record+0xe88)=tick+1;
  }
  ReleaseSRWLockExclusive(&route_reply_lock);
}

/* Return an effective timestamp for this exit decision only. A repeated route
   query must never buy another window while native progress stays unchanged. */
static uint64_t route_exit_stamp_calc(const BYTE *record, uint64_t progress, uint64_t now, unsigned limit) {
  /* Ground vehicle drivers must NEVER abandon their vehicle due to route age timeout. */
  if (limit >= 0x400u) return now;
  const Addr offset=(Addr)record-(repair_mod+0x522d10);
  if (offset>=256u*0xf30 || offset%0xf30 || now<progress || now-progress<=limit) return progress;
  Addr entity;
  unsigned generation, slot_key;
  int goal, count, waypoint;
  memcpy(&entity,record,sizeof(entity));
  memcpy(&generation,record+8,sizeof(generation));
  memcpy(&slot_key,record+0xdc0,sizeof(slot_key));
  memcpy(&goal,record+0xc50,sizeof(goal));
  memcpy(&count,record+0xc54,sizeof(count));
  memcpy(&waypoint,record+0xc58,sizeof(waypoint));
  if (!entity || record[0xc97] || record[0xdc4] || record[0xea2] ||
      generation!=__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED)) return progress;
  AcquireSRWLockExclusive(&route_reply_lock);
  RouteReply *r=&route_reply[offset/0xf30];
  uint64_t stamp=progress;
  if (r->entity==entity && r->generation==generation && r->slot_key==slot_key &&
      r->goal==goal && now>=r->reply_tick) {
    /* -1 means queued or busy (retry next tick); -2 means deferred (retry in 15).
       Allow 15 extra ticks for the driver to poll before a passenger checks. */
    uint64_t age=now-r->reply_tick;
    bool waiting=count>=0 && waypoint>=count &&
                 ((r->result==-1 && age<=16) || (r->result==-2 && age<=30) ||
                  (r->result==0 && count==0 && age<=195));
    bool delivered=r->result>0 && waypoint>=0 && waypoint<count && age<=180;
    if (r->progress_tick!=progress) {
      r->progress_tick=progress;
      r->first_hold[0]=r->first_hold[1]=0;
    }
    if (waiting || delivered) {
      unsigned driver=limit==DRIVER_EXIT_TICKS;
      if (!r->first_hold[driver]) {
        r->first_hold[driver]=now;
        repair_metric(driver ? R2_DRIVER_HOLD : R2_CREW_HOLD);
      }
      if (now>=r->first_hold[driver] && now-r->first_hold[driver]<ROUTE_GRACE_TICKS) stamp=now;
    }
  }
  ReleaseSRWLockExclusive(&route_reply_lock);
  return stamp;
}

typedef struct { uint64_t tick,reply; unsigned generation,slot; int side; } LocalRetry;
typedef BYTE (*LocalLeg)(unsigned,const CrewSnapshot *,const SpotVec *,const SpotVec *);
typedef BYTE (*RouteTurn)(const SpotVec *,float,float,float,float,float,Addr);

/* The stock driver asks for a local leg at most once per 30 ticks, while no
   waypoint remains. Its probe accepts targets up to 120 m away and validates
   at most the first 22 m against the grid, combat area and full hull. */
static const SpotVec *local_route_target(unsigned bot, const CrewSnapshot *hull, const SpotVec *from,
                                         const SpotVec *goal, SpotVec *intermediate, LocalRetry *retry) {
  if (bot>=256) return goal;
  BYTE *record=(BYTE *)(repair_mod+0x522d10+bot*0xf30);
  uint64_t until,now;
  Addr entity;
  unsigned generation, slot_key;
  int objective,count;
  memcpy(&until,record+0xdd0,sizeof(until));
  if (record[0xc97] || record[0xdc4] || record[0xea2] || record[0xf11]) return goal;
  memcpy(&now,(const void *)(repair_mod+MOD_TICK),sizeof(now));
  memcpy(&entity,record,sizeof(entity));
  memcpy(&generation,record+8,sizeof(generation));
  memcpy(&slot_key,record+0xdc0,sizeof(slot_key));
  memcpy(&objective,record+0xc50,sizeof(objective));
  memcpy(&count,record+0xc54,sizeof(count));
  if (objective<0 || count || !entity || hull->entity!=entity ||
      generation!=__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED)) return goal;
  AcquireSRWLockShared(&route_reply_lock);
  const RouteReply reply=route_reply[bot];
  ReleaseSRWLockShared(&route_reply_lock);
  if (reply.entity!=entity || reply.generation!=generation || reply.slot_key!=slot_key || now<reply.reply_tick)
    return goal;
  /* A long queue can keep a distant vehicle parked while other drivers use
     the only A* search. Try one native terrain-checked leg per three polls.
     Leave the search owner and its source coordinates alone. */
  bool busy=reply.busy_leg_due && now>=reply.busy_leg_due && objective==reply.goal &&
            now-reply.reply_tick<=2 && (now-reply.busy_leg_due)%BUSY_LEG_INTERVAL<30 &&
            !record[0xea3] && !record[0xd4d] && !record[0xd4e] && other_route_owner(bot);
  if (until) {
    if (!busy && (now>=until || reply.result!=0 || until-reply.reply_tick!=180)) return goal;
  } else {
    /* 94365..94377 clears both indices and makes a fresh search due when
       the hull reaches a partial end. A busy search retries after one tick. */
    uint64_t due=*(const uint64_t *)(record+0xc68);
    if (now<due || now-due>30) return goal;
  }
  float dx=goal->x-from->x, dz=goal->z-from->z;
  float distance2=dx*dx+dz*dz;
  if (!isfinite(distance2) || !isfinite(from->y) || !isfinite(goal->y)) return goal;
  if (!until && !busy) {
    if (retry && distance2>=14.0f*14.0f && !record[0xea3] && !record[0xd4d] && !record[0xd4e]) {
      unsigned attempts=0;
      SpotVec obstruction;
      const RouteContact *c=&reply.contact;
      SpotVec current_hit;
      memcpy(&current_hit,record+0xde0,sizeof(current_hit));
      if (c->routes>=2 && c->blocked && !c->tried && static_route_hit(record) && same_route_obstacle(c->hit,current_hit) &&
          objective==reply.goal && now>=c->tick && now-c->tick<=180 &&
          distance_xz2(*from,c->from)<36 && fabsf(from->y-c->from.y)<2 &&
          now>=*(const uint64_t *)(record+0xc80) && !record[0xec0]) {
        AcquireSRWLockExclusive(&route_reply_lock);
        RouteReply *live=route_reply+bot;
        if (live->entity==entity && live->generation==generation && live->slot_key==slot_key &&
            live->goal==objective && live->contact.reply==c->reply && live->contact.tick==c->tick &&
            live->contact.blocked && !live->contact.tried) {
          live->contact.tried=true;
          attempts=c->routes;
          obstruction=c->hit;
        }
        ReleaseSRWLockExclusive(&route_reply_lock);
      } else if (reply.wall_retries>=2 && now==reply.wall_tick+1 && objective==reply.wall_goal &&
                 distance_xz2(*from,reply.wall_pos)<4.0f) {
        unsigned slot=(*(const unsigned *)(record+0xd3c)-1)%3;
        memcpy(&obstruction,record+0xce0+slot*sizeof(SpotVec),sizeof(obstruction));
        attempts=reply.wall_retries;
      }
      if (attempts) {
        float cross=(obstruction.x-from->x)*dz-(obstruction.z-from->z)*dx;
        int away=cross>0 ? -1 : 1;
        retry->side=(attempts&1) ? -away : away;
        return goal;
      }
    }
    if (record[0xd4f] || !reply.short_leg || reply.goal!=objective || !(distance_xz2(*from,reply.short_end)<36.0f))
      return goal;
  }
  /* A failed search suppresses even a different objective while the hull
     stays within 12 m. Leave one native poll interval between retries. */
  if (until && !busy && objective!=reply.goal && now-reply.reply_tick>=30)
    memset(record+0xdd0,0,sizeof(until));
  if (retry && until && !busy && objective==reply.goal && distance2>=14.0f*14.0f &&
      !record[0xea3] && !record[0xd4d] && !record[0xd4e]) {
    retry->tick=now;
    retry->reply=reply.reply_tick;
    retry->generation=generation;
    retry->slot=slot_key;
    if (reply.failed_direct && now>=reply.failed_direct && distance_xz2(*goal,reply.failed_goal)<1.0f &&
        fabsf(goal->y-reply.failed_goal.y)<1.0f && distance_xz2(*from,reply.failed_from)<4.0f) {
      uint64_t age=now-reply.failed_direct;
      if (age>=30 && age<90) retry->side=age<60 ? reply.first_side : -reply.first_side;
    }
  }
  if (distance2<=120.0f*120.0f) return goal;
  /* Two native leg lengths keep the waypoint marked as partial. Interpolate
     height from the hull bottom, the same origin used in the native probe. */
  float bottom_offset;
  memcpy(&bottom_offset,(const BYTE *)hull+0x64,sizeof(bottom_offset));
  float bottom=from->y+bottom_offset, scale=44.0f/sqrtf(distance2);
  *intermediate=(SpotVec){from->x+scale*dx,bottom+scale*(goal->y-bottom),from->z+scale*dz};
  return isfinite(intermediate->y) ? intermediate : goal;
}

/* Only try a side after this hull failed to reach this goal along the direct
   line. The existing local leg builder checks the grid, team combat area,
   both edges of the hull and the driver's temporary obstacle list. */
static BYTE side_route_leg(unsigned bot,const CrewSnapshot *hull,const SpotVec *from,const SpotVec *goal,
                           int side, LocalLeg native) {
  SpotVec low,high,facing;
  memcpy(&low,(const BYTE *)hull+0x60,sizeof(low));
  memcpy(&high,(const BYTE *)hull+0x70,sizeof(high));
  memcpy(&facing,(const BYTE *)hull+0x40,sizeof(facing));
  float width=fmaxf(fabsf(low.x),fabsf(high.x)),length=fmaxf(fabsf(low.z),fabsf(high.z));
  if (!(width>=0.5f && width<=8 && length>=0.5f && length<=12 &&
        high.y>low.y && isfinite(high.y) && isfinite(low.y) &&
        isfinite(facing.x) && isfinite(facing.z) && hypotf(facing.x,facing.z)>0.1f)) return 0;
  float dx=goal->x-from->x, dz=goal->z-from->z, distance=hypotf(dx,dz);
  /* An 18 m diagonal stays inside the native 22 m limit. Shorten the
     segment near the objective so its endpoint still makes progress. */
  float scale=fminf(0.5f,12.7f/distance);
  SpotVec pivot={from->x,from->y+low.y,from->z};
  SpotVec end={from->x+scale*(dx+side*dz),pivot.y+scale*(goal->y-pivot.y),
               from->z+scale*(dz-side*dx)};
  RouteTurn turn=(RouteTurn)(repair_mod+0x3de10);
  if (!turn(&pivot,width+0.15f,length+0.15f,high.y,-atan2f(facing.x,facing.z),
            -atan2f(end.x-from->x,end.z-from->z),repair_mod+0xb61a0)) return 0;
  if (!native(bot,hull,from,&end)) return 0;
  ((BYTE *)(repair_mod+0x522d10+bot*0xf30))[0xd4f]=1;
  repair_metric(R2_SIDE_LEG);
  return 1;
}

static bool try_corner_leg(unsigned bot,const CrewSnapshot *hull,const SpotVec *from,LocalLeg native) {
  if (bot>=256 || !__atomic_load_n(corner_pending+bot,__ATOMIC_ACQUIRE)) return false;
  AcquireSRWLockExclusive(&route_reply_lock);
  RejectedCorner c=rejected_corner[bot];
  bool pending=__atomic_exchange_n(corner_pending+bot,0,__ATOMIC_ACQ_REL);
  ReleaseSRWLockExclusive(&route_reply_lock);
  if (!pending) return false;
  BYTE *record=(BYTE *)(repair_mod+0x522d10+bot*0xf30);
  Addr owner;
  unsigned generation,slot;
  int objective;
  uint64_t plan,now,active_route;
  memcpy(&owner,record,sizeof(owner));
  memcpy(&generation,record+8,sizeof(generation));
  memcpy(&slot,record+0xdc0,sizeof(slot));
  memcpy(&objective,record+0xc50,sizeof(objective));
  memcpy(&plan,record+0xc68,sizeof(plan));
  memcpy(&now,(const void *)(repair_mod+MOD_TICK),sizeof(now));
  memcpy(&active_route,record+0xc54,sizeof(active_route));
  if (owner!=c.owner || owner!=hull->entity || objective!=c.goal || slot!=c.slot_key ||
      generation!=c.generation || generation!=__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED) ||
      active_route || now<c.tick || now-c.tick>45 || plan!=c.tick+45 ||
      record[0xc97] || record[0xdc4] || record[0xea2] || record[0xf11]) return false;
  SpotVec low,high,facing;
  memcpy(&low,(const BYTE *)hull+0x60,sizeof(low));
  memcpy(&high,(const BYTE *)hull+0x70,sizeof(high));
  memcpy(&facing,(const BYTE *)hull+0x40,sizeof(facing));
  float width=fmaxf(fabsf(low.x),fabsf(high.x)),length=fmaxf(fabsf(low.z),fabsf(high.z));
  if (!(width>1.9f && length>4.0f && isfinite(high.y) && isfinite(low.y) &&
        isfinite(facing.x) && isfinite(facing.z) && hypotf(facing.x,facing.z)>0.1f)) return false;
  SpotVec pivot={from->x,from->y+low.y,from->z};
  float yaw=-atan2f(facing.x,facing.z);
  RouteTurn turn=(RouteTurn)(repair_mod+0x3de10);
  for (int i=0;i<c.count;i++) {
    const SpotVec *p=c.next+i;
    float dx=p->x-from->x,dz=p->z-from->z,d2=dx*dx+dz*dz;
    /* Match the native local-leg minimum and rejoin maximum distance. */
    if (!(d2>=49 && d2<=576 && isfinite(p->y) && isfinite(pivot.y))) continue;
    if (turn(&pivot,width+0.15f,length+0.15f,high.y,yaw,-atan2f(dx,dz),repair_mod+0xb61a0) &&
        native(bot,hull,from,p)) {
      /* Even a neighbour within 22 m is intermediate to the strategic goal. */
      record[0xd4f]=1;
      repair_metric(R2_CORNER_LEG);
      return true;
    }
  }
  return false;
}

static BYTE repair_local_route(unsigned bot, const CrewSnapshot *hull,
                               const SpotVec *from, const SpotVec *goal) {
  LocalLeg native=(LocalLeg)(repair_mod+0x13e340);
  SpotVec intermediate;
  LocalRetry retry={0};
  bool detour=try_corner_leg(bot,hull,from,native);
  BYTE accepted=detour;
  if (!detour) {
    const SpotVec *direct=local_route_target(bot,hull,from,goal,&intermediate,&retry);
    accepted=retry.side ? side_route_leg(bot,hull,from,goal,retry.side,native) : native(bot,hull,from,direct);
    if (!accepted && !retry.side && retry.tick) {
      AcquireSRWLockExclusive(&route_reply_lock);
      RouteReply *r=route_reply+bot;
      if (r->entity==hull->entity && r->generation==retry.generation && r->slot_key==retry.slot &&
          r->reply_tick==retry.reply && r->result==0) {
        SpotVec facing;
        memcpy(&facing,(const BYTE *)hull+0x40,sizeof(facing));
        float cross=facing.x*(goal->z-from->z)-facing.z*(goal->x-from->x);
        r->failed_direct=retry.tick;
        r->first_side=cross<0 ? -1 : 1;
        r->failed_goal=*goal;
        r->failed_from=*from;
      }
      ReleaseSRWLockExclusive(&route_reply_lock);
    }
    detour=retry.side || direct==&intermediate;
  }
  /* 13e7fd installs one actual waypoint on success. The A* reply hook never
     sees this path, so expose the delivered leg to the existing exit checks. */
  if (accepted && bot<256) {
    const BYTE *record=(const BYTE *)(repair_mod+0x522d10+bot*0xf30);
    Addr owner;
    uint64_t tick;
    memcpy(&owner,record,sizeof(owner));
    memcpy(&tick,(const void *)(repair_mod+MOD_TICK),sizeof(tick));
    if (owner==hull->entity) remember_route_reply(record,bot,tick,1,detour && record[0xd4f]);
  }
  return accepted;
}

/* The stock rejoin validator checks the straight shortcut only. The next
   corner is checked after committing the new approach direction. A failed
   heavy-hull turn then discards the whole route and blocks its cell for 900
   ticks. Check that same swept turn before committing the shortcut. */
static BYTE repair_route_rejoin(unsigned bot, const CrewSnapshot *hull, const SpotVec *from, const SpotVec *target) {
  typedef BYTE (*Straight)(unsigned,const CrewSnapshot *,const SpotVec *,const SpotVec *);
  Straight straight=(Straight)(repair_mod+0xd7330);
  if (!straight(bot,hull,from,target)) return 0;
  if (bot>=256) return 1;
  const BYTE *record=(const BYTE *)(repair_mod+0x522d10+bot*0xf30);
  int count,goal;
  unsigned generation;
  Addr owner;
  memcpy(&count,record+0xc54,sizeof(count));
  memcpy(&goal,record+0xc50,sizeof(goal));
  memcpy(&generation,record+8,sizeof(generation));
  memcpy(&owner,record,sizeof(owner));
  Addr offset=(Addr)target-((Addr)record+0x3c);
  if (count<2 || count>256 || offset%sizeof(SpotVec) || offset>=(unsigned)(count-1)*sizeof(SpotVec) ||
      !owner || owner!=hull->entity || goal<0 || record[0xc97] || record[0xdc4] || record[0xea2] || record[0xf11] ||
      generation!=__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED)) return 1;
  /* Same shape, sharpness, padding and yaw convention as 93f7e..9413a. */
  SpotVec low,high;
  memcpy(&low,(const BYTE *)hull+0x60,sizeof(low));
  memcpy(&high,(const BYTE *)hull+0x70,sizeof(high));
  float width=fmaxf(fabsf(low.x),fabsf(high.x)), length=fmaxf(fabsf(low.z),fabsf(high.z));
  if (!(width>1.9f && length>4.0f)) return 1;
  SpotVec next;
  memcpy(&next,(const BYTE *)target+sizeof(SpotVec),sizeof(next));
  float ax=target->x-from->x, az=target->z-from->z, bx=next.x-target->x, bz=next.z-target->z;
  float speed;
  memcpy(&speed,record+0xc3c,sizeof(speed));
  float approach=hypotf(ax,az);
  if (!(approach<2.0f*speed+3.0f*length)) return 1;
  float norms=approach*hypotf(bx,bz);
  if (!(norms>0.1f && ax*bx+az*bz<0.8f*norms)) return 1;
  RouteTurn turn=(RouteTurn)(repair_mod+0x3de10);
  BYTE clear=turn(target,width+0.15f,length+0.15f,high.y,-atan2f(ax,az),-atan2f(bx,bz),repair_mod+0xb61a0);
  if (!clear) repair_metric(R2_REJOIN_REJECT);
  return clear;
}

static uint64_t drive_pair(float throttle, float steer) {
  uint64_t data;
  const float pair[]={throttle,steer};
  memcpy(&data,pair,sizeof(data));
  return data;
}

static float hull_heading_error(const CrewSnapshot *hull,float heading) {
  SpotVec forward;
  memcpy(&forward,(const BYTE *)hull+0x40,sizeof(forward));
  if (!isfinite(forward.x) || !isfinite(forward.z) ||
      forward.x*forward.x+forward.z*forward.z<0.01f) return NAN;
  return fabsf(remainderf(heading+atan2f(forward.x,forward.z),6.2831853f));
}

/* Measure an actually commanded native manoeuvre. Translation or turning
   toward its intended heading both count as progress. */
static void observe_native_escape(EscapeFeedback *f,const BYTE *r,const CrewSnapshot *hull,
                                  uint64_t tick,uint64_t until,float throttle) {
  SpotVec target;
  memcpy(&target,r+0x30,sizeof(target));
  unsigned goal=*(const unsigned *)(r+0xc50);
  if ((f->until || f->remember_until) && (f->goal!=goal || tick<f->last_tick ||
      distance_xz2(f->target,target)>16.0f || (f->remember_until &&
      (tick>=f->remember_until || distance_xz2(f->blocked_at,hull->pos)>=4.0f)))) *f=(EscapeFeedback){0};
  if (f->until && !f->advanced) {
    float error=hull_heading_error(hull,f->heading);
    if (tick-f->last_tick>2 || !isfinite(error)) f->advanced=true;
    else if (distance_xz2(f->origin,hull->pos)>=0.5625f || f->start_error-error>=0.25f) {
      f->advanced=true;
      if (f->remember_until) { memset(f->failed,0,sizeof(f->failed)); f->remember_until=0; }
    }
  }
  if (f->until && (f->until!=until || tick>=f->until)) {
    if (tick>=f->until && tick-f->until<=2 && f->samples>=18 && !f->advanced) {
      repair_metric(R2_ESCAPE_NO_PROGRESS);
      f->remember_until=tick+900;
      f->blocked_at=f->origin;
      f->failed[f->next]=(FailedEscape){f->remember_until,f->heading,f->reverse};
      f->next=(f->next+1)%6;
    }
    f->until=0;
  }
  if (until<=tick) return;
  BYTE reverse=r[0xc96];
  if (!f->until) {
    if (reverse>1 || !isfinite(*(const float *)(r+0xc90))) return;
    f->until=until; f->origin=hull->pos; f->heading=*(const float *)(r+0xc90);
    f->reverse=reverse; f->samples=0;
    f->start_error=hull_heading_error(hull,f->heading);
    /* Ignore a manoeuvre first seen partway through. Full and short native
       probes get 65/87 and 45 ticks; the driver's last turn gets 27. */
    uint64_t span=until-tick;
    f->advanced=!isfinite(f->start_error) || (span!=65 && span!=87 && span!=45 && span!=27);
    f->target=target; f->goal=goal;
    f->last_tick=tick-1;
  }
  if (tick!=f->last_tick && (reverse ? throttle<=-0.5f : throttle>=0.5f)) ++f->samples;
  f->last_tick=tick;
}

static BYTE escape_area(unsigned bot,const CrewSnapshot *hull,float range,BYTE reverse,float angle,float heading) {
  if (bot<256) {
    const VehicleRecovery *s=vehicle_recovery+bot;
    const EscapeFeedback *f=&s->escapes;
    uint64_t tick=*(const uint64_t *)(repair_mod+MOD_TICK);
    if (f->remember_until>tick && hull->entity==s->key && s->world==world_now(repair_mod) &&
        distance_xz2(f->blocked_at,hull->pos)<4.0f) {
      const BYTE *r=(const BYTE *)(repair_mod+0x522d10+bot*0xf30);
      SpotVec target;
      memcpy(&target,r+0x30,sizeof(target));
      if (s->generation==*(const unsigned *)(r+8) && s->assignment==*(const unsigned *)(r+0xdc0) &&
          f->goal==*(const unsigned *)(r+0xc50) && distance_xz2(f->target,target)<=16.0f) {
        for (unsigned i=0;i<6;i++) {
          const FailedEscape *a=f->failed+i;
          if (a->expires>tick && a->reverse==reverse &&
              fabsf(remainderf(heading-a->heading,6.2831853f))<0.22f) return 0;
        }
      }
    }
  }
  return ((BYTE (*)(unsigned,const CrewSnapshot *,float,BYTE,float))(repair_mod+0xd8d50))
      (bot,hull,range,reverse,angle);
}

static void recovery_end(VehicleRecovery *s, unsigned bot, ULONGLONG now, bool interrupted) {
  bool ok=s->dist2>=9.0f;
  repair_metric(ok ? R2_UNSTUCK_OK : interrupted ? R2_ABORT : R2_SHORT);
  if (__atomic_load_n(&sample_count,__ATOMIC_RELAXED)<6) {
    LONG i=__atomic_fetch_add(&sample_count,1,__ATOMIC_RELAXED);
    if (i<6) {
      RecoverySample *d=&recovery_samples[i];
      d->reason=ok ? (interrupted ? "early_ok" : "ok") : interrupted ? "abort" : "short";
      d->ms=now-s->last; d->dist2=s->dist2; d->spd0=s->spd0; d->spd1=s->spd1;
      d->bot=bot; d->entity=s->key; d->p0=s->obstruction; d->p1=s->last_pos;
      d->start_tick=s->start_tick; d->end_tick=s->last_sample_tick;
      __atomic_store_n(&d->ready,1,__ATOMIC_RELEASE);
    }
  }
  s->until=0; s->phase=0;
  s->cooldown_until=now+8000;
}

static bool pro_stress_bot(int bot);

static uint64_t repair_drive_calc(BYTE *r, unsigned bot, float throttle, float steer, const CrewSnapshot *hull) {
  if (bot>=256) return drive_pair(throttle,steer);
  Addr world=world_now(repair_mod), vehicle;
  unsigned generation, assignment;
  memcpy(&vehicle,r,sizeof(vehicle));
  memcpy(&generation,r+8,sizeof(generation));
  memcpy(&assignment,r+0xdc0,sizeof(assignment));
  ULONGLONG now=GetTickCount64();
  VehicleRecovery *s=vehicle_recovery+bot;
  if (s->world!=world || s->key!=vehicle || s->generation!=generation || s->assignment!=assignment) {
    if (s->phase) recovery_end(s,bot,now,true);
    *s=(VehicleRecovery){.world=world,.key=vehicle,.generation=generation,.assignment=assignment};
  }
  if (!world || !vehicle) return drive_pair(throttle,steer);
  /* Driver must NEVER abandon the vehicle: keep native bailout flags/timers permanently suppressed */
  uint64_t tick;
  memcpy(&tick,(const void *)(repair_mod+MOD_TICK),sizeof(tick));
  r[0xdc4]=0;
  *(uint64_t *)(r+0xd80)=tick;
  *(uint64_t *)(r+0xd78)=tick;
  *(float *)(r+0xc48)=0.0f;

  float speed;
  int routes, waypoint;
  memcpy(&speed,r+0xc3c,sizeof(speed));
  memcpy(&routes,r+0xc54,sizeof(routes));
  memcpy(&waypoint,r+0xc58,sizeof(waypoint));

  /* Combined-arms self-repair hold: come to a complete stop first, then hold X (EIAStaticGadget) until full HP */
  if (hpa_veh_repair_tick(bot, vehicle, (hull && hull->entity==vehicle) ? hull->pos : (SpotVec){0,0,0}, speed)) {
    if (s->phase) recovery_end(s,bot,now,true);
    s->stall_ms=0; s->move_at=0; s->tick_at=0;
    return drive_pair(0.0f, 0.0f);
  }

  bool sampled=hull && hull->entity==vehicle && isfinite(hull->pos.x) &&
               isfinite(hull->pos.y) && isfinite(hull->pos.z);

  /* 1. Multi-stage relentless unstuck maneuver: runs EVEN WHEN routes==0 (e.g. trapped in a crater/trench!)
        Uses long committed reverse arcs (3.2-4.2s, up to 7.5m) so heavy tanks actually rotate nose away
        from the obstacle, followed by a 2.6-3.2s forward bypass arc that drives PAST the obstacle
        instead of turning right back into it! */
  if (sampled && !r[0xc97] && s->until) {
    SpotVec pos=hull->pos;
    *(uint64_t *)(r+0xc80)=0;
    r[0xec0]=0;
    s->last_pos=pos;
    s->dist2=distance_xz2(pos,s->obstruction);
    s->last_sample_tick=tick;
    if (isfinite(speed)) s->spd1=speed;
    unsigned stage=(s->attempt>0) ? ((s->attempt-1)%5) : 0;
    /* Phase 1 exits early only after clearing 7.5m (56.25); Phase 2 exits early after clearing 9.0m (81.0) */
    float clear_d2=(s->phase==1) ? 56.25f : 81.0f;
    if (s->dist2<clear_d2 && now<s->until) {
      if (stage==0) return s->phase==1 ? drive_pair(-1.0f, s->turn) : drive_pair(1.0f, -0.35f*s->turn);
      if (stage==1) return s->phase==1 ? drive_pair(-1.0f, s->turn) : drive_pair(1.0f, -0.25f*s->turn);
      if (stage==2) return s->phase==1 ? drive_pair(1.0f, 0.50f*s->turn) : drive_pair(-1.0f, -s->turn);
      if (stage==3) return s->phase==1 ? drive_pair(0.22f, s->turn) : drive_pair(-1.0f, 0.0f);
      return s->phase==1 ? drive_pair(-1.0f, s->turn) : drive_pair(1.0f, 0.0f);
    }
    if (s->phase==1) {
      s->phase=2;
      ULONGLONG p2_ms=(stage==0)?2600:(stage==1)?3000:(stage==2)?3400:(stage==3)?3600:3200;
      s->until=now+p2_ms;
      if (stage==2) return drive_pair(-1.0f, -s->turn);
      if (stage==3) return drive_pair(-1.0f, 0.0f);
      if (stage==4) return drive_pair(1.0f, 0.0f);
      return drive_pair(1.0f, -0.35f*s->turn);
    }
    recovery_end(s,bot,now,false);
    s->cooldown_until=now+600;
    s->stall_ms=0; s->move_at=0; s->tick_at=0;
  }

  /* Smooth Pure-Pursuit Tank Chassis Controller + Relentless Multi-Stage Unstuck:
     Replaces the stock driver's reverse-oscillation + 0.15 micro-braking when following a route. */
  if (sampled && !r[0xc97] && routes>0 && waypoint>=0 && waypoint<routes) {
    SpotVec pos=hull->pos;
    /* Clear native reverse/escape oscillation timers so stock logic never fights Pure-Pursuit */
    *(uint64_t *)(r+0xc80)=0;
    r[0xec0]=0;

    /* 2. Auto-advance waypoints within 6.5m and select a 12m Pure-Pursuit lookahead point */
    const float *wps=(const float *)(r+0x3c);
    while (waypoint+1<routes) {
      float dx=wps[waypoint*3]-pos.x, dz=wps[waypoint*3+2]-pos.z;
      if (dx*dx+dz*dz < 6.5f*6.5f) waypoint++;
      else break;
    }
    memcpy(r+0xc58,&waypoint,sizeof(waypoint));

    int look=waypoint;
    while (look+1<routes) {
      float dx=wps[look*3]-pos.x, dz=wps[look*3+2]-pos.z;
      if (dx*dx+dz*dz >= 12.0f*12.0f) break;
      look++;
    }
    float tx=wps[look*3], tz=wps[look*3+2];
    float dx=tx-pos.x, dz=tz-pos.z;
    float dist2=dx*dx+dz*dz;

    /* 3. Compute damped PD steering + smooth forward throttle (no reversing on normal turns!) */
    float hull_yaw=*(const float *)(r+0xc98);
    float yaw_rate=*(const float *)(r+0xc9c);
    if (!isfinite(hull_yaw)) hull_yaw=0.0f;
    if (!isfinite(yaw_rate)) yaw_rate=0.0f;
    float target_yaw=-atan2f(dx, dz);
    float err=target_yaw-hull_yaw;
    while (err>3.14159265f) err-=6.28318530f;
    while (err<-3.14159265f) err+=6.28318530f;
    float aerr=fabsf(err);

    float out_steer=err*1.45f - yaw_rate*0.22f;
    if (out_steer>1.0f) out_steer=1.0f;
    else if (out_steer<-1.0f) out_steer=-1.0f;

    float out_throt;
    bool retreating=hpa_veh_is_retreating(vehicle);
    if (look==routes-1 && dist2<16.0f) {
      out_throt=0.0f;
      out_steer=0.0f;
      s->pivot_dir=0.0f;
    } else if (retreating && aerr>1.85f) {
      /* Retreating with rear target behind us: reverse straight back keeping front armor to enemy! */
      float rev_err=(target_yaw+3.14159265f)-hull_yaw;
      while (rev_err>3.14159265f) rev_err-=6.28318530f;
      while (rev_err<-3.14159265f) rev_err+=6.28318530f;
      out_throt=-0.85f;
      out_steer=-rev_err*0.90f;
      if (out_steer>0.70f) out_steer=0.70f;
      else if (out_steer<-0.70f) out_steer=-0.70f;
      s->pivot_dir=0.0f;
    } else if (aerr<0.45f) {
      out_throt=1.0f;
      s->pivot_dir=0.0f;
    } else if (aerr<1.25f && s->pivot_dir==0.0f) {
      out_throt=0.55f + 0.45f*(1.25f-aerr)/0.80f;
    } else if (s->pivot_dir!=0.0f && aerr<0.70f) {
      s->pivot_dir=0.0f;
      out_throt=0.80f;
    } else {
      /* Sharp turn (>72 deg): lock committed pivot direction so err near +-pi NEVER flips left-right! */
      if (s->pivot_dir==0.0f) s->pivot_dir=(err>=0.0f) ? 1.0f : -1.0f;
      out_throt=0.18f;
      out_steer=s->pivot_dir;
    }

    /* 4. Relentless physical stuck detection: escalate through 5 unstuck stages without ever giving up */
    if (fabsf(out_throt)>=0.15f && now>=s->cooldown_until) {
      ULONGLONG dt=s->tick_at ? (now-s->tick_at) : 33;
      if (dt>250) dt=250;
      s->tick_at=now;
      if (!s->move_at) { s->move_from=pos; s->move_at=now; }
      float moved2=distance_xz2(pos,s->move_from);
      if (moved2>=1.44f) {
        s->move_from=pos; s->move_at=now; s->stall_ms=0;
      } else {
        s->stall_ms+=dt;
        if (s->stall_ms>=1800 || (now-s->move_at>=2000)) {
          if (s->attempt && distance_xz2(pos,s->obstruction)>36.0f) s->attempt=0;
          ++s->attempt;
          unsigned stage=(s->attempt-1)%5;
          /* Flip full-lock steering every attempt; clear route every 6th attempt to force fresh HPA* detour */
          s->turn=(s->attempt&1) ? (out_steer>=0.0f ? -1.0f : 1.0f) : (out_steer>=0.0f ? 1.0f : -1.0f);
          if (s->attempt%6==0) {
            int zero=0;
            memcpy(r+0xc54,&zero,sizeof(zero));
            memcpy(r+0xc58,&zero,sizeof(zero));
          }
          s->obstruction=s->last_pos=pos;
          s->start_tick=tick; s->last_sample_tick=tick;
          s->spd0=s->spd1=speed; s->dist2=0;
          s->last=now; s->phase=1;
          ULONGLONG p1_ms=(stage==0)?3200:(stage==1)?3800:(stage==2)?2400:(stage==3)?2600:4200;
          s->until=now+p1_ms;
          s->stall_ms=0; s->move_from=pos; s->move_at=now;
          repair_metric(R2_UNSTUCK);
          if (stage==2) return drive_pair(1.0f, 0.50f*s->turn);
          if (stage==3) return drive_pair(0.22f, s->turn);
          return drive_pair(-1.0f, s->turn);
        }
      }
    } else {
      s->stall_ms=0; s->move_at=0; s->tick_at=0;
    }
    return drive_pair(out_throt, out_steer);
  }

  /* Crater/trench fallback: if no route could snap (routes==0) and not parked at objective (!r[0xc97]),
     never give up! If immobilized for 2.5s, trigger relentless 5-stage unstuck to climb out of the crater. */
  if (sampled && !r[0xc97] && now>=s->cooldown_until) {
    SpotVec pos=hull->pos;
    ULONGLONG dt=s->tick_at ? (now-s->tick_at) : 33;
    if (dt>250) dt=250;
    s->tick_at=now;
    if (!s->move_at) { s->move_from=pos; s->move_at=now; }
    if (distance_xz2(pos,s->move_from)>=1.44f) {
      s->move_from=pos; s->move_at=now; s->stall_ms=0;
    } else {
      s->stall_ms+=dt;
      if (s->stall_ms>=2500 || (now-s->move_at>=2800)) {
        if (s->attempt && distance_xz2(pos,s->obstruction)>36.0f) s->attempt=0;
        ++s->attempt;
        unsigned stage=(s->attempt-1)%5;
        s->turn=(s->attempt&1) ? -1.0f : 1.0f;
        s->obstruction=s->last_pos=pos;
        s->start_tick=tick; s->last_sample_tick=tick;
        s->spd0=s->spd1=speed; s->dist2=0;
        s->last=now; s->phase=1;
        ULONGLONG p1_ms=(stage==0)?3200:(stage==1)?3800:(stage==2)?2400:(stage==3)?2600:4200;
        s->until=now+p1_ms;
        s->stall_ms=0; s->move_from=pos; s->move_at=now;
        repair_metric(R2_UNSTUCK);
        if (stage==2) return drive_pair(1.0f, 0.50f*s->turn);
        if (stage==3) return drive_pair(0.22f, s->turn);
        return drive_pair(-1.0f, s->turn);
      }
    }
  }

  return drive_pair(throttle, steer);
}

#if 0
  uint64_t native_escape_until;
  memcpy(&tick,(const void *)(repair_mod+MOD_TICK),sizeof(tick));
  if ((s->tracking_contact || !r[0xc95]) && *(const uint64_t *)(r+0xc78)==tick+4)
    remember_route_contact(r,bot,hull,tick,routes>1 && waypoint>=0 && waypoint<routes,s);
  if (!routes && !waypoint && *(const uint64_t *)(r+0xc68)==tick+1)
    remember_wall_retry(r,bot,hull,tick);
  memcpy(&native_escape_until,r+0xc80,sizeof(native_escape_until));
  if ((native_escape_until>tick || s->escapes.until || s->escapes.remember_until) &&
      hull && hull->entity==vehicle && isfinite(hull->pos.x) && isfinite(hull->pos.z))
    observe_native_escape(&s->escapes,r,hull,tick,native_escape_until,throttle);
  bool inactive=r[0xea2] || r[0xc97] || r[0xdc4] || waypoint<0 || waypoint>=routes ||
                tick<native_escape_until || !(throttle>=0.15f);
  bool candidate=!inactive && now>=s->cooldown_until &&
                 isfinite(speed) && speed<unstuck_speed_max;
  if (!s->phase && !candidate) {
    s->stall_ms=0; s->move_at=0; s->tick_at=0;
    return drive_pair(throttle,steer);
  }

  /* The native driver already holds this frame's vehicle snapshot. Its steering
     target can change independently while the hull stays still (and vice versa). */
  bool sampled=hull && hull->entity==vehicle && isfinite(hull->pos.x) &&
               isfinite(hull->pos.y) && isfinite(hull->pos.z);
  if (s->phase && sampled) {
    s->last_pos=hull->pos;
    s->dist2=distance_xz2(hull->pos,s->obstruction);
    s->last_sample_tick=tick;
    if (isfinite(speed)) s->spd1=speed;
  }
  if (inactive || !sampled) {
    if (s->phase) recovery_end(s,bot,now,true);
    s->stall_ms=0; s->move_at=0; s->tick_at=0;
    return drive_pair(throttle,steer);
  }
  SpotVec pos=hull->pos;

  /* The stock tracked driver requests 0.15 throttle for a sharp turn after
     its swept-hull test (958dc..95a75). The steering controller at 1389a0
     records signed hull yaw rate in c9c. A turning tank can have almost no
     translation. Keep turning in the requested direction while it responds. */
  if (!s->phase && throttle==0.15f && r[0xc95] && r[0xd89] && r[0xca4] &&
      !r[0xca5] && !r[0xd4d] && !r[0xd4e] && !r[0xea3] && fabsf(steer)>=0.65f) {
    float yaw_rate=*(const float *)(r+0xc9c);
    float toward=steer>0 ? yaw_rate : -yaw_rate;
    if (toward>=0.04f && toward<=2.0f) {
      s->stall_ms=0; s->move_at=0; s->tick_at=0;
      return drive_pair(throttle,copysignf(1.0f,steer));
    }
  }

  /* Give the route back as soon as the hull clears the obstruction. */
  if (s->until) {
    if (s->dist2<9.0f && now<s->until)
      return s->phase==1 ? drive_pair(-0.95f,s->turn) : drive_pair(fminf(throttle,0.55f),steer);
    if (s->dist2<9.0f && s->phase==1) {
      s->phase=2;
      s->until=now+unstuck_forward_ms;
      return drive_pair(fminf(throttle,0.55f),steer);
    }
    recovery_end(s,bot,now,false);
    s->stall_ms=0; s->move_at=0; s->tick_at=0;
    return drive_pair(throttle,steer);
  }

  /* Leave the route in native hands; only continuous low-speed drive time counts. */
  ULONGLONG dt = s->tick_at ? now-s->tick_at : 16;
  if (dt > 250) dt = 250;
  s->tick_at = now;
  s->stall_ms += dt;
  if (!s->move_at) { s->move_from=pos; s->move_at=now; }
  float moved2 = distance_xz2(pos,s->move_from);
  bool real_move = moved2 >= unstuck_min_move_m*unstuck_min_move_m;
  if (real_move) { s->move_from=pos; s->move_at=now; s->stall_ms=0; }
  /* Short-window net displacement catches wall scraping and wheel spin at 0.7 m/s. */
  unsigned trigger_ms=pro_stress_bot((int)bot) ? unstuck_trigger_ms/2 : unstuck_trigger_ms;
  bool window_stuck = !real_move && (now-s->move_at >= trigger_ms);
  if (!window_stuck && s->stall_ms < trigger_ms) return drive_pair(throttle,steer);

  /* Waiting for A* or leaving the throttle idle does not clear a physical wall. */
  if (s->attempt && distance_xz2(pos,s->obstruction)>16.0f) s->attempt=0;
  if (s->attempt>=unstuck_max_attempts) return drive_pair(throttle,steer);
  /* Flip the steering sign on every retry at the same spot. */
  s->turn = s->attempt ? -s->turn : (steer>=0 ? -1.0f : 1.0f);
  s->obstruction=s->last_pos=pos;
  s->start_tick=tick;
  s->last_sample_tick=s->start_tick;
  s->spd0=s->spd1=speed; s->dist2=0;
  s->last=now;
  s->phase=1;
  s->until=now+unstuck_reverse_ms;
  ++s->attempt;
  s->stall_ms=0;
  s->move_from=pos; s->move_at=now; s->tick_at=now;
  repair_metric(R2_UNSTUCK);
  return drive_pair(-0.95f,s->turn);
}
#endif

typedef struct {
  uint32_t team;
  BYTE valid, non_base, pad[2];
  float front_distance;
  uint32_t nearby,pending,recent;
} OpsPoint;
_Static_assert(sizeof(OpsPoint)==24,"native spawn row stride");

static bool repair_breakthrough(void) {
  return spot_int(repair_mod+0x7edff8)==2;
}

static float ops_point_score(const OpsPoint *p) {
  return 1.5f*p->front_distance + fminf(0.6f*(float)p->nearby,24.0f) +
         fminf(3.0f*(float)p->pending,30.0f);
}

/* The defender's native area cache records where a soldier last appeared from
   this exact spawn entity. Use the same distance for area ranking and for the
   subsequent friend-vs-area comparison. The native center already qualified. */
static float defender_spawn_distance(const SpotVec *landing,const SpotVec *front,float center) {
  float distance=hypotf(landing->x-front->x,landing->z-front->z);
  if (!(distance<=160.0f && fabsf(landing->y-front->y)<=32.0f)) return center;
  typedef BYTE (*InCombatArea)(const SpotVec *);
  return ((InCombatArea)(repair_mod+0xa0770))(landing) ? distance : center;
}

static int repair_spawn_calc(const OpsPoint *points, const Addr *entities, unsigned n, int selected) {
  if (selected<0 || (unsigned)selected>=n || n>128 || points[selected].team!=1 ||
      !repair_breakthrough()) return selected;
  const OpsPoint *base=points+selected;
  int best=selected;
  float best_score=ops_point_score(base);
  for (unsigned i=0;i<n;++i) {
    const OpsPoint *p=points+i;
    if (!entities[i] || !p->valid || p->team!=base->team || p->non_base!=base->non_base ||
        (p->non_base && p->recent!=base->recent) ||
        !(p->front_distance>=0 && p->front_distance+5.0f<base->front_distance)) continue;
    float score=ops_point_score(p);
    if (score<best_score) { best=(int)i; best_score=score; }
  }
  if (best!=selected) repair_metric(R2_SPAWN);
  return best;
}

#include "foot_avoidance.inc"

static void repair_repush_calc(unsigned bot, unsigned native_try, const SpotVec *pos, unsigned kind) {
  static struct { Addr world, soldier; SpotVec pos; ULONGLONG hit, retry; } stuck[256];
  if (bot<256 && kind==2 && native_try && repair_breakthrough()) {
    Addr world=spot_ptr(repair_mod+0xbadbe8);
    Addr player=spot_ptr(repair_mod+0xbb1c00+8*bot);
    Addr soldier=player ? spot_ptr(player+0x1d18) : 0;
    ULONGLONG now=GetTickCount64();
    if (world && soldier) {
      unsigned retry_ms=pro_stress_bot((int)bot) ? 4000 : 12000;
      bool avoid_repush=foot_avoid_consume_repush(bot);
      if ((avoid_repush ||
           (stuck[bot].world==world && stuck[bot].soldier==soldier &&
            now>=stuck[bot].retry && now-stuck[bot].hit<12000 &&
            distance_xz2(*pos,stuck[bot].pos)<9.0f)) &&
          spot_int(repair_mod+0x6267c0+0x38*bot+8)<48) {
        native_try=0;               /* native path releases the corridor binding */
        stuck[bot].retry=now+retry_ms;
        repair_metric(R2_REPUSH);
      }
      stuck[bot].world=world;
      stuck[bot].soldier=soldier;
      stuck[bot].hit=now;
      stuck[bot].pos=*pos;
    }
  }
  ((void (*)(unsigned,unsigned))(repair_mod+0x110c20))(bot,native_try);
}

/* v3.5 relay wrappers: one QPC pair each so the 30 s perf_stats stays one line. */
static void repair_route_reply(const BYTE *record, unsigned bot, uint64_t tick, int result) {
  LONG64 t = spot_enter();
  repair_route_reply_calc(record,bot,tick,result);
  perf_exit(t, PERF_REPAIR);
}
static uint64_t route_exit_stamp(const BYTE *record, uint64_t progress, uint64_t now, unsigned limit) {
  LONG64 t = spot_enter();
  uint64_t stamp=route_exit_stamp_calc(record,progress,now,limit);
  perf_exit(t, PERF_REPAIR);
  return stamp;
}
static BYTE repair_wait_crew(const CrewSnapshot *v, unsigned team) {
  LONG64 t = spot_enter();
  BYTE out = repair_wait_crew_calc(v, team);
  perf_exit(t, PERF_REPAIR);
  return out;
}
static BYTE repair_promote(unsigned bot, const CrewSnapshot *v, Addr player) {
  LONG64 t = spot_enter();
  BYTE out = repair_promote_calc(bot, v, player);
  perf_exit(t, PERF_REPAIR);
  return out;
}
static void repair_takeover_count(unsigned confirmed, unsigned vehicle_class) {
  LONG64 t = spot_enter();
  repair_takeover_count_calc(confirmed, vehicle_class);
  perf_exit(t, PERF_REPAIR);
}
static uint64_t repair_drive(BYTE *r, unsigned bot, float throttle, float steer, const CrewSnapshot *hull) {
  LONG64 t = spot_enter();
  uint64_t out = repair_drive_calc(r, bot, throttle, steer, hull);
  perf_exit(t, PERF_REPAIR);
  return out;
}
static int repair_spawn(const OpsPoint *points, const Addr *entities, unsigned n, int selected) {
  LONG64 t = spot_enter();
  int out = repair_spawn_calc(points, entities, n, selected);
  perf_exit(t, PERF_REPAIR);
  return out;
}
static void repair_repush(unsigned bot, unsigned native_try, const SpotVec *pos, unsigned kind) {
  LONG64 t = spot_enter();
  repair_repush_calc(bot, native_try, pos, kind);
  perf_exit(t, PERF_REPAIR);
}

static void observe_vehicle_claims(ULONGLONG now);
typedef struct { LONG64 sum,peak; unsigned count,over50; } TickLatency;
static TickLatency tick_latency;
static LARGE_INTEGER tick_hz;
static SRWLOCK tick_lock=SRWLOCK_INIT;
static void record_tick_latency(uint64_t tick,unsigned generation,LONG64 now,LONG64 hz) {
  static uint64_t previous;
  static unsigned map;
  static LONG64 last;
  if (!TryAcquireSRWLockExclusive(&tick_lock)) return;
  if (tick!=previous || generation!=map) {
    if (last && generation==map && tick==previous+1 && now>last) {
      LONG64 elapsed=now-last;
      ++tick_latency.count;
      tick_latency.sum+=elapsed;
      if (elapsed>tick_latency.peak) tick_latency.peak=elapsed;
      tick_latency.over50+=elapsed>hz/20;
    }
    previous=tick; map=generation; last=now;
  }
  ReleaseSRWLockExclusive(&tick_lock);
}
static void tick_latency_summary(void) {
  AcquireSRWLockExclusive(&tick_lock);
  TickLatency window=tick_latency;
  tick_latency=(TickLatency){0};
  ReleaseSRWLockExclusive(&tick_lock);
  LARGE_INTEGER hz;
  if (window.count && QueryPerformanceFrequency(&hz))
    plog("ai_tick_interval samples=%u mean_ms=%.2f max_ms=%.2f over_50ms=%u",window.count,
         1000.0*window.sum/hz.QuadPart/window.count,1000.0*window.peak/hz.QuadPart,window.over50);
}
static Addr p1_mod;
#include "pro_bots.inc"
#include "player_priority.inc"
static bool is_bl9(const char *model);
/* Read strict decimal integers with the same optional quotes and trailing
   ;/# comments accepted by the configuration console. Win32 handles key case. */
static unsigned profile_uint_setting(const WCHAR *ini,const WCHAR *section,const WCHAR *key,
                                     unsigned fallback,unsigned maximum) {
  WCHAR text[256];
  DWORD n=GetPrivateProfileStringW(section,key,L"",text,256,ini);
  WCHAR *comment=wcspbrk(text,L";#");
  if (comment) *comment=0;
  else if (n==255) return fallback;
  WCHAR *start=text+wcsspn(text,L" \t");
  WCHAR *end=start+wcslen(start);
  while (end>start && (end[-1]==L' ' || end[-1]==L'\t')) --end;
  if (end-start>=2 && (*start==L'"' || *start==L'\'') && end[-1]==*start) { ++start; --end; }
  *end=0;
  start+=wcsspn(start,L" \t");
  WCHAR *digit=start+(*start==L'+' || *start==L'-');
  if (*digit<L'0' || *digit>L'9') return fallback;
  WCHAR *tail;
  errno=0;
  long value=wcstol(start,&tail,10);
  if (errno==ERANGE || value<0 || (unsigned long)value>maximum) return fallback;
  return tail[wcsspn(tail,L" \t")] ? fallback : (unsigned)value;
}

#include "vehicle_claims.inc"
#include "defender_relief.inc"
#include "elite_kits.inc"
#include "loadout_rules.inc"
#include "combat_sight.inc"
#include "bot_hunt.inc"

static float soldier_damage_scale = 1.0f;
static float damage_dealt=1, damage_taken=1, damage_bots=1;
static bool soldier_damage_active;
static Addr observer_damage_player(int victim,Addr body);

static unsigned soldier_damage_percent(const WCHAR *ini) {
  WCHAR value[32], *end;
  DWORD n=GetPrivateProfileStringW(L"rules",L"soldier_damage_percent",L"",value,32,ini);
  if (!n || n==31) return 100;
  long percent=wcstol(value,&end,10);
  if (end==value || percent<50 || percent>200) return 100;
  while (*end==L' ' || *end==L'\t') ++end;
  return (!*end || *end==L';' || *end==L'#') ? (unsigned)percent : 100;
}

/* The native damage wrapper owns an aligned 0xd0-byte stack record. It may
   already contain the engine-facing flags and attribution for this hit. */
static const BYTE *scale_soldier_hit(const BYTE *hit, BYTE *local, const BYTE *frame) {
  float scale=soldier_damage_scale;
  int attacker, victim;
  memcpy(&attacker,frame+0xc0,4);
  memcpy(&victim,frame+0x98,4);
  if (attacker>=0 && victim>=0) scale*=damage_bots;
  if (pro_bot_current(attacker)) scale*=(pro_bots_stress ? PRO_STRESS_DAMAGE_PCT : PRO_BOT_DAMAGE_PCT)/100.0f;
  if (pro_bot_current(victim)) scale*=(pro_bots_stress ? PRO_STRESS_INCOMING_PCT : PRO_BOT_INCOMING_PCT)/100.0f;
  if (attacker<0 && damage_dealt!=1) {
    Addr player;
    memcpy(&player,frame+0xc8,sizeof(player));
    if (local_identity(player)) scale*=damage_dealt;
  }
  if (victim<0 && damage_taken!=1) {
    Addr body;
    memcpy(&body,frame+0xe0,sizeof(body));
    if (observer_damage_player(victim,body)) scale*=damage_taken;
  }
  if (scale==1) return hit;
  if (hit!=local && (!hit || !read_exact(hit,local,0xc6))) return hit;
  float amount;
  memcpy(&amount,local+0x88,sizeof(amount));
  if (!(amount>0) || !isfinite(amount)) return hit;
  float scaled=amount*scale;
  if (!isfinite(scaled) || scaled==amount) return hit;
  memcpy(local+0x88,&scaled,sizeof(scaled));
  return local;
}

static char bot_names[255][24];
static unsigned name_count, name_seed;
static bool names_active, random_bot_names, crate_active;

static int is_ammo_crate(const char *asset_path) {
  return strstr(asset_path,"AmmoCrate") != NULL;
}

static void add_bot_name(const char *name, unsigned *count) {
  for (unsigned i=0;i<*count;++i)
    if (!_stricmp(name,bot_names[i])) return;
  strcpy(bot_names[(*count)++],name);
}

static void load_bot_names(const WCHAR *path) {
  static const char *const prefix[] = {
    "Amber","Arctic","Ash","Birch","Blue","Copper","Dusk","Flint",
    "Frost","Gold","Grey","Iron","Jade","Red","Silver","Slate"
  };
  static const char *const suffix[] = {
    "Badger","Bear","Crane","Crow","Falcon","Finch","Fox","Hare",
    "Hawk","Heron","Lark","Lynx","Otter","Owl","Raven","Wolf"
  };
  unsigned count=0;
  FILE *file=_wfopen(path,L"rb");
  if (file) {
    char line[128];
    bool first=true;
    while (count<255 && fgets(line,sizeof line,file)) {
      char *start=line;
      if (first && !strncmp(start,"\xef\xbb\xbf",3)) start+=3;
      first=false;
      if (!strchr(start,'\n') && !feof(file)) {
        int ch; do { ch=fgetc(file); } while (ch!=EOF && ch!='\n');
        continue;
      }
      start+=strspn(start," \t");
      size_t n=strlen(start);
      while (n && strchr(" \t\r\n",start[n-1])) start[--n]=0;
      if (n==0 || n>23) continue;
      bool clean=true;
      for (size_t i=0;i<n;i++) if ((BYTE)start[i]<32 || start[i]==127) clean=false;
      if (clean && MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,start,(int)n,NULL,0))
        add_bot_name(start,&count);
    }
    fclose(file);
  }
  name_count=count;
  for (unsigned i=0;count<255 && i<256;i++) {
    char fallback[24];
    unsigned slot=(name_seed+((name_seed>>8)|1u)*i)&255;
    snprintf(fallback,sizeof fallback,"%s%s",prefix[slot>>4],suffix[slot&15]);
    add_bot_name(fallback,&count);
  }
}

static unsigned name_slot(unsigned i,unsigned count,unsigned generation) {
  unsigned step=(name_seed>>8)%count+1;
  for (;;) {
    unsigned a=count,b=step;
    while (b) { unsigned r=a%b; a=b; b=r; }
    if (a==1) break;
    ++step;
  }
  return (name_seed%count+generation%count+i*step)%count;
}

static int bot_display_name(char *out, size_t size, const char *format, unsigned number) {
  if (!number || number>255) return snprintf(out,size,format,number);
  unsigned g=__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED);
  char base[24];
  if (random_bot_names) {
    unsigned slot=number<=name_count ? name_slot(number-1,name_count,g) :
      name_count+name_slot(number-1-name_count,255-name_count,g);
    memcpy(base,bot_names[slot],sizeof base);
  } else snprintf(base,sizeof base,format,number);

  static const char prefix[]="-pro-";
  if (!pro_bots_enabled || !pro_bot_selected((int)number-1,spot_ptr(spot_game+SERVER_WORLD),g))
    return snprintf(out,size,"%s",base);
  const char *name=base;
  if (!strncmp(name,prefix,sizeof prefix-1)) name+=sizeof prefix-1;
  size_t cap=size<sizeof base ? size : sizeof base;
  size_t length=strlen(name);
  size_t limit=cap>sizeof prefix ? cap-sizeof prefix : 0;
  if (length>limit) {
    length=limit;
    /* Leave a UTF-8 callsign ending at a complete character. */
    while (length && ((BYTE)name[length]&0xc0)==0x80) --length;
  }
  return snprintf(out,cap,"%s%.*s",prefix,(int)length,name);
}

/* The stock creator reads the server identity back after registration. Preserve
   its returned bytes and record whether the published name matches the slot. */
typedef struct { uint64_t id; char name[24]; } BotIdentity;
static volatile LONG name_matches, name_misses;
static BotIdentity *bot_name_readback(BotIdentity *dest, const BotIdentity *player_id) {
  typedef BotIdentity *(*ReadIdentity)(BotIdentity *,const BotIdentity *);
  BotIdentity *seen=((ReadIdentity)(repair_mod+0x40f50))(dest,player_id);
  uint64_t number=seen->id-UINT64_C(0x4246314400000000);
  if (number>=1 && number<=255) {
    char expected[24];
    bot_display_name(expected,sizeof(expected),"BF1Bot_%02u",(unsigned)number);
    snprintf(hpa_bot_names[number-1],sizeof(hpa_bot_names[0]),"%.23s",seen->name[0] ? seen->name : expected);
    bool ok=strncmp(seen->name,expected,sizeof(seen->name))==0;
    if (InterlockedIncrement(ok ? &name_matches : &name_misses)<=3)
      plog("bot_name_readback slot=%u matched=%u",(unsigned)number,(unsigned)ok);
    if (ok && !strncmp(expected,"-pro-",5))
      plog("pro_bot_name slot=%u name=%s",(unsigned)number-1,expected);
  }
  return seen;
}

#define R2_DECL(s) extern const BYTE r2_##s[], r2_##s##_end[], r2_##s##_slots[]
R2_DECL(promote); R2_DECL(wait_crew); R2_DECL(board_crew); R2_DECL(takeover);
R2_DECL(unstick); R2_DECL(spawn); R2_DECL(defender_distance); R2_DECL(repush);
R2_DECL(escape_angles); R2_DECL(escape_probe); R2_DECL(escape_last_turn);
R2_DECL(route_reply); R2_DECL(crew_age); R2_DECL(driver_age);
R2_DECL(path_step); R2_DECL(bot_hunt_path);
R2_DECL(foot_recovery_radius); R2_DECL(foot_recovery_time); R2_DECL(foot_return_retry);
R2_DECL(p1_call); R2_DECL(p1_tank); R2_DECL(p1_plane); R2_DECL(p1_room);
R2_DECL(p1_reserved);
R2_DECL(claim_tank); R2_DECL(claim_horse); R2_DECL(claim_plane); R2_DECL(claim_marine);
R2_DECL(claim_crew); R2_DECL(claim_boat); R2_DECL(claim_seat_correction); R2_DECL(claim_coastal_entry);
R2_DECL(p1_dispatch); R2_DECL(player_yield);
R2_DECL(crate_pass); R2_DECL(crate_filter);
R2_DECL(weapon_filter); R2_DECL(weapon_verify);
R2_DECL(player_menu_count); R2_DECL(player_menu_equipped);
R2_DECL(soldier_damage);
R2_DECL(mortar_assets);
R2_DECL(mortar_scatter); R2_DECL(fixed_interest); R2_DECL(fixed_weight);
R2_DECL(pro_aim_turn); R2_DECL(pro_fire_cone);
R2_DECL(pro_native_reaction);
R2_DECL(pro_grenade_cooldown); R2_DECL(pro_grenade_contact); R2_DECL(pro_support_cooldown);
R2_DECL(supply_candidate); R2_DECL(supply_begin); R2_DECL(supply_discharge); R2_DECL(aa_pause);
R2_DECL(bl9_kind); R2_DECL(bl9_limits); R2_DECL(bl9_input);
#define R2_VENEER(s) r2_##s,r2_##s##_end,r2_##s##_slots
typedef struct {
  unsigned rva,len,feature;
  const char *expect;
  const BYTE *code,*end,*slots;
  Addr fn;
  unsigned continuation[3];
  BYTE applied[12];
} GameplayHook;
#include "bot_respawn.inc"
static bool foot_recovery_active;
static GameplayHook foot_recovery_hooks[] = {
  {0x13ddc6,6,1,"\xf3\x0f\x59\x7c\x84\x68",R2_VENEER(foot_recovery_radius),(Addr)foot_avoid_select,{0x13ddcc},{0}},
  {0x13e288,12,1,"\x42\xc7\x84\x3b\xe4\x14\x33\x00\x9a\x99\x99\x3f",R2_VENEER(foot_recovery_time),(Addr)foot_avoid_commit,{0x13e294},{0}},
  {0xd4cb2,7,1,"\x48\x8b\x05\x3f\xbc\xbd\x00",R2_VENEER(foot_return_retry),0,{MOD_TICK,0xd4cb9},{0}},
};
enum { FOOT_RECOVERY_NHOOK = sizeof(foot_recovery_hooks)/sizeof(foot_recovery_hooks[0]) };
/* Only these BF1BOT planning/entry calls may reject a driver. The game's
   player controls, stock spawn menu and native SeatEnter itself stay shared. */
static GameplayHook claim_hooks[] = {
  {0x7cf9c,5,1,"\xe8\xdf\xeb\xff\xff",R2_VENEER(claim_tank),(Addr)claim_tank_choice,{0x7cfa1},{0}},
  {0x7cca5,5,1,"\x4c\x8b\x4c\x24\x48",R2_VENEER(claim_horse),(Addr)claim_point,{0x7ccaa,0x7cd15},{0}},
  {0x7d1d3,5,1,"\x4c\x8b\x4c\x24\x48",R2_VENEER(claim_plane),(Addr)claim_point,{0x7d1d8,0x7d268},{0}},
  {0xf2d4f,11,1,"\x8b\x6c\x24\x30\x48\x8d\x05\x26\x9e\x91\x00",R2_VENEER(claim_marine),(Addr)claim_point,{0xf2d5a,0xf2ced,0xa0cb80},{0}},
  {0x114977,5,1,"\xe8\x64\xca\xf2\xff",R2_VENEER(claim_crew),(Addr)claim_planned_occupant,{0x11497c},{0}},
  {0x114fbc,5,1,"\xe8\x1f\xc4\xf2\xff",R2_VENEER(claim_crew),(Addr)claim_planned_occupant,{0x114fc1},{0}},
  {0xf2947,5,1,"\xe8\x94\xea\xf4\xff",R2_VENEER(claim_boat),(Addr)claim_planned_occupant,{0xf294c},{0}},
  {0x6d175,8,1,"\x48\x05\xd0\x61\xd4\x00\xff\xd0",R2_VENEER(p1_call),(Addr)claim_enter,{0x6d17d},{0}},
  {0x8598d,8,1,"\x48\x05\xd0\x61\xd4\x00\xff\xd0",R2_VENEER(p1_call),(Addr)claim_enter,{0x85995},{0}},
  {0xeb6ca,11,1,"\x48\x05\xd0\x61\xd4\x00\x49\x8b\xcf\xff\xd0",R2_VENEER(claim_seat_correction),(Addr)claim_enter,{0xeb6d5},{0}},
  {0x1224b6,11,1,"\x48\x05\xd0\x61\xd4\x00\x45\x8b\xc6\xff\xd0",R2_VENEER(claim_coastal_entry),(Addr)claim_enter,{0x1224c1},{0}}
};
#define CLAIM_NHOOK (sizeof(claim_hooks)/sizeof(*claim_hooks))
static unsigned sight_mask;
static GameplayHook sight_hooks[] = {
 {0xba6d5,5,SIGHT_REACTION|SIGHT_SMOKE|SIGHT_LIVE_TEST|SIGHT_PRO_BOTS,"\xe8\x06\x0a\x08\x00",R2_VENEER(p1_call),(Addr)sight_aim,{0xba6da},{0}},
 {0x120ef6,5,SIGHT_SMOKE|SIGHT_PRO_GRENADE,"\xe8\x95\xbc\xff\xff",R2_VENEER(p1_call),(Addr)sight_grenade,{0x120efb},{0}},
 {0x13387d,5,SIGHT_SMOKE|SIGHT_PRO_GRENADE,"\xe8\x0e\x93\xfe\xff",R2_VENEER(p1_call),(Addr)sight_grenade,{0x133882},{0}},
 {0x13109f,5,SIGHT_SMOKE,"\xe8\x6c\x2c\xfc\xff",R2_VENEER(p1_call),(Addr)sight_frame,{0x1310a4},{0}},
 {0xba919,5,SIGHT_PRO_BOTS,"\xe8\x12\xe9\x07\x00",R2_VENEER(pro_aim_turn),(Addr)sight_aim_turn,{0xba91e},{0}},
 {0xba942,5,SIGHT_PRO_BOTS,"\xe8\xe9\xe8\x07\x00",R2_VENEER(pro_aim_turn),(Addr)sight_aim_turn,{0xba947},{0}},
 {0xba9f5,8,SIGHT_PRO_BOTS,"\xf3\x0f\x10\x38\xf3\x0f\x5d\xfe",R2_VENEER(pro_fire_cone),(Addr)sight_fire_cone,{0xba9fd},{0}},
 {0xbadd9,5,SIGHT_PRO_BOTS,"\xe8\x02\x84\xff\xff",R2_VENEER(p1_call),(Addr)sight_fire_burst,{0xbadde},{0}},
};
#define SIGHT_NHOOK (sizeof(sight_hooks)/sizeof(*sight_hooks))
static bool pro_native_reaction_active;
static GameplayHook pro_native_reaction_hook = {
  0x13b454,5,1,"\xf3\x0f\x11\x6b\x3c",R2_VENEER(pro_native_reaction),(Addr)sight_native_reaction_delay,{0x13b459},{0}
};
static unsigned grenade_cooldown_base,support_cooldown_base;
static unsigned pro_grenade_cooldown(void) {
  return pro_grenade_active ? grenade_cooldown_base*PRO_STRESS_COOLDOWN_PCT/100 : grenade_cooldown_base;
}
static unsigned pro_grenade_contact(void) { return pro_grenade_active; }

static unsigned pro_support_cooldown(unsigned bot) {
  return pro_stress_bot((int)bot) ? support_cooldown_base*PRO_STRESS_COOLDOWN_PCT/100 : support_cooldown_base;
}
static GameplayHook pro_grenade_gate = {
  0x11d6b3,6,1,NULL,R2_VENEER(pro_grenade_cooldown),(Addr)pro_grenade_cooldown,{0x11d6b9},{0}
};
static GameplayHook pro_grenade_contact_gate = {
  0x11d2dd,9,1,NULL,R2_VENEER(pro_grenade_contact),(Addr)pro_grenade_contact,{0x227e90,0x11d2e6,0x11d6cc},{0}
};
static GameplayHook pro_support_gate = {
  0x11f70f,5,1,NULL,R2_VENEER(pro_support_cooldown),(Addr)pro_support_cooldown,{0x11f714},{0}
};

static bool path_step_active;
static bool bot_hunt_active;
static bool veh_hpa_active;
static GameplayHook bot_hunt_hook = {
  0xe6c96,5,1,"\xe8\x45\xa4\xf2\xff",R2_VENEER(bot_hunt_path),(Addr)bot_path_start,{0xe6c9b},{0}
};
static GameplayHook veh_hpa_hooks[] = {
  {0xb26bb,5,1,"\xe8\x20\xea\xf5\xff",R2_VENEER(bot_hunt_path),(Addr)hpa_veh_path_start,{0xb26c0},{0}},
  {0xfa50b,5,1,"\xe8\xd0\x7b\xf1\xff",R2_VENEER(p1_call),(Addr)hpa_veh_path_step,{0xfa510},{0}}
};
#define VEH_HPA_NHOOK (sizeof(veh_hpa_hooks)/sizeof(*veh_hpa_hooks))
static bool defender_relief_active;
static GameplayHook defender_relief_hook = {
  0xd0e49,5,1,"\xe8\x32\xa6\xfc\xff",R2_VENEER(p1_call),(Addr)defender_relief_goal,{0xd0e4e},{0}
};
static GameplayHook path_step_hook = {
  0xe6e0f,5,1,"\xe8\xcc\xb2\xf2\xff",R2_VENEER(path_step),(Addr)infantry_path_step,{0xe6e14},{0}
};
static GameplayHook repair_hooks[] = {
 {0x85181,5,1,"\xe8\x6a\x60\x06\x00",R2_VENEER(p1_call),(Addr)mounted_driver,{0x85186},{0}},
 {0x85758,5,1,"\xb3\x01\x0f\xb6\xc3",R2_VENEER(promote),(Addr)repair_promote,{0x8576d,0x85548},{0}},
 {0x6cd40,6,1,"\x8b\x15\xd2\x0e\xb4\x00",R2_VENEER(wait_crew),(Addr)repair_wait_crew,{0xbadc18,0x6cd46,0x6cc5b},{0}},
 {0x6d128,8,1,"\x85\xf6\x0f\x85\x18\x01\x00\x00",R2_VENEER(board_crew),(Addr)repair_board_crew,{0x6d130,0x6d248,0x6d212},{0}},
 {0x6d208,5,1,"\xe8\xd3\x85\x05\x00",R2_VENEER(takeover),(Addr)repair_takeover_count,{0xc57e0,0x6d20d},{0}},
 {0x96002,12,2,"\x44\x0f\x2e\xfb\x7a\x06\x0f\x84\xd7\x00\x00\x00",R2_VENEER(unstick),(Addr)repair_drive,{0x9600e,0x960e5},{0}},
 {0xd6da5,8,2,"\xc7\x44\x24\x58\x00\x00\x80\x3f",R2_VENEER(escape_angles),0,{0xd6dad,0x95696,0xd6f23},{0}},
 {0xd6e3e,5,2,"\xe8\x0d\x1f\x00\x00",R2_VENEER(escape_probe),(Addr)escape_area,{0xd6e43,0xd8d50,0x95696},{0}},
 {0xd6f72,5,2,"\xe8\xd9\x1d\x00\x00",R2_VENEER(escape_probe),(Addr)escape_area,{0xd6f77,0xd8d50,0x95696},{0}},
 {0x956f9,5,2,"\xe8\x02\x3b\x04\x00",R2_VENEER(escape_last_turn),0,{0x956fe,0xd9200},{0}},
 {0x93581,5,2,"\x83\xff\xfe\x75\x10",R2_VENEER(route_reply),(Addr)repair_route_reply,{0x93586,0x93596},{0}},
 {0x933cb,5,2,"\xe8\x70\xaf\x0a\x00",R2_VENEER(p1_call),(Addr)repair_local_route,{0x933d0},{0}},
 {0x93a5f,5,2,"\xe8\xcc\x38\x04\x00",R2_VENEER(p1_call),(Addr)repair_route_rejoin,{0x93a64},{0}},
 {0x94284,5,2,"\xe8\xf7\xc7\x07\x00",R2_VENEER(p1_call),(Addr)remember_rejected_corner,{0x94289},{0}},
 {0x85850,7,2,"\x48\x8b\x91\x80\x0d\x00\x00",R2_VENEER(crew_age),(Addr)route_exit_stamp,{0x85863,MOD_TICK},{0}},
 {0x9669f,7,2,"\x48\x8b\x96\x80\x0d\x00\x00",R2_VENEER(driver_age),(Addr)route_exit_stamp,{0x966b2,MOD_TICK},{0}},
 {0x128c52,8,4,"\x85\xf6\x0f\x88\x84\x01\x00\x00",R2_VENEER(spawn),(Addr)repair_spawn,{0x128c5a,0x128dde},{0}},
 {0x1292ee,8,4,"\xf3\x0f\x58\xcf\xf3\x0f\x58\xc8",R2_VENEER(defender_distance),(Addr)defender_spawn_distance,{0x1292f6,0x129338,0x12934d},{0}},
 {0xe939a,5,4,"\xe8\x81\x78\x02\x00",R2_VENEER(repush),(Addr)repair_repush,{0xe939f},{0}},
};
#define R2_NHOOK (sizeof(repair_hooks)/sizeof(*repair_hooks))
static unsigned repair_mask;

/* Native per-bot support records are static for the lifetime of bf1bot.dll.
   Remember only tasks that made it through the stock equipment/recipient scan. */
static Addr supply_assignment[2];
static bool supply_active;
#include "ammo_supply.inc"

static int supply_candidate(Addr player, unsigned kind, Addr soldier) {
  if ((kind!=2 && kind!=3) || !local_identity(player)) return 0;
  Addr task=__atomic_load_n(&supply_assignment[kind-2],__ATOMIC_ACQUIRE);
  if (task && __atomic_load_n((Addr *)(task+8),__ATOMIC_RELAXED)==player &&
      __atomic_load_n((Addr *)(task+0x10),__ATOMIC_RELAXED)==soldier &&
      __atomic_load_n((unsigned *)(task+0x18),__ATOMIC_RELAXED)==kind &&
      __atomic_load_n((unsigned *)(task+0x20),__ATOMIC_RELAXED)<3) {
    uint64_t start=__atomic_load_n((uint64_t *)(task+0x30),__ATOMIC_RELAXED);
    uint64_t now=__atomic_load_n((uint64_t *)(p1_mod+MOD_TICK),__ATOMIC_RELAXED);
    if (now>=start && now-start<=480) return -1;
  }
  return 1;
}

static int supply_candidate_frame(Addr player,unsigned reserve,Addr soldier,const BYTE *frame,unsigned recipient) {
  unsigned kind=*(const unsigned *)(frame-0x5c);
  if (kind==2 || kind==3) {
    unsigned bot=*(const unsigned *)(frame+0x28),slot=*(const unsigned *)(frame-0x60);
    unsigned generation=__atomic_load_n((unsigned *)(p1_mod+MOD_GENERATION),__ATOMIC_RELAXED);
    SpotVec position;
    /* The stock position reader wrote three floats at rsp+0x40 (rbp-0xc0). */
    memcpy(&position,frame-0xc0,sizeof(position));
    uint64_t now=__atomic_load_n((uint64_t *)(p1_mod+MOD_TICK),__ATOMIC_RELAXED);
    if (supply_drop_throttled(bot,recipient,kind,position,now,generation)) return -1;
    if (kind==3 && supply_crate_equipped(bot,slot,generation)) {
      AcquireSRWLockShared(&crate_supply_lock);
      bool served=crate_already_served(bot,recipient,player,soldier,(int)reserve,position,now,generation);
      ReleaseSRWLockShared(&crate_supply_lock);
      if (served) return -1;
    }
  }
  int native=supply_candidate(player,kind,soldier);
  if (!native && (kind==2 || kind==3) && pro_stress_bot((int)*(const unsigned *)(frame+0x28))) return 2;
  return native;
}

static void supply_begin(Addr task, unsigned bot) {
  unsigned kind=spot_int(task+0x18);
  if (kind==3 && !reserve_supply_crate(task,bot)) return;
  if (kind==2 || kind==3) {
    Addr target=spot_ptr(task+8);
    unsigned recipient=target ? spot_int(target+0x1d08) : CRATE_PLAYERS;
    SpotVec pos;
    memcpy(&pos,(const void *)(task+0xac),sizeof pos);
    uint64_t now=*(const uint64_t *)(task+0x30);
    unsigned generation=__atomic_load_n((unsigned *)(p1_mod+MOD_GENERATION),__ATOMIC_RELAXED);
    supply_record_drop(bot,recipient,kind,pos,now,generation);
  }
  if ((kind==2 || kind==3) && local_identity(spot_ptr(task+8))) {
    __atomic_store_n(&supply_assignment[kind-2],task,__ATOMIC_RELEASE);
    plog("player_supply_begin bot=%u kind=%s",bot,kind==2 ? "heal" : "ammo");
  }
}

static GameplayHook supply_hooks[] = {
 {0x11f026,5,1,"\x0f\x2f\xcf\x72\x6b",R2_VENEER(supply_candidate),(Addr)supply_candidate_frame,{0x11f02b,0x11f096},{0}},
 {0x11f1ba,5,1,"\xe8\x21\xa1\xf8\xff",R2_VENEER(supply_begin),(Addr)supply_begin,{0xa92e0,0x11f1bf},{0}},
 {0x11f234,7,1,"\x41\x88\xbe\xc8\x00\x00\x00",R2_VENEER(supply_discharge),(Addr)supply_crate_discharged,{0x11f23b},{0}},
};
#define SUPPLY_NHOOK (sizeof(supply_hooks)/sizeof(*supply_hooks))

static unsigned aa_pause_ticks;
static bool aa_pause_active;
static GameplayHook aa_pause_hook = {
  0x84d47,7,1,"\x48\x8b\x05\x12\x56\xe4\x00",R2_VENEER(aa_pause),(Addr)&aa_pause_ticks,
  {MOD_TICK,0xeca360,0x84d4e},{0}
};

/* BF1OFFLINE's ProjectileEntityData.Explosion / BulletEntityData.DudExplosion
   point to separate ExplosionEntityData records. Only read the extended
   BulletEntityData layout for the primary shell of the known HE blueprint. */
static const char *mortar_effect_binding(Addr projectile, unsigned field, const char *expected) {
  Addr explosion, effect;
  BYTE enabled;
  char name[128];
  if (!spot_read(projectile+field,&explosion,sizeof explosion)) return "unreadable";
  if (!explosion) return "no_explosion";
  if (!spot_read(explosion+0xcf,&enabled,sizeof enabled) ||
      !spot_read(explosion+0x60,&effect,sizeof effect)) return "unreadable";
  if (!enabled) return "disabled";
  if (!effect) return "no_effect";
  if (!elite_read_name(effect,name,sizeof name) || !name[0]) return "unreadable";
  return !_stricmp(name,expected) ? "stock" : "other_effect";
}

/* 0x8e788 passes state+0x18 to 0xa5ba0, which separately checks the
   ServerPlayer and its current soldier. A non-bot victim index alone cannot
   identify the local player. */
static const char *mortar_target_role(const BYTE *state) {
  unsigned kind;
  Addr player, target;
  memcpy(&kind,state+0x3c,sizeof kind);
  if (kind!=0) return kind==1 ? "vehicle" : "unknown";
  memcpy(&player,state+0x18,sizeof player);
  memcpy(&target,state+0x20,sizeof target);
  Addr game=spot_ptr(repair_mod+0xeca360), local=spot_ptr(repair_mod+MOD_LOCAL_ID);
  if (!game || !local || !player || !target || (local>>8)==(UINT64_C(0x4246314400000000)>>8) ||
      spot_ptr(player)!=game+PLAYER_VT || spot_ptr(player+0x1d18)!=target || spot_ptr(target)!=game+SOLDIER_VT)
    return "unknown";
  Addr identity=spot_ptr(player+0x38);
  if (!identity) return "unknown";
  return identity==local ? "local_soldier" : "other_soldier";
}

static void mortar_impact_assets(unsigned bot, const BYTE *state, const BYTE *snapshot, const char *model) {
  if (_stricmp(model,"Gameplay/Gadgets/Support/Mortar/Mortar_Deployed_HE")) return;
  /* 0x103865..0x1039ad saves the validated runtime weapon and the exact
     ProjectileData used for its solver in the mortar tick's snapshot. */
  Addr weapon, projectile;
  memcpy(&weapon,snapshot+0x10,sizeof weapon);
  memcpy(&projectile,snapshot+0x18,sizeof projectile);
  Addr primary=spot_ptr(spot_ptr(weapon+0x130)+0x10);
  Addr blueprint, object;
  char name[128];
  const char *shell="unreadable", *impact="unchecked", *dud="unchecked";
  if (primary && spot_read(primary+0xf0,&blueprint,sizeof blueprint)) {
    if (!blueprint) shell="no_blueprint";
    else if (elite_read_name(blueprint,name,sizeof name) && name[0]) {
      if (_stricmp(name,"Gameplay/Gadgets/Support/Mortar/Mortar_Projectile_Frag")) shell="other_shell";
      else if (spot_read(blueprint+0x40,&object,sizeof object)) {
        if (!object || object!=projectile) shell="data_mismatch";
        else {
          shell="stock";
          impact=mortar_effect_binding(projectile,0xb8,"FX/Weapons/Grenades/FX_Grenade_AT");
          dud=mortar_effect_binding(projectile,0x138,"FX/Weapons/Grenades/FX_Grenade_Frag_01");
        }
      }
    }
  }
  Addr entity, target;
  unsigned rounds;
  memcpy(&entity,state+8,sizeof entity);
  memcpy(&target,state+0x20,sizeof target);
  memcpy(&rounds,state+0x64,sizeof rounds);
  ((void (*)(const char *,...))(repair_mod+0xc57e0))(
      "mortar_impact_assets index=%u entity=%p rounds=%u target=%p target_role=%s shell=%s impact=%s dud=%s",
      bot,(void *)entity,rounds,(void *)target,mortar_target_role(state),shell,impact,dud);
}

static bool mortar_assets_active;
static GameplayHook mortar_assets_hook = {
  0x8e743,7,1,"\x8b\x4d\x24\x48\x8b\x45\x10",R2_VENEER(mortar_assets),(Addr)mortar_impact_assets,
  {0x8e74a},{0}
};

/* Pick a point around the AI's target before the game checks its shot.
   Each confirmed discharge advances rounds. Repeated aim updates for one
   round must keep the same point or the gunner may never finish aiming. */
static unsigned mortar_accuracy=65;
static uint32_t bot_choice_hash(uint32_t value) {
  value^=value>>16;
  value*=UINT32_C(0x7feb352d);
  value^=value>>15;
  value*=UINT32_C(0x846ca68b);
  return value^(value>>16);
}
static uint64_t mortar_offset(unsigned bot,unsigned rounds) {
  static const float dirs[8][2]={
    {1,0},{.7071068f,.7071068f},{0,1},{-.7071068f,.7071068f},
    {-1,0},{-.7071068f,-.7071068f},{0,-1},{.7071068f,-.7071068f}
  };
  if (bot>=254 || mortar_accuracy>=100) return 0;
  uint32_t generation=__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED);
  uint32_t hash=bot_choice_hash(rounds*UINT32_C(0x9e3779b9)+bot+generation*257u);
  float radius=(100-mortar_accuracy)*0.24f*((1+(hash>>8)%256)/256.0f);
  if (pro_stress_bot((int)bot)) radius*=PRO_STRESS_MORTAR_SPREAD_PCT/100.0f;
  float offset[2]={radius*dirs[hash&7][0],radius*dirs[hash&7][1]};
  uint64_t packed;
  memcpy(&packed,offset,sizeof packed);
  return packed;
}
static bool mortar_scatter_active;
static GameplayHook mortar_scatter_hook={
  0x8e7d3,6,1,"\xf2\x44\x0f\x11\x4d\x90",R2_VENEER(mortar_scatter),(Addr)mortar_offset,{0x8e7d9},{0}
};

/* The Verdun census identifies this exact vehicle blueprint. Wrecks, the
   scenery variant and other Xpack vehicles must keep their stock classes. */
static bool is_bl9(const char *model) {
  return model && (*model=='X' || *model=='x') &&
         !_stricmp(model,"Xpack1/Gameplay/Vehicles/GBR_BL9/GBR_BL9");
}

enum { FIXED_ALLOW, FIXED_BLOCK_MG, FIXED_BLOCK_ALL };
static unsigned fixed_seat_policy;
static bool fixed_seat_active;
static unsigned fixed_frequency=150;
static float fixed_score_weight=1.0f;
static bool fixed_interest_active;

/* The foot planner has already checked the team, an empty operator seat and
   its fixed-weapon type. Its reservation, reachability and entry checks follow. */
static bool fixed_candidate(unsigned kind,unsigned total,unsigned same,unsigned bot) {
  if (!fixed_frequency || bot>=254 || kind<1 || kind>3) return false;
  if (fixed_frequency<100) {
    uint64_t tick=__atomic_load_n((uint64_t *)(repair_mod+MOD_TICK),__ATOMIC_RELAXED);
    if (!pro_stress_bot((int)bot) && bot_choice_hash((unsigned)(tick/120)*257u+bot)%100>=fixed_frequency) return false;
  }
  unsigned all_limit=2+(fixed_frequency>100)+(fixed_frequency>=175);
  unsigned kind_limit=1+(fixed_frequency>=(kind==1 ? 200u : 150u));
  if (pro_stress_bot((int)bot)) ++kind_limit;
  return total<all_limit && same<kind_limit;
}
static GameplayHook fixed_interest_hooks[]={
  {0x6ca91,9,1,"\xf3\x44\x0f\x10\x1d\x5a\xc6\x1b\x00",R2_VENEER(fixed_weight),
   (Addr)&fixed_score_weight,{0x6ca9a},{0}},
  {0x6cc1a,6,1,"\x83\x7d\x84\x02\x73\x3b",R2_VENEER(fixed_interest),
   (Addr)fixed_candidate,{0x6cd40,0x6cc5b},{0}}
};

/* These two instruction choices are the existing GUI switches, including in
   installations with an older patch table and no additional INI settings. */
static unsigned fixed_seat_settings(Addr mod) {
  if (!spot_bytes(mod+0x6ce92,"\xe9\xe9\xab\x1b\x00",5)) return FIXED_BLOCK_ALL;
  if (!spot_bytes(mod+0x6cc15,"\x83\xf9\x02",3)) return FIXED_BLOCK_MG;
  return FIXED_ALLOW;
}

static bool fixed_seat_blocked(const char *model) {
  if (fixed_seat_policy==FIXED_ALLOW) return false;
  unsigned kind=((unsigned (*)(const char *))(repair_mod+MOD_FIXED_KIND))(model);
  return kind==3 || (fixed_seat_policy==FIXED_BLOCK_ALL &&
                     (kind==1 || kind==2 || is_bl9(model)));
}

typedef BYTE (*VehicleSnapshot)(Addr,CrewSnapshot *);

/* Both stock on-foot paths require a fresh snapshot before any navigation,
   side-seat handoff or native entry, even when the target is already cached. */
static BYTE fixed_board_snapshot(Addr entity,CrewSnapshot *out) {
  return ((VehicleSnapshot)(repair_mod+MOD_VEHICLE))(entity,out) && !fixed_seat_blocked(out->model);
}

/* The crew planner reads the model at entity->data+0x1d8. Its cached request
   and post-spawn correction use the same seat-array field at entity+0x1c0.
   Crew deployment does not require the world transform of a foot target. */
static Addr fixed_crew_seats(Addr array_field) {
  Addr seats=((CrewRead)(repair_mod+0x413e0))(array_field);
  if (!seats) return 0;
  Addr data=spot_ptr(array_field-0x1c0+0x30);
  char model[sizeof(((CrewSnapshot *)0)->model)];
  if (read_game_string(spot_ptr(data+0x1d8),model,sizeof(model)) && fixed_seat_blocked(model)) return 0;
  return seats;
}

static GameplayHook fixed_seat_hooks[] = {
  {0x6cba3,5,1,"\xe8\xb8\x74\x09\x00",R2_VENEER(p1_call),(Addr)fixed_board_snapshot,{0x6cba8},{0}},
  {0x6cf24,5,1,"\xe8\x37\x71\x09\x00",R2_VENEER(p1_call),(Addr)fixed_board_snapshot,{0x6cf29},{0}},
  {0x7d495,5,1,"\xe8\x46\x3f\xfc\xff",R2_VENEER(p1_call),(Addr)fixed_crew_seats,{0x7d49a},{0}},
  {0xefe57,5,1,"\xe8\x84\x15\xf5\xff",R2_VENEER(p1_call),(Addr)fixed_crew_seats,{0xefe5c},{0}},
  {0xeb651,5,1,"\xe8\x8a\x5d\xf5\xff",R2_VENEER(p1_call),(Addr)fixed_crew_seats,{0xeb656},{0}}
};
#define FIXED_SEAT_NHOOK (sizeof(fixed_seat_hooks)/sizeof(*fixed_seat_hooks))

/* The mod's mortar seat publishes world-space aim into its own bot input row
   after applying the mounted controller (0x8ed45). AimArtillery uses the same
   gunner axes and indirect-fire HUD. The fixed seat already owns the snapshot,
   selected target, trajectory checks, action keys and current weapon state. */
static void bl9_input(const CrewSnapshot *seat,unsigned bot,const SpotVec *direction,float pitch) {
  if (bot>=256 || !is_bl9(seat->model) || !isfinite(pitch) ||
      !isfinite(direction->x) || !isfinite(direction->z) ||
      (direction->x==0 && direction->z==0)) return;
  BYTE *input=(BYTE *)(repair_mod+0xbb27f0+(Addr)bot*0x1000);
  *(uint32_t *)(input+0x4d0)|=1;
  input[0x4dc]&=0xfc;
  *(float *)(input+0x4f0)=-atan2f(direction->x,direction->z);
  *(float *)(input+0x4f4)=pitch;
}

static bool bl9_active;
static GameplayHook bl9_hooks[] = {
 {0xab1de,5,1,"\x48\x85\xed\x74\x6c",R2_VENEER(bl9_kind),(Addr)is_bl9,{0xab1e3,0xab251},{0}},
 {0xd2156,5,1,"\x83\xff\x01\x75\x18",R2_VENEER(bl9_limits),(Addr)is_bl9,{0xd215b,0xd2173,0xd2189},{0}},
 {0x84b9e,6,1,"\xc6\x45\x82\x01\xeb\x06",R2_VENEER(bl9_input),(Addr)bl9_input,{0x84baa},{0}}
};
#define BL9_NHOOK (sizeof(bl9_hooks)/sizeof(*bl9_hooks))

static GameplayHook crate_hooks[] = {
 {0xf6a33,8,1,"\x45\x33\xf6\x44\x89\x74\x24\x4c",R2_VENEER(crate_pass),(Addr)prefer_slot,{0xf6a3b},{0}},
 {0xf6bd3,7,1,"\x45\x85\xf6\x75\x08\x84\xc0",R2_VENEER(crate_filter),(Addr)preferred_asset,{0xf6be0,0xf6d64},{0}}
};
#define CRATE_NHOOK (sizeof(crate_hooks)/sizeof(*crate_hooks))
static GameplayHook soldier_damage_hook = {
  0x6aa47,10,1,"\x48\x8b\x05\x32\x5c\x83\x00\x4d\x8b\xc4",R2_VENEER(soldier_damage),(Addr)scale_soldier_hit,
  {0x8a0680,0x6aa51},{0}
};
static GameplayHook loadout_hooks[] = {
 {0x136014,5,4,"\xe8\xa7\x03\xfc\xff",R2_VENEER(p1_call),(Addr)elite_build,{0x136019},{0}},
 {0x12c6f5,5,4,"\xe8\xa6\x95\x00\x00",R2_VENEER(p1_call),(Addr)elite_spawn_tick,{0x12c6fa},{0}},
 {0xf64d4,5,15,"\xe8\x37\x62\xf8\xff",R2_VENEER(p1_call),(Addr)bot_infantry_class,{0xf64d9},{0}},
 {0xf6ac8,10,10,"\x41\x83\xfc\x02\x0f\x85\x95\x00\x00\x00",R2_VENEER(weapon_filter),(Addr)bot_weapon_blocked,{0xf6ad2,0xf6b67,0xf6d64},{0}},
 {0xf7162,5,2,"\x41\xb6\x01\xeb\x03",R2_VENEER(weapon_verify),(Addr)verify_infantry_weapons,{0xf716a},{0}}
};
#define LOADOUT_NHOOK (sizeof(loadout_hooks)/sizeof(*loadout_hooks))

static bool player_menu_active;
static GameplayHook player_menu_hooks[] = {
 {0xf68d0,7,1,"\x33\xc9\x3d\x00\x01\x00\x00",R2_VENEER(player_menu_count),(Addr)player_menu_count,{0xf68d7},{0}},
 {0xf7147,5,1,"\x48\x85\xc0\x74\x1b",R2_VENEER(player_menu_equipped),(Addr)player_menu_equipped,{0xf714c,0xf7167},{0}}
};

static GameplayHook name_hooks[] = {
  {0x149a18,5,1,"\xe8\xd3\x19\xed\xff",R2_VENEER(p1_call),(Addr)bot_display_name,{0x149a1d},{0}},
  {0x149a76,5,1,"\xe8\xd5\x74\xef\xff",R2_VENEER(p1_call),(Addr)bot_name_readback,{0x149a7b},{0}}
};

static GameplayHook player_hooks[] = {
 {0x148de0,5,P1_SEAT|P1_DEPLOY|P1_TEAM|P1_CLAIMS|P1_METRICS,"\xe8\x0b\x58\xfe\xff",R2_VENEER(p1_call),(Addr)player_roster_tick,{0x148de5},{0}},
 {0x85add,11,P1_SEAT,"\x84\xdb\x74\x64\x48\x8b\x0d\x10\xae\xc2\x00",R2_VENEER(player_yield),(Addr)mounted_player_yield,{0x85ae8,0x85b45,MOD_TICK},{0}},
 {0x7cdcc,5,P1_DEPLOY,"\xe8\x7f\x3e\xfc\xff",R2_VENEER(p1_tank),(Addr)player_deploy_enabled,{0x7cdd1},{0}},
 {0x7d107,5,P1_DEPLOY,"\xe8\x44\x3b\xfc\xff",R2_VENEER(p1_plane),(Addr)player_deploy_enabled,{0x7d10c},{0}},
 {0xf0087,5,P1_DEPLOY,"\x41\xff\xd0\x84\xc0",R2_VENEER(p1_reserved),(Addr)player_reserved,{0xf008c},{0}},
 {0x14929a,7,P1_TEAM|P1_PRO_BOTS,"\x44\x3b\xe1\x44\x0f\x47\xe1",R2_VENEER(p1_room),(Addr)bot_roster_limit,{0x1492a1},{0}},
 {0x8a98c,5,P1_TEAM,"\xe8\x0f\xdb\xfe\xff",R2_VENEER(p1_call),(Addr)player_team_capture,{0x8a991},{0}},
 {0x8a9cf,6,P1_TEAM,"\x49\x8b\xd6\x49\x8b\xcf",R2_VENEER(p1_dispatch),0,{0x8a9d5,0x8a9db},{0}},
 {0x7574a,5,P1_TEAM,"\xe8\x91\x00\x05\x00",R2_VENEER(p1_call),(Addr)team_ui_event,{0x7574f},{0}},
 {0x148cf1,5,P1_TEAM,"\xe8\x1a\x4e\x00\x00",R2_VENEER(p1_call),(Addr)team_disabled_tick,{0x148cf6},{0}},
 {0x8aa20,5,P1_TEAM,"\xe8\x0b\x6c\x08\x00",R2_VENEER(p1_call),(Addr)player_team_button,{0x8aa25},{0}},
 {0x7564b,5,P1_TEAM,"\xe8\x90\x01\x05\x00",R2_VENEER(p1_call),(Addr)player_leave,{0x75650},{0}},
 {0xc0ec4,5,P1_TEAM,"\xe8\x17\x49\x00\x00",R2_VENEER(p1_call),(Addr)player_leave,{0xc0ec9},{0}},
};
#define P1_NHOOK (sizeof(player_hooks)/sizeof(*player_hooks))

static bool gameplay_install(Addr mod, unsigned mask, GameplayHook *hooks, unsigned count, const char *name) {
  for (unsigned i=0;i<count;++i) if (hooks[i].feature & mask)
    if (!spot_bytes(mod+hooks[i].rva,hooks[i].expect,hooks[i].len)) {
      plog("%s EXPECT failed rva=0x%X",name,hooks[i].rva);
      return false;
    }
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  size_t relay_bytes=(size_t)count*256;
  BYTE *relay=spot_relay(mod,relay_bytes);
  if (!relay) return false;
  unsigned pages=0;
  unsigned n=0;
  for (unsigned i=0;i<count;++i) if (hooks[i].feature & mask) {
    const BYTE *code=hooks[i].code;
    BYTE *dst=relay+256*i;
    size_t size=hooks[i].end-code;
    size_t index=hooks[i].slots-code;
    if (size>256 || index>size || (size-index)%8 || size-index>32) goto failed;
    memcpy(dst,code,size);
    Addr slots[4]={hooks[i].fn};
    for (unsigned j=1;j<(size-index)/8;++j)
      slots[j]=mod+hooks[i].continuation[j-1];
    memcpy(dst+index,slots,size-index);
    BYTE *at=(BYTE *)mod+hooks[i].rva;
    BYTE *patch=hooks[i].applied;
    memset(patch,0x90,hooks[i].len);
    patch[0]=0xe9;
    int32_t disp=(int32_t)((Addr)dst-(Addr)(at+5));
    memcpy(patch+1,&disp,sizeof(disp));
    Addr addr=(Addr)at, page_mask=~((Addr)si.dwPageSize-1);
    if (!allow_page(g_patch_pages,&pages,(BYTE *)(addr&page_mask),si.dwPageSize) ||
        !allow_page(g_patch_pages,&pages,(BYTE *)((addr+hooks[i].len-1)&page_mask),si.dwPageSize))
      goto failed;
    ++n;
  }
  DWORD old;
  if (!VirtualProtect(relay,relay_bytes,PAGE_EXECUTE_READ,&old) ||
      !FlushInstructionCache(GetCurrentProcess(),relay,relay_bytes)) goto failed;
  repair_mod=mod;
  for (unsigned i=0;i<count;++i) if (hooks[i].feature & mask) {
    BYTE *at=(BYTE *)mod+hooks[i].rva;
    memcpy(at,hooks[i].applied,hooks[i].len);
    FlushInstructionCache(GetCurrentProcess(),at,hooks[i].len);
  }
  restore_pages(g_patch_pages,pages,si.dwPageSize);
  plog("%s installed=%u mask=%u",name,n,mask);
  return true;
failed:
  restore_pages(g_patch_pages,pages,si.dwPageSize);
  VirtualFree(relay,0,MEM_RELEASE);
  return false;
}

/* Reuse the exact active patch bytes so custom cooldown tables stay valid.
   Let the patch-table watchdog check the new jump instead of the old immediate. */
static bool install_pro_overlay(GameplayHook *hook,PATCH *row,const char *name) {
  hook->expect=(const char *)row->repl;
  if (!gameplay_install(p1_mod,1,hook,1,name)) return false;
  memcpy(row->repl,hook->applied,hook->len);
  return true;
}

static bool install_pro_grenade_contact(void) {
  if (!spot_bytes(p1_mod+0x227e90,
                  "\x41\x83\xfc\x02\x72\x09\x0f\x2f\x0d\x13\x00\x00\x00\xeb\x03"
                  "\x0f\x2f\xc8\x0f\x82\x24\x58\xef\xff\xe9\x39\x54\xef\xff",29)) return false;
  for (int i=0;i<g_npatch;++i) {
    PATCH *row=&g_patches[i];
    if (row->applied && row->rva==pro_grenade_contact_gate.rva && row->len==9 &&
        !memcmp(row->repl,"\xe9\xae\xab\x10\x00\x90\x90\x90\x90",9))
      return install_pro_overlay(&pro_grenade_contact_gate,row,"pro_grenade_contact");
  }
  return false;
}

static bool install_pro_cooldown(GameplayHook *hook, const char *opcode,
                                 unsigned opcode_size,unsigned *base,const char *name) {
  for (int i=0;i<g_npatch;++i) {
    PATCH *row=&g_patches[i];
    if (!row->applied || row->rva!=hook->rva || (unsigned)row->len!=hook->len ||
        memcmp(row->repl,opcode,opcode_size)) continue;
    unsigned value;
    memcpy(&value,row->repl+opcode_size,sizeof value);
    if (!value || value>3600) return false;
    *base=value;
    return install_pro_overlay(hook,row,name);
  }
  return false;
}

static void configure_bot_respawn(const WCHAR *ini) {
  bot_extra_ms=respawn_extra_millis(ini);
  bool observe=profile_uint_setting(ini,L"respawn",L"observe_events",0,1)==1;
  unsigned extra=bot_extra_ms ? RESPAWN_EXTRA : 0;
  bool identified=observe && observer_dispatch_supported(p1_mod);
  unsigned wanted=extra | (identified ? RESPAWN_OBSERVE : 0);
  if (wanted) {
    respawn_callbacks(identified);
    if (gameplay_install(p1_mod,wanted,bot_respawn_hooks,BOT_RESPAWN_NHOOK,"bot_respawn"))
      bot_respawn_mask=wanted;
    else if (extra && identified) {
      respawn_callbacks(false);
      if (gameplay_install(p1_mod,extra,bot_respawn_hooks,BOT_RESPAWN_NHOOK,"bot_respawn"))
        bot_respawn_mask=extra;
    }
  }
  if (extra) plog("bot_respawn extra_ms=%u installed=%u",bot_extra_ms,!!(bot_respawn_mask&RESPAWN_EXTRA));
  if (observe) plog("respawn_observer installed=%u timing=event_only output=runtime_log",!!(bot_respawn_mask&RESPAWN_OBSERVE));
}

static void gameplay_watchdog(GameplayHook *hooks, unsigned count, unsigned mask, const char *name) {
  unsigned n=0,ok=0;
  for (unsigned i=0;i<count;++i) if (hooks[i].feature & mask) {
    ++n;
    ok+=spot_bytes(repair_mod+hooks[i].rva,hooks[i].applied,hooks[i].len);
  }
  if (n) plog("%s watchdog intact=%u total=%u%s",name,ok,n,
              ok==n ? "" : " REVERTED detected; live code left untouched");
}

typedef struct { ULONGLONG at_ms, cpu_100ns; } CpuSample;
static void process_cpu_usage(CpuSample *previous);
static void start_background_scheduling(HMODULE mod);

static DWORD WINAPI watchdog(LPVOID param) {
  HMODULE m = (HMODULE)param;
  CpuSample cpu={0};
  start_background_scheduling(m);
  process_cpu_usage(&cpu);
  for (int round = 0; round < 30; round++) {
    fixed_input_wait(500);
    for (int i = 0; i < g_npatch; i++) {
      PATCH *p = &g_patches[i];
      if (p->applied == 1 || p->applied == 2) {
        unsigned char data[MAXLEN];
        int ok = read_exact((BYTE *)m + p->rva, data, p->len);
        for (int k = 0; ok && k < p->len; ++k)
          if (p->hasrepl[k] && data[k] != p->repl[k]) ok = 0;
        if (!ok) {
          plog("patch 0x%X: REVERTED detected; live code left untouched", p->rva);
          p->applied = 0;
        }
      }
    }
  }
  int ok = 0, fail = 0;
  for (int i = 0; i < g_npatch; i++) {
    if (g_patches[i].applied) ok++; else fail++;
  }
  spot_watchdog();
  vehicle_watchdog();
  gameplay_watchdog(repair_hooks,R2_NHOOK,repair_mask,"v35_hooks");
  if (claim_active) gameplay_watchdog(claim_hooks,CLAIM_NHOOK,1,"vehicle_claims");
  gameplay_watchdog(player_hooks,P1_NHOOK,p1_features,"p1_hooks");
  if (bot_respawn_mask) gameplay_watchdog(bot_respawn_hooks,BOT_RESPAWN_NHOOK,bot_respawn_mask,"bot_respawn");
  if (path_step_active) gameplay_watchdog(&path_step_hook,1,1,"infantry_path_budget");
  if (bot_hunt_active) gameplay_watchdog(&bot_hunt_hook,1,1,"bot_hunt");
  if (veh_hpa_active) gameplay_watchdog(veh_hpa_hooks,VEH_HPA_NHOOK,1,"veh_hpa_nav");
  if (foot_recovery_active) gameplay_watchdog(foot_recovery_hooks,FOOT_RECOVERY_NHOOK,1,"infantry_recovery");
  if (defender_relief_active) gameplay_watchdog(&defender_relief_hook,1,1,"defender_relief");
  if (sight_mask) gameplay_watchdog(sight_hooks,SIGHT_NHOOK,sight_mask,"combat_sight");
  if (pro_native_reaction_active)
    gameplay_watchdog(&pro_native_reaction_hook,1,1,"pro_native_reaction");
  if (aa_pause_active) gameplay_watchdog(&aa_pause_hook,1,1,"fixed_aa");
  if (bl9_active) gameplay_watchdog(bl9_hooks,BL9_NHOOK,1,"bl9_howitzer");
  if (fixed_seat_active) gameplay_watchdog(fixed_seat_hooks,FIXED_SEAT_NHOOK,1,"fixed_weapon_seats");
  if (supply_active) gameplay_watchdog(supply_hooks,SUPPLY_NHOOK,1,"player_supply");
  if (mortar_assets_active) gameplay_watchdog(&mortar_assets_hook,1,1,"mortar_impact_assets");
  if (mortar_scatter_active) gameplay_watchdog(&mortar_scatter_hook,1,1,"mortar_aim_spread");
  if (fixed_interest_active) gameplay_watchdog(fixed_interest_hooks,2,1,"fixed_weapon_frequency");
  if (crate_active) gameplay_watchdog(crate_hooks,CRATE_NHOOK,1,"ammo_crate");
  if (soldier_damage_active) gameplay_watchdog(&soldier_damage_hook,1,1,"soldier_damage");
  if (loadout_mask) gameplay_watchdog(loadout_hooks,LOADOUT_NHOOK,loadout_mask,"bot_loadout");
  if (player_menu_active) gameplay_watchdog(player_menu_hooks,2,1,"player_elite_menu");
  if (names_active) gameplay_watchdog(name_hooks,2,1,"bot_names");
  plog("watchdog end: applied=%d failed=%d total=%d", ok, fail, g_npatch);
  if (repair_mask || spot_hooks_on || vehicle_hooks_on || path_step_active || defender_relief_active || p1_features) {
    /* The existing worker only reads state and writes counters after the byte watchdog. */
    fixed_input_wait(15000);
    for (;;) {
      process_cpu_usage(&cpu);
      spot_flush();
      if (defender_relief_active) relief_flush();
      tick_latency_summary();
      if (path_step_active) {
        LONG full=InterlockedExchange(&path_full_steps,0), reduced=InterlockedExchange(&path_reduced_steps,0);
        if (full || reduced) plog("infantry_path_steps full=%ld reduced=%ld",full,reduced);
      }
      if (bot_hunt_active) {
        LONG hunts=InterlockedExchange(&bot_hunt_redirects,0);
        LONG flanks=InterlockedExchange(&bot_flank_routes,0);
        LONG deep=InterlockedExchange(&pro_deep_flank_routes,0);
        if (hunts || flanks || deep) plog("bot_routing hunts=%ld flanks=%ld pro_deep_flanks=%ld",hunts,flanks,deep);
      }
      if (repair_mask && spot_ptr(repair_mod+0xbadbe8)) repair_summary();
      fixed_input_wait(30000);
    }
  }
  while (p1_features&P1_SEAT) fixed_input_wait(30000);
  return 0;
}

/* ================= process CPU topology (KERNEL32 only) ================= */
#define TOPO_MAX_L3 8
#define TOPO_MAX_CORES 128

enum { TOPO_AUTO, TOPO_OFF, TOPO_FORCE, TOPO_ALL, TOPO_SOFT };
typedef struct {
  ULONGLONG sys_mask, proc_mask;
  int mode;
  unsigned group_count;
  unsigned l3_count;
  struct { unsigned size_kb; ULONGLONG mask; } l3[TOPO_MAX_L3];
  unsigned core_count;
  struct { unsigned eff; ULONGLONG mask; } cores[TOPO_MAX_CORES];
} TopoInput;

typedef struct {
  int applied;
  const char *mode;
  const char *reason;
  ULONGLONG mask;
  unsigned phys, lps;
  unsigned l3_top_mb, l3_second_mb, eff_tiers;
} TopoDecision;

static unsigned topo_popcount(ULONGLONG v) {
  unsigned n = 0;
  while (v) { v &= v - 1; ++n; }
  return n;
}

/* Process user+kernel time includes every game thread. One CPU second per
   elapsed second means one fully occupied logical CPU over the window. */
static void process_cpu_usage(CpuSample *previous) {
  FILETIME created,exited,kernel,user;
  if (!GetProcessTimes(GetCurrentProcess(),&created,&exited,&kernel,&user)) return;
  ULARGE_INTEGER k={.LowPart=kernel.dwLowDateTime,.HighPart=kernel.dwHighDateTime};
  ULARGE_INTEGER u={.LowPart=user.dwLowDateTime,.HighPart=user.dwHighDateTime};
  CpuSample now={GetTickCount64(),k.QuadPart+u.QuadPart};
  if (previous->at_ms && now.at_ms>previous->at_ms && now.cpu_100ns>=previous->cpu_100ns) {
    ULONGLONG wall=now.at_ms-previous->at_ms;
    double cpu_ms=(now.cpu_100ns-previous->cpu_100ns)/10000.0;
    DWORD_PTR allowed=0,system=0;
    char capacity[64]="";
    if (GetActiveProcessorGroupCount()==1 && GetProcessAffinityMask(GetCurrentProcess(),&allowed,&system))
      snprintf(capacity,sizeof(capacity)," allowed_lps=%u system_lps=%u",topo_popcount(allowed),topo_popcount(system));
    plog("perf_cpu window_ms=%llu cpu_ms=%.1f avg_cores=%.3f%s",wall,cpu_ms,cpu_ms/wall,capacity);
  }
  *previous=now;
}

/* Pure decision function (no Win32 calls) so the offline unit test can drive it. */
static TopoDecision topo_decide(const TopoInput *in) {
  TopoDecision d;
  memset(&d, 0, sizeof(d));
  d.mode = "none";
  d.reason = "";
  if (in->mode==TOPO_OFF) { d.reason="off"; return d; }
  if (in->group_count > 1) { d.reason = "multigroup"; return d; }
  if (!in->sys_mask || !in->proc_mask) { d.reason = "no_mask"; return d; }
  if (in->mode==TOPO_ALL) {
    d.mode="all";
    d.mask=in->sys_mask;
    d.lps=topo_popcount(d.mask);
    for (unsigned i=0;i<in->core_count && i<TOPO_MAX_CORES;++i)
      if (in->cores[i].mask & d.mask) ++d.phys;
    d.applied=d.mask!=in->proc_mask;
    if (!d.applied) d.reason="no_change";
    return d;
  }
  if (in->mode!=TOPO_FORCE && in->proc_mask != in->sys_mask) { d.reason = "already_restricted"; return d; }

  unsigned best = 0, second = 0;
  int best_i = -1;
  for (unsigned i = 0; i < in->l3_count && i < TOPO_MAX_L3; ++i) {
    unsigned kb = in->l3[i].size_kb;
    if (kb > best) { second = best; best = kb; best_i = (int)i; }
    else if (kb > second) second = kb;
  }
  d.l3_top_mb = best / 1024;
  d.l3_second_mb = second / 1024;
  bool l3_ok = in->l3_count >= 2 && best_i >= 0 && second > 0 &&
               (ULONGLONG)best * 2 >= (ULONGLONG)second * 3;

  unsigned max_eff = 0, min_eff = ~0u, tiers = 0;
  bool seen[256]={0};
  for (unsigned i = 0; i < in->core_count && i < TOPO_MAX_CORES; ++i) {
    BYTE rank=(BYTE)in->cores[i].eff;
    if (!seen[rank]) { seen[rank]=true; ++tiers; }
    if (in->cores[i].eff > max_eff) max_eff = in->cores[i].eff;
    if (in->cores[i].eff < min_eff) min_eff = in->cores[i].eff;
  }
  bool eff_ok = in->core_count > 0 && max_eff > min_eff;
  ULONGLONG eff_mask = 0;
  for (unsigned i = 0; i < in->core_count && i < TOPO_MAX_CORES; ++i)
    if (eff_ok && in->cores[i].eff == max_eff) eff_mask |= in->cores[i].mask;
  d.eff_tiers = tiers;

  if (l3_ok && eff_ok) { d.mask = in->l3[best_i].mask & eff_mask; d.mode = "l3+eff"; }
  else if (l3_ok) { d.mask = in->l3[best_i].mask; d.mode = "l3"; }
  else if (eff_ok) { d.mask = eff_mask; d.mode = "eff"; }
  else { d.reason = in->l3_count >= 2 ? "symmetric_l3" : "uniform"; return d; }

  d.mask &= in->proc_mask & in->sys_mask;
  if (!d.mask) { d.reason = "empty_mask"; return d; }
  if (d.mask == in->proc_mask) { d.reason = "no_change"; return d; }

  unsigned phys = 0;
  for (unsigned i = 0; i < in->core_count && i < TOPO_MAX_CORES; ++i) {
    ULONGLONG m = in->cores[i].mask;
    if (m && (m & ~d.mask) == 0) ++phys;
  }
  d.phys = phys;
  d.lps = topo_popcount(d.mask);
  /* Never starve the renderer: need >= 4 physical cores and >= 6 logical CPUs. */
  if (phys < 4 || d.lps < 6) { d.reason = "too_few_cores"; d.mask = 0; return d; }
  d.applied = 1;
  return d;
}

static bool topo_collect(TopoInput *in) {
  memset(in, 0, sizeof(*in));
  in->group_count = GetActiveProcessorGroupCount();
  DWORD_PTR proc = 0, sys = 0;
  if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys)) return false;
  in->proc_mask = (ULONGLONG)proc;
  in->sys_mask = (ULONGLONG)sys;

  DWORD len = 0;
  GetLogicalProcessorInformationEx(RelationCache, NULL, &len);
  if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && len) {
    BYTE *buf = (BYTE *)malloc(len);
    if (buf) {
      if (GetLogicalProcessorInformationEx(RelationCache, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len)) {
        const DWORD minimum=offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX,Cache.GroupMask)+sizeof(GROUP_AFFINITY);
        for (DWORD off = 0; len-off >= minimum; ) {
          SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(buf + off);
          if (e->Size<minimum || e->Size>len-off) break;
          if (e->Relationship == RelationCache && e->Cache.Level == 3 &&
              e->Cache.Type == CacheUnified && e->Cache.CacheSize) {
            ULONGLONG m = (ULONGLONG)e->Cache.GroupMask.Mask;
            unsigned kb = e->Cache.CacheSize / 1024;
            unsigned j = 0;
            while (j < in->l3_count && in->l3[j].mask != m) ++j;
            if (j == in->l3_count && in->l3_count < TOPO_MAX_L3) { in->l3[j].mask = m; ++in->l3_count; }
            if (j < in->l3_count && kb > in->l3[j].size_kb) in->l3[j].size_kb = kb;
          }
          off += e->Size;
        }
      }
      free(buf);
    }
  }

  len = 0;
  GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
  if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && len) {
    BYTE *buf = (BYTE *)malloc(len);
    if (buf) {
      if (GetLogicalProcessorInformationEx(RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len)) {
        /* Core records can be shorter than the largest union member. */
        const DWORD minimum=offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX,Processor.GroupMask)+sizeof(GROUP_AFFINITY);
        for (DWORD off = 0; len-off >= minimum; ) {
          SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(buf + off);
          if (e->Size<minimum || e->Size>len-off) break;
          if (e->Relationship == RelationProcessorCore && in->core_count < TOPO_MAX_CORES) {
            in->cores[in->core_count].eff = e->Processor.EfficiencyClass;
            in->cores[in->core_count].mask = (ULONGLONG)e->Processor.GroupMask[0].Mask;
            ++in->core_count;
          }
          off += e->Size;
        }
      }
      free(buf);
    }
  }
  return true;
}

typedef struct { ULONG Version; ULONG ControlMask; ULONG StateMask; } TopoThrottleState;

static void topo_disable_throttling(void) {
  HMODULE k = GetModuleHandleW(L"kernel32.dll");
  typedef BOOL (WINAPI *PFN_SetProcessInformation)(HANDLE, int, PVOID, DWORD);
  PFN_SetProcessInformation fn = k ? (PFN_SetProcessInformation)GetProcAddress(k, "SetProcessInformation") : NULL;
  if (!fn) { plog("perf_throttle disabled=0 reason=unsupported"); return; }
  TopoThrottleState st;
  st.Version = 1;                 /* PROCESS_POWER_THROTTLING_CURRENT_VERSION */
  st.ControlMask = 0x1;           /* PROCESS_POWER_THROTTLING_EXECUTION_SPEED */
  st.StateMask = 0x0;             /* clear it: no execution-speed throttling */
  if (fn(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &st, sizeof(st)))
    plog("perf_throttle disabled=1");
  else
    plog("perf_throttle disabled=0 win32=%lu", GetLastError());
}

static int topology_mode(const WCHAR *pref) {
  pref+=wcsspn(pref,L" \t");
  size_t len=wcscspn(pref,L";#");
  while (len && (pref[len-1]==L' ' || pref[len-1]==L'\t')) --len;
  if (len==3 && !_wcsnicmp(pref,L"all",len)) return TOPO_ALL;
  if (len==4 && !_wcsnicmp(pref,L"soft",len)) return TOPO_SOFT;
  if (len==5 && !_wcsnicmp(pref,L"force",len)) return TOPO_FORCE;
  if ((len==3 && !_wcsnicmp(pref,L"off",len)) || (len && wcschr(L"0fFnN",pref[0]))) return TOPO_OFF;
  return TOPO_AUTO;
}

typedef BOOL (WINAPI *SetCpuSets)(HANDLE,const ULONG *,ULONG);
typedef BOOL (WINAPI *GetCpuSets)(PSYSTEM_CPU_SET_INFORMATION,ULONG,PULONG,HANDLE,ULONG);
typedef BOOL (WINAPI *GetDefaultSets)(HANDLE,PULONG,ULONG,PULONG);
typedef UINT (WINAPI *TimerPeriod)(UINT);
static SetCpuSets select_worker_sets;
static ULONG secondary_ids[64], secondary_count;
static bool schedule_background,request_timer;
static TimerPeriod end_period;

static unsigned cpu_ids(const BYTE *buf,DWORD bytes,ULONGLONG mask,ULONG *ids) {
  unsigned n=0;
  for (DWORD off=0;bytes-off>=sizeof(DWORD)*2;) {
    const SYSTEM_CPU_SET_INFORMATION *e=(const SYSTEM_CPU_SET_INFORMATION *)(buf+off);
    if (e->Size<sizeof(DWORD)*2 || e->Size>bytes-off) break;
    if (e->Type==CpuSetInformation && e->Size>=sizeof(*e) && !e->CpuSet.Group &&
        (!e->CpuSet.Allocated || e->CpuSet.AllocatedToTargetProcess) && e->CpuSet.LogicalProcessorIndex<64 &&
        (mask&(1ull<<e->CpuSet.LogicalProcessorIndex)) && n<64) ids[n++]=e->CpuSet.Id;
    off+=e->Size;
  }
  return n;
}

static bool apply_soft_sets(TopoDecision *d,const TopoInput *in) {
  HMODULE k=GetModuleHandleW(L"kernel32.dll");
  GetCpuSets query=(GetCpuSets)GetProcAddress(k,"GetSystemCpuSetInformation");
  GetDefaultSets current=(GetDefaultSets)GetProcAddress(k,"GetProcessDefaultCpuSets");
  SetCpuSets set=(SetCpuSets)GetProcAddress(k,"SetProcessDefaultCpuSets");
  select_worker_sets=(SetCpuSets)GetProcAddress(k,"SetThreadSelectedCpuSets");
  if (!query || !current || !set) { d->reason="cpu_sets_unavailable"; return false; }
  ULONG n=0,bytes=0,preferred[64];
  HANDLE self=GetCurrentProcess();
  if (!current(self,NULL,0,&n) || n) { d->reason="existing_cpu_sets"; return false; }
  query(NULL,0,&bytes,self,0);
  BYTE *buf=bytes ? malloc(bytes) : NULL;
  if (!buf || !query((PSYSTEM_CPU_SET_INFORMATION)buf,bytes,&bytes,self,0)) {
    free(buf); d->reason="query_cpu_sets"; return false;
  }
  n=cpu_ids(buf,bytes,d->mask,preferred);
  unsigned other=cpu_ids(buf,bytes,in->proc_mask & ~d->mask,secondary_ids);
  free(buf);
  if (n!=d->lps || !set(self,preferred,n)) { d->reason="cpu_sets_not_applied"; return false; }
  secondary_count=other;
  schedule_background=true;
  return true;
}

static bool background_entry(Addr start,Addr mod) {
  return (start==mod+0x14bcf0 && spot_bytes(start,"\x48\x89\x5c\x24\x08\x48\x89\x6c\x24\x10",10)) ||
         (start==mod+0x149dc0 && spot_bytes(start,"\x48\x89\x5c\x24\x08\x48\x89\x74\x24\x10",10));
}

static void start_background_scheduling(HMODULE mod) {
  if (request_timer) {
    HMODULE mm=LoadLibraryExW(L"winmm.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32);
    TimerPeriod begin=mm ? (TimerPeriod)GetProcAddress(mm,"timeBeginPeriod") : NULL;
    TimerPeriod end=mm ? (TimerPeriod)GetProcAddress(mm,"timeEndPeriod") : NULL;
    if (begin && end && !begin(1)) end_period=end;
    plog("perf_timer requested_ms=1 applied=%d",end_period!=NULL);
  }
  if (!schedule_background) return;
  if (secondary_count && select_worker_sets)
    select_worker_sets(GetCurrentThread(),secondary_ids,secondary_count);
  SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
  typedef LONG (NTAPI *ThreadInfo)(HANDLE,ULONG,PVOID,ULONG,PULONG);
  ThreadInfo query=(ThreadInfo)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"NtQueryInformationThread");
  if (!query) return;
  HANDLE snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
  if (snapshot==INVALID_HANDLE_VALUE) return;
  THREADENTRY32 e={.dwSize=sizeof(e)};
  unsigned workers=0;
  if (Thread32First(snapshot,&e)) do {
    if (e.th32OwnerProcessID!=GetCurrentProcessId()) continue;
    HANDLE t=OpenThread(THREAD_QUERY_INFORMATION|THREAD_SET_INFORMATION,FALSE,e.th32ThreadID);
    if (!t) continue;
    Addr start=0;
    if (GetProcessIdOfThread(t)==GetCurrentProcessId() && !query(t,9,&start,sizeof(start),NULL) &&
        background_entry(start,(Addr)mod)) {
      bool selected=secondary_count && select_worker_sets && select_worker_sets(t,secondary_ids,secondary_count);
      bool lowered=GetThreadPriority(t)==THREAD_PRIORITY_NORMAL && SetThreadPriority(t,THREAD_PRIORITY_BELOW_NORMAL);
      workers+=selected || lowered;
    }
    CloseHandle(t);
  } while (Thread32Next(snapshot,&e));
  CloseHandle(snapshot);
  plog("perf_background writers_adjusted=%u secondary_sets=%lu",workers,secondary_count);
}

static void apply_topology(void) {
  static LONG once;
  if (InterlockedCompareExchange(&once, 1, 0)) return;

  WCHAR pref[32];
  GetPrivateProfileStringW(L"performance", L"prefer_vcache_or_pcores", L"auto", pref, 32, g_tweakpath);
  int mode = topology_mode(pref);
  request_timer=GetPrivateProfileIntW(L"performance",L"high_precision_timer",1,g_tweakpath)==1;
  UINT boost = (UINT)GetPrivateProfileIntW(L"performance", L"boost_priority", 0, g_tweakpath);
  UINT throttle = (UINT)GetPrivateProfileIntW(L"performance", L"disable_power_throttling", 1, g_tweakpath);

  if (throttle) topo_disable_throttling();
  if (boost) {
    DWORD cls = boost >= 2 ? HIGH_PRIORITY_CLASS : ABOVE_NORMAL_PRIORITY_CLASS;
    plog("perf_priority class=%lu ok=%d", (unsigned long)cls,
         SetPriorityClass(GetCurrentProcess(), cls) ? 1 : 0);
  }

  TopoInput in={0};
  TopoDecision d;
  if (mode==TOPO_OFF) {
    memset(&d, 0, sizeof(d));
    d.mode = "off";
    d.reason = "ini";
  } else if (!topo_collect(&in)) {
    memset(&d, 0, sizeof(d));
    d.mode = "none";
    d.reason = "query";
  } else {
    in.mode = mode;
    d = topo_decide(&in);
  }

  int applied = 0;
  if ((mode==TOPO_AUTO || mode==TOPO_SOFT) && d.reason &&
      (!strcmp(d.reason,"uniform") || !strcmp(d.reason,"symmetric_l3")))
    schedule_background=true; /* priority only; keep existing CPU selections */
  if (d.applied && (mode==TOPO_AUTO || mode==TOPO_SOFT)) {
    applied=apply_soft_sets(&d,&in);
  } else if (d.applied) {
    applied = SetProcessAffinityMask(GetCurrentProcess(), (DWORD_PTR)d.mask) ? 1 : 0;
    if (!applied) d.reason = "set_failed";
    else {
      DWORD_PTR actual=0,system=0;
      if (!GetProcessAffinityMask(GetCurrentProcess(),&actual,&system) || actual!=(DWORD_PTR)d.mask) {
        applied=0;
        d.reason="readback_mismatch";
      }
    }
  }
  char extra[80] = "";
  if (!applied && d.reason && d.reason[0]) snprintf(extra, sizeof(extra), " reason=%s", d.reason);
  char masks[80]="";
  if (in.sys_mask) snprintf(masks,sizeof(masks)," proc_mask=0x%llX sys_mask=0x%llX",in.proc_mask,in.sys_mask);
  plog("perf_topology requested=%s mode=%s l3=%uMB/%uMB eff_tiers=%u pick=0x%llX phys=%u lps=%u applied=%d%s%s",
       mode==TOPO_ALL ? "all" : mode==TOPO_FORCE ? "force" : mode==TOPO_AUTO ? "auto" : mode==TOPO_SOFT ? "soft" : "off", d.mode, d.l3_top_mb, d.l3_second_mb, d.eff_tiers,
       (unsigned long long)d.mask, d.phys, d.lps, applied, extra, masks);
}

/* Clamped float reader for [vehicles] tuning keys such as unstuck_speed_max=0.85. */
static float tweak_float(const WCHAR *section, const WCHAR *key, float fallback, float lo, float hi) {
  WCHAR value[64], *end;
  DWORD n = GetPrivateProfileStringW(section, key, L"", value,
                                     (DWORD)(sizeof(value)/sizeof(value[0])), g_tweakpath);
  if (!n || n >= (DWORD)(sizeof(value)/sizeof(value[0]))-1) return fallback;
  double v = wcstod(value, &end);
  if (end == value) return fallback;
  if (!(v >= (double)lo)) return lo;
  if (v > (double)hi) return hi;
  return (float)v;
}

static float damage_ratio(const WCHAR *key) {
  unsigned n=profile_uint_setting(g_tweakpath,L"rules",key,100,300);
  return n>=25 ? n/100.0f : 1.0f;
}

/* Runtime rewrite of the shipped patch repl bytes (bf1bot_patches.txt stays untouched). */
static void configure_runtime_tuning(void) {
  UINT retry = (UINT)GetPrivateProfileIntW(L"vehicles", L"driver_retry_ticks", 600, g_tweakpath);
  if (retry < 300) retry = 300;
  if (retry > 2700) retry = 2700;
  UINT aa = (UINT)GetPrivateProfileIntW(L"aircraft", L"aa_acquisition_m", 800, g_tweakpath);
  if (aa < 300) aa = 300;
  if (aa > 1500) aa = 1500;
  float aa_m = (float)aa;
  WCHAR value[32];
  int enabled=GetPrivateProfileIntW(L"mortar",L"enabled",1,g_tweakpath);
  int ticks=-1, cap=-1, interval=-1;
  if (GetPrivateProfileStringW(L"mortar",L"post_shot_ticks",L"",value,32,g_tweakpath)) {
    long n=wcstol(value,NULL,10);
    ticks=n<60 ? 60 : n>127 ? 127 : (int)n;
  }
  int tuned_retry = 0, tuned_aa = 0;
  float radius=tweak_float(L"support",L"radius_m",0,6,30);
  unsigned ammo=profile_uint_setting(g_tweakpath,L"support",L"ammo_threshold",0,100);
  bool set_radius=false,set_ammo=false;
  for (int i = 0; i < g_npatch; ++i) {
    PATCH *p = g_patches + i;
    if (radius && p->rva==0x227804 && p->len==4 && !memcmp(p->expect,"\0\0\0\0",4)) {
      memcpy(p->repl,&radius,4); set_radius=true;
    }
    if (ammo>=5 && p->rva==0x11f00b && p->len==3 &&
        !memcmp(p->expect,"\x83\xf8\x0f",3) && !memcmp(p->repl,"\x83\xf8",2)) {
      p->repl[2]=(BYTE)ammo; set_ammo=true;
    }
    if ((p->rva==0x11dc02 && p->len==5 && p->repl[0]==0xb9) ||
        (p->rva==0x11e25a && p->len==5 && p->repl[0]==0xbb) ||
        (p->rva==0x11e262 && p->len==3 && !memcmp(p->repl,"\x83\xf8",2))) {
      int off=p->len==3 ? 2 : 1;
      if (!enabled) memset(p->repl+off,0,p->len-off);
      if (p->rva==0x11dc02) cap=p->repl[off];
    }
    if (p->rva==0x8e715 && p->len==4 && !memcmp(p->repl,"\x48\x83\xc0",3)) {
      if (ticks>=0) p->repl[3]=(BYTE)ticks;
      interval=p->repl[3];
    }
    if (p->rva == 0x966f0 && p->len == 7 && !memcmp(p->repl, "\x49\x8d\x81\x2c\x01\0\0", 7)) {
      memcpy(p->repl + 3, &retry, sizeof(retry));
      tuned_retry = 1;
    }
    if (p->rva == 0x96733 && p->len == 6 && !memcmp(p->repl, "\x41\xb8\x0a\0\0\0", 6)) {
      UINT secs = retry / 30;
      memcpy(p->repl + 2, &secs, sizeof(secs));
    }
    if (p->rva == 0x227bdb && p->len == 8 && !memcmp(p->repl, "\x00\x40\x9c\x44\x00\x00\xfa\x43", 8)) {
      memcpy(p->repl, &aa_m, sizeof(aa_m));
      tuned_aa = 1;
    }
  }
  if (set_radius || set_ammo)
    plog("support_tuning radius_m=%.2f override_radius=%d ammo_threshold=%u override_ammo=%d",
         radius,set_radius,ammo,set_ammo);
  plog("mortar_tuning enabled=%d team_limit=%d post_shot_ticks=%d",enabled,cap,interval);
  plog("perf_tuning driver_retry_ticks=%u applied=%d aa_acquisition_m=%u applied=%d",
       retry, tuned_retry, aa, tuned_aa);
}

static void configure_grenade_timing(void) {
  UINT pct = GetPrivateProfileIntW(L"grenades", L"base_cooldown_pct", 55, g_tweakpath);
  UINT ms = GetPrivateProfileIntW(L"grenades", L"dense_contact_ms", 220, g_tweakpath);
  if (pct < 25 || pct > 200) { plog("grenades: invalid base_cooldown_pct, using 55"); pct = 55; }
  if (ms < 100 || ms > 1500) { plog("grenades: invalid dense_contact_ms, using 220"); ms = 220; }
  DWORD ticks = (450 * pct + 50) / 100;
  float seconds = ms / 1000.0f;
  for (int i = 0; i < g_npatch; i++) {
    PATCH *p = g_patches + i;
    if (p->rva == 0x11d6b3 && p->len == 6 && !memcmp(p->repl, "\x48\x05\xf8\0\0\0", 6))
      memcpy(p->repl + 2, &ticks, sizeof(ticks));
    if (p->rva == 0x227eb0 && p->len == 4 && !memcmp(p->repl, "\xae\x47\x61\x3e", 4))
      memcpy(p->repl, &seconds, sizeof(seconds));
  }
}

static bool apply_configured_patches(HMODULE m, DWORD image_size) {
  if (GetPrivateProfileIntW(L"rules",L"upstream_only",0,g_tweakpath)==1) {
    plog("upstream_only enabled=1; native gameplay and Windows scheduling unchanged");
    return false; /* no patch watchdog to start */
  }
  bool elite_ai_enabled=elite_switch_enabled(L"enabled");
  bool elite_player_enabled=elite_switch_enabled(L"player_enabled");
  bool data_path_arg=elite_data_path_arg(GetCommandLineW());
  plog("elite_startup ai_enabled=%d player_enabled=%d data_path_arg=%d",
       elite_ai_enabled,elite_player_enabled,data_path_arg);
  apply_topology();          /* once, before any patch/relay work */
  if (!load_patches()) {
    plog("patch table not applied");
    return false;
  }
  configure_grenade_timing();
  repair_takeover=GetPrivateProfileIntW(L"vehicles",L"enable_driver_takeover",1,g_tweakpath)==1;
  repair_unstuck=GetPrivateProfileIntW(L"vehicles",L"enable_vehicle_unstuck",1,g_tweakpath)==1;
  repair_ops=GetPrivateProfileIntW(L"operations",L"enable_ops_frontline_fix",1,g_tweakpath)==1;
  repair_delay_ms=GetPrivateProfileIntW(L"vehicles",L"driver_takeover_delay_ms",1500,g_tweakpath);
  if (repair_delay_ms<1500 || repair_delay_ms>7000) repair_delay_ms=1500;
  unstuck_trigger_ms=(unsigned)GetPrivateProfileIntW(L"vehicles",L"unstuck_trigger_ms",1200,g_tweakpath);
  if (unstuck_trigger_ms<400 || unstuck_trigger_ms>5000) unstuck_trigger_ms=1200;
  unstuck_reverse_ms=(unsigned)GetPrivateProfileIntW(L"vehicles",L"unstuck_reverse_ms",2800,g_tweakpath);
  if (unstuck_reverse_ms<800 || unstuck_reverse_ms>6000) unstuck_reverse_ms=2800;
  unstuck_forward_ms=(unsigned)GetPrivateProfileIntW(L"vehicles",L"unstuck_forward_ms",800,g_tweakpath);
  if (unstuck_forward_ms<200 || unstuck_forward_ms>3000) unstuck_forward_ms=800;
  unstuck_max_attempts=(unsigned)GetPrivateProfileIntW(L"vehicles",L"unstuck_max_attempts",4,g_tweakpath);
  if (unstuck_max_attempts<1 || unstuck_max_attempts>8) unstuck_max_attempts=4;
  unstuck_speed_max=tweak_float(L"vehicles",L"unstuck_speed_max",0.85f,0.1f,3.0f);
  unstuck_min_move_m=tweak_float(L"vehicles",L"unstuck_min_move_m",1.5f,0.2f,10.0f);
  if (!repair_takeover) {
    for (int i=0;i<g_npatch;++i) {
      PATCH *p=g_patches+i;
      if ((p->rva==0x966f0 && p->len==7) || (p->rva==0x96733 && p->len==6))
        memcpy(p->repl,p->expect,p->len);
    }
  }
  configure_runtime_tuning();   /* [vehicles]/[aircraft] knobs, after the takeover restore */
  for (int i = 0; i < g_npatch; ++i) {
    if (!patch_preflight(m, image_size, g_patches + i)) {
      plog("preflight failed; nothing written");
      return false;
    }
  }
  if (!patch_commit(m)) return false;
  plog("patch summary: ok=%d fail=0 skipped=0", g_npatch);
  configure_motion_log_sampling(m, image_size);
  bool foot_avoid_enabled=GetPrivateProfileIntW(L"performance",L"enable_foot_avoidance",1,g_tweakpath)==1;
  bool foot_fast_stall=false;
  if (foot_avoid_enabled) {
    for (int i=0;i<g_npatch;++i) {
      PATCH *row=&g_patches[i];
      if (row->applied && row->rva==0x227df0 && row->len>=44 &&
          !memcmp(row->repl+32,"\x66\x66\x26\x3f",4) && !memcmp(row->repl+40,"\x66\x66\xe6\x3f",4)) {
        DWORD old=0;
        BYTE *dst=(BYTE *)m+0x227df0;
        if (VirtualProtect(dst,44,PAGE_EXECUTE_READWRITE,&old)) {
          memcpy(dst+32,"\x66\x66\xe6\x3e",4); /* 0.45 s sample */
          memcpy(dst+40,"\x00\x00\x80\x3f",4); /* 1.00 s cumulative stall */
          memcpy(row->repl+32,"\x66\x66\xe6\x3e",4);
          memcpy(row->repl+40,"\x00\x00\x80\x3f",4);
          VirtualProtect(dst,44,old,&old);
          FlushInstructionCache(GetCurrentProcess(),dst,44);
          foot_fast_stall=true;
        }
        break;
      }
    }
    foot_redeploy_ready=spot_host_is_bf1offline() &&
      spot_bytes((Addr)m+0x1064ad,"\x48\x05\x10\x5c\x3b\x01\xff\xd0",8);
    if (spot_bytes((Addr)m+0x13dd65,"\xf3\x44\x0f\x10\x35\x8e\xb3\x0e\x00",9) &&
        spot_bytes((Addr)m+0xd4c6a,"\xe8\xb1\xda\x00\x00\x84\xc0\x74\x17",9))
      foot_recovery_active=gameplay_install((Addr)m,1,foot_recovery_hooks,FOOT_RECOVERY_NHOOK,"infantry_recovery");
    plog("foot_avoidance installed=%d fast_stall=%d redeploy_ready=%d",
         (int)foot_recovery_active,(int)foot_fast_stall,(int)foot_redeploy_ready);
    if (!foot_recovery_active) plog("infantry_recovery unavailable");
  } else {
    foot_redeploy_ready=false;
    foot_recovery_active=false;
    plog("foot_avoidance disabled=1 (clean_hpa_test; set enable_foot_avoidance=1 to re-enable)");
  }
  if (GetPrivateProfileIntW(L"performance",L"spread_infantry_path_work",1,g_tweakpath)==1) {
    if (spot_bytes((Addr)m+0xe6e07,"\xba\x00\x08\x00\x00\x48\x8b\x0f",8) &&
        spot_bytes((Addr)m+0xe6e80,"\x48\x2b\x87\x70\x15\x00\x00\x48\x3d\x2c\x01\x00\x00",13))
      path_step_active=gameplay_install((Addr)m,1,&path_step_hook,1,"infantry_path_budget");
    if (!path_step_active) plog("infantry_path_budget unavailable");
  }
  if (spot_bytes((Addr)m+0xe6c8a,"\xf3\x0f\x11\x7c\x24\x28\xf3\x0f\x11\x44\x24\x20",12))
    bot_hunt_active=gameplay_install((Addr)m,1,&bot_hunt_hook,1,"bot_hunt");
  plog("bot_hunt installed=%d pro_only=0 range_m=35 pro_range_m=50 duration_ms=%u cooldown_ms=%u",
       (int)bot_hunt_active,HUNT_DURATION_MS,HUNT_COOLDOWN_MS);
  spot_install(m);
  hpa_veh_tactics_enabled=GetPrivateProfileIntW(L"vehicles",L"enable_veh_frontline_tactics",1,g_tweakpath)==1;
  unsigned rhp=GetPrivateProfileIntW(L"vehicles",L"veh_retreat_hp_pct",45,g_tweakpath);
  if (rhp>=10 && rhp<=85) hpa_veh_retreat_hp_pct=(float)rhp/100.0f;
  unsigned fhp=GetPrivateProfileIntW(L"vehicles",L"veh_resume_hp_pct",95,g_tweakpath);
  if (fhp>=50 && fhp<=100) hpa_veh_resume_hp_pct=(float)fhp/100.0f;
  unsigned esc=GetPrivateProfileIntW(L"vehicles",L"veh_min_escort_allies",3,g_tweakpath);
  if (esc<=12) hpa_veh_min_escort=(int)esc;
  unsigned fdist=GetPrivateProfileIntW(L"vehicles",L"veh_frontline_max_dist",55,g_tweakpath);
  if (fdist>=20 && fdist<=200) hpa_veh_front_max_dist=(float)fdist;
  if (hpa_nav_enabled) {
    veh_hpa_active=gameplay_install((Addr)m,1,veh_hpa_hooks,VEH_HPA_NHOOK,"veh_hpa_nav");
    plog("veh_hpa_nav installed=%d tactics=%d retreat_hp=%.0f%% resume_hp=%.0f%% min_escort=%d front_max=%.0fm",
         (int)veh_hpa_active,(int)hpa_veh_tactics_enabled,
         hpa_veh_retreat_hp_pct*100.0f,hpa_veh_resume_hp_pct*100.0f,
         hpa_veh_min_escort,hpa_veh_front_max_dist);
  }
  vehicle_install(m);
  if (repair_unstuck &&
      (!spot_bytes((Addr)m+0x92370,"\x4d\x8b\xf8\x4c\x89\x45\xb0",7) ||
       !spot_bytes((Addr)m+0x923ca,"\xf3\x45\x0f\x10\x77\x50",6))) {
    repair_unstuck=false;
    plog("vehicle unstuck disabled: native driver snapshot layout mismatch");
  }
  unsigned features=(repair_takeover ? 1u : 0u) | (repair_unstuck ? 2u : 0u) | (repair_ops ? 4u : 0u);
  if (features && gameplay_install((Addr)m,features,repair_hooks,R2_NHOOK,"v35_hooks")) repair_mask=features;
  else if (features) plog("v35_hooks disabled: EXPECT or relay failed");
  unsigned loadout=loadout_rules_config() | elite_config(elite_ai_enabled);
  p1_mod=(Addr)m;
  unsigned damage_percent=soldier_damage_percent(g_tweakpath);
  damage_dealt=damage_ratio(L"player_damage_dealt_percent");
  damage_taken=damage_ratio(L"player_damage_taken_percent");
  damage_bots=damage_ratio(L"ai_damage_percent");
  pro_bots_enabled=spot_host_is_bf1offline() && profile_uint_setting(g_tweakpath,L"rules",L"pro_bots",1,1)==1;
  pro_bots_stress=pro_bots_enabled && profile_uint_setting(g_tweakpath,L"rules",L"pro_bots_stress",1,1)==1;
  if (pro_bots_enabled) loadout|=1;
  if (pro_bots_enabled || damage_percent!=100 || damage_dealt!=1 || damage_taken!=1 || damage_bots!=1) {
    soldier_damage_scale=(float)damage_percent/100.0f;
    soldier_damage_active=gameplay_install((Addr)m,1,&soldier_damage_hook,1,"soldier_damage");
    plog("damage_rules global_pct=%u local_dealt=%.0f local_taken=%.0f bot_vs_bot=%.0f installed=%d",
         damage_percent,100*damage_dealt,100*damage_taken,100*damage_bots,soldier_damage_active);
  }
  if (loadout && gameplay_install((Addr)m,loadout,loadout_hooks,LOADOUT_NHOOK,"bot_loadout")) loadout_mask=loadout;
  if (elite_player_enabled || data_path_arg) {
    player_menu_active=gameplay_install((Addr)m,1,player_menu_hooks,2,"player_elite_menu");
    if (!player_menu_active) plog("player_elite_menu unavailable");
  }
  if (loadout_mask && (prefer_crate || prefer_at || smoke_chance || faction_mode==1 || pro_bots_stress)) {
    crate_active = gameplay_install((Addr)m,1,crate_hooks,CRATE_NHOOK,"loadout_preference");
  }
  random_bot_names=GetPrivateProfileIntW(L"rules",L"random_bot_names",0,g_tweakpath)==1;
  if (random_bot_names) {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    name_seed=counter.LowPart ^ GetCurrentProcessId();
    load_bot_names(g_namespath);
    plog("bot_names custom=%u",name_count);
  }
  if (random_bot_names || pro_bots_enabled) {
    names_active = gameplay_install((Addr)m,1,name_hooks,2,"bot_names");
    if (!names_active) plog("bot_names disabled: EXPECT or relay failed");
  } else plog("bot_names enabled=0");
  aa_pause_ticks=(unsigned)GetPrivateProfileIntW(L"aircraft",L"fixed_aa_pause_ticks",6,g_tweakpath);
  if (aa_pause_ticks>31) aa_pause_ticks=6;
  if (aa_pause_ticks) aa_pause_active=gameplay_install((Addr)m,1,&aa_pause_hook,1,"fixed_aa");
  mortar_assets_active=gameplay_install((Addr)m,1,&mortar_assets_hook,1,"mortar_impact_assets");
  mortar_accuracy=profile_uint_setting(g_tweakpath,L"mortar",L"aim_accuracy_pct",65,100);
  bool mortar_tuning=false;
  for (int i=0;i<g_npatch;++i)
    if (g_patches[i].rva==0x11db4f && g_patches[i].applied) { mortar_tuning=true; break; }
  if (mortar_accuracy<100 && mortar_tuning)
    mortar_scatter_active=gameplay_install((Addr)m,1,&mortar_scatter_hook,1,"mortar_aim_spread");
  if (GetPrivateProfileIntW(L"vehicles",L"enable_bl9_howitzer",1,g_tweakpath)==1) {
    bl9_active=gameplay_install((Addr)m,1,bl9_hooks,BL9_NHOOK,"bl9_howitzer");
    if (!bl9_active) plog("bl9_howitzer unavailable");
  }
  fixed_seat_policy=fixed_seat_settings((Addr)m);
  fixed_frequency=profile_uint_setting(g_tweakpath,L"fixed_weapons",L"use_frequency_pct",150,200);
  if (!fixed_frequency) fixed_seat_policy=FIXED_BLOCK_ALL;
  if (fixed_frequency && (fixed_frequency!=100 || pro_bots_stress) && fixed_seat_policy!=FIXED_BLOCK_ALL) {
    fixed_score_weight=150.0f/fixed_frequency;
    fixed_interest_active=gameplay_install((Addr)m,1,fixed_interest_hooks,2,"fixed_weapon_frequency");
  }
  plog("bot_weapon_settings mortar_accuracy_pct=%u scatter=%u fixed_frequency_pct=%u fixed_interest=%u",
       mortar_accuracy,(unsigned)mortar_scatter_active,fixed_frequency,(unsigned)fixed_interest_active);
  if (claim_config() || pro_bots_stress) {
    claim_active=gameplay_install((Addr)m,1,claim_hooks,CLAIM_NHOOK,"vehicle_claims");
    if (!claim_active) plog("vehicle_claims unavailable; native claims retained");
  }
  if (fixed_seat_policy!=FIXED_ALLOW) {
    fixed_seat_active=gameplay_install((Addr)m,1,fixed_seat_hooks,FIXED_SEAT_NHOOK,"fixed_weapon_seats");
    plog("fixed_weapon_seats policy=%s installed=%d",
         fixed_seat_policy==FIXED_BLOCK_ALL ? "block_all" : "block_heavy_mg",fixed_seat_active);
  }

  QueryPerformanceFrequency(&tick_hz);
  configure_bot_respawn(g_tweakpath);
  sight_reaction_ms=GetPrivateProfileIntW(L"rules",L"shotgun_reaction_ms",0,g_tweakpath);
  if (sight_reaction_ms>800) sight_reaction_ms=0;
  sight_smoke=GetPrivateProfileIntW(L"rules",L"smoke_sight",0,g_tweakpath)==1;
  DWORD aim_test_file=GetFileAttributesW(g_aim_live_path);
  sight_live_enabled=aim_test_file!=INVALID_FILE_ATTRIBUTES && !(aim_test_file&FILE_ATTRIBUTE_DIRECTORY);
  sight_mask=(sight_reaction_ms ? SIGHT_REACTION : 0) | (sight_smoke ? SIGHT_SMOKE : 0) |
             (sight_live_enabled ? SIGHT_LIVE_TEST : 0) | (pro_bots_enabled ? SIGHT_PRO_BOTS : 0) |
             (pro_bots_stress ? SIGHT_PRO_GRENADE : 0);
  if (sight_mask && !gameplay_install(p1_mod,sight_mask,sight_hooks,SIGHT_NHOOK,"combat_sight")) sight_mask=0;
  bool pro_grenade_hook=(sight_mask&SIGHT_PRO_GRENADE) &&
    install_pro_cooldown(&pro_grenade_gate,"\x48\x05",2,&grenade_cooldown_base,"pro_grenade_cooldown");
  bool pro_grenade_contact_hook=(sight_mask&SIGHT_PRO_GRENADE) && install_pro_grenade_contact();
  if (sight_live_enabled) plog("aim_live test_hook=%u",!!(sight_mask&SIGHT_LIVE_TEST));
  if (GetPrivateProfileIntW(L"operations",L"defender_reinforcements",1,g_tweakpath)==1) {
    defender_relief_active=gameplay_install(p1_mod,1,&defender_relief_hook,1,"defender_relief");
    if (!defender_relief_active) plog("defender_relief unavailable");
  }
  for (int i=0;i<g_npatch;++i) {
    if (g_patches[i].rva==0x11f01e && g_patches[i].applied) {
      supply_active=gameplay_install(p1_mod,1,supply_hooks,SUPPLY_NHOOK,"player_supply");
      break;
    }
  }
  bool pro_support_hook=pro_bots_stress && supply_active &&
    install_pro_cooldown(&pro_support_gate,"\xb9",1,&support_cooldown_base,"pro_support_cooldown");
  if (pro_bots_stress) plog("pro_bots_cooldowns grenade_hook=%u grenade_base=%u grenade_contact_hook=%u support_hook=%u support_base=%u cooldown_pct=%u",
                          (unsigned)pro_grenade_hook,grenade_cooldown_base,(unsigned)pro_grenade_contact_hook,(unsigned)pro_support_hook,
                          support_cooldown_base,PRO_STRESS_COOLDOWN_PCT);
  deploy_grace_ms=GetPrivateProfileIntW(L"operations",L"vehicle_spawn_grace_ms",5000,g_tweakpath);
  if (deploy_grace_ms>30000) deploy_grace_ms=5000;
  if (deploy_grace_ms) p1_features|=P1_DEPLOY;
  team_match_limit=GetPrivateProfileIntW(L"teams",L"match_player_limit",0,g_tweakpath);
  if (team_match_limit<4 || team_match_limit>255) team_match_limit=0;
  if (GetPrivateProfileIntW(L"teams",L"enable_player_team_priority",1,g_tweakpath)==1) p1_features|=P1_TEAM;
  if (GetPrivateProfileIntW(L"vehicles",L"enable_player_seat_priority",1,g_tweakpath)==1) {
    configure_seat_input();
    p1_features|=P1_SEAT;
  }
  if (!p1_features) p1_features=claim_active ? P1_CLAIMS : P1_METRICS;
  if (pro_bots_enabled && names_active && soldier_damage_active) p1_features|=P1_PRO_BOTS;
  if (p1_features && !gameplay_install((Addr)m,p1_features,player_hooks,P1_NHOOK,"p1_hooks")) {
    p1_features=0;
    plog("p1_hooks disabled: EXPECT or relay failed");
  }
  if (p1_features&P1_PRO_BOTS) {
    /* Confirm that this build still uses the stored scalar in XMM5
       after the native visibility test. */
    pro_native_reaction_active=spot_bytes(p1_mod+0x13b71c,
      "\x45\x84\xc9\x74\x11\xf3\x0f\x10\x43\x14\x0f\x2f\xc5\x72\x07",15) &&
      gameplay_install(p1_mod,1,&pro_native_reaction_hook,1,"pro_native_reaction");
  }
  if (pro_bots_enabled)
    plog("pro_native_reaction installed=%u delay_pct=%u",
         (unsigned)pro_native_reaction_active,PRO_BOT_NATIVE_REACTION_PCT);
  if (pro_bots_enabled)
    plog("pro_bots installed=%d pct=%u no_scout=1 damage_pct=%u incoming_pct=%u aim_pct=%u head_cm=%u fire_cone_pct=%u aim_hook=%d turn_tau_pct=%u turn_rate_pct=%u burst_dist_pct=%u semi_bonus_pct=%u ads_bonus_pct=%u reaction_pct=%u reaction_base_ms=%u respawn_extra_pct=%u respawn_base_ms=%u",
         !!(p1_features&P1_PRO_BOTS),PRO_BOT_PERCENT,pro_bots_stress ? PRO_STRESS_DAMAGE_PCT : PRO_BOT_DAMAGE_PCT,
         pro_bots_stress ? PRO_STRESS_INCOMING_PCT : PRO_BOT_INCOMING_PCT,
         pro_bots_stress ? PRO_STRESS_AIM_PCT : PRO_BOT_AIM_PCT,
         pro_bots_stress ? PRO_STRESS_HEAD_BIAS_CM : PRO_BOT_HEAD_BIAS_CM,
         pro_bots_stress ? PRO_STRESS_FIRE_CONE_PCT : PRO_BOT_FIRE_CONE_PCT,
         !!(sight_mask&SIGHT_PRO_BOTS),
         pro_bots_stress ? PRO_STRESS_TURN_TAU_PCT : PRO_BOT_TURN_TAU_PCT,
         pro_bots_stress ? PRO_STRESS_TURN_RATE_PCT : PRO_BOT_TURN_RATE_PCT,
         pro_bots_stress ? PRO_STRESS_BURST_DIST_PCT : PRO_BOT_BURST_DIST_PCT,
         pro_bots_stress ? PRO_STRESS_SEMI_BONUS_PCT : PRO_BOT_SEMI_BONUS_PCT,
         pro_bots_stress ? PRO_STRESS_ADS_BONUS_PCT : PRO_BOT_ADS_BONUS_PCT,
         pro_bots_stress ? PRO_STRESS_REACTION_PCT : PRO_BOT_REACTION_PCT,
         sight_reaction_ms,pro_bots_stress ? PRO_STRESS_RESPAWN_EXTRA_PCT : PRO_BOT_RESPAWN_EXTRA_PCT,bot_extra_ms);
  if (pro_bots_stress)
    plog("pro_bots_stress spot_cooldown_pct=%u mortar_spread_pct=%u smoke_pct=%u loadout_hook=%u supply_hook=%u relief_hook=%u",
         PRO_STRESS_SPOT_COOLDOWN_PCT,PRO_STRESS_MORTAR_SPREAD_PCT,PRO_STRESS_SMOKE_PCT,
         (unsigned)crate_active,(unsigned)supply_active,(unsigned)defender_relief_active);
  return true;
}

/* Win32 profile APIs treat a UTF-8 BOM before the first [section] as text.
   Give those APIs a BOM-free startup snapshot, including for hand-edited INIs. */
static bool utf8_profile_copy(const WCHAR *source,WCHAR *copy) {
  FILE *in=_wfopen(source,L"rb");
  if (!in) return false;
  BYTE buffer[4096];
  WCHAR dir[MAX_PATH];
  DWORD n;
  if (fread(buffer,1,3,in)!=3 || memcmp(buffer,"\xef\xbb\xbf",3) ||
      !(n=GetTempPathW(MAX_PATH,dir)) || n>=MAX_PATH || !GetTempFileNameW(dir,L"b1p",0,copy)) {
    fclose(in);
    return false;
  }
  FILE *out=_wfopen(copy,L"wb");
  bool ok=out!=NULL;
  size_t bytes;
  while (ok && (bytes=fread(buffer,1,sizeof(buffer),in))!=0)
    ok=fwrite(buffer,1,bytes,out)==bytes;
  if (ferror(in)) ok=false;
  fclose(in);
  if (out && fclose(out)) ok=false;
  if (!ok) DeleteFileW(copy);
  return ok;
}

static bool apply_patches_and_spot(HMODULE m, DWORD image_size) {
  WCHAR copy[MAX_PATH];
  if (!utf8_profile_copy(g_tweakpath,copy)) return apply_configured_patches(m,image_size);
  WCHAR *original=_wcsdup(g_tweakpath);
  if (original) wcscpy(g_tweakpath,copy);
  bool ok=apply_configured_patches(m,image_size);
  if (original) { wcscpy(g_tweakpath,original); free(original); }
  DeleteFileW(copy);
  return ok;
}

static DWORD WINAPI deferred_patch_worker(LPVOID param) {
  HMODULE m = (HMODULE)param;
  IMAGE_NT_HEADERS64 nt;
  if (!mapped_pe(m, &nt)) {
    plog("patch table not applied: invalid loaded BF1BOT image");
    return 0;
  }
  bool ready = false;
  for (int i = 0; i < 400; ++i) {
    if (module_ready(m, nt.OptionalHeader.SizeOfImage)) {
      ready = true;
      break;
    }
    Sleep(25);
  }
  plog("module=%p unpack_ready=%d", (void *)m, ready ? 1 : 0);
  if (!ready) {
    plog("patch table not applied");
    return 0;
  }
  if (!apply_patches_and_spot(m, nt.OptionalHeader.SizeOfImage)) return 0;
  return watchdog(m);
}

static void do_patch_work(HMODULE m) {
  if (!m) return;
  IMAGE_NT_HEADERS64 nt;
  if (!mapped_pe(m, &nt)) {
    plog("patch table not applied: invalid loaded BF1BOT image");
    return;
  }
  if (module_ready(m, nt.OptionalHeader.SizeOfImage)) {
    plog("module=%p unpack_ready=1", (void *)m);
    if (!apply_patches_and_spot(m, nt.OptionalHeader.SizeOfImage)) return;
    HANDLE t = CreateThread(NULL, 0, watchdog, m, 0, NULL);
    if (t) CloseHandle(t);
    else plog("watchdog start failed (win32=%lu)", GetLastError());
  } else {
    plog("module=%p unpack_ready=0; waiting asynchronously", (void *)m);
    HANDLE t = CreateThread(NULL, 0, deferred_patch_worker, m, 0, NULL);
    if (t) CloseHandle(t);
    else plog("deferred patch worker start failed (win32=%lu)", GetLastError());
  }
}

static bool init_paths(void) {
  DWORD n = GetModuleFileNameW(g_self, g_selfpath, PATH_CAP);
  WCHAR *slash = n && n < PATH_CAP ? wcsrchr(g_selfpath, L'\\') : NULL;
  if (!slash) return false;
  size_t len = (size_t)(slash - g_selfpath) + 1;
  if (len + sizeof(L"bf1bot_aim_live.txt") / sizeof(WCHAR) > PATH_CAP) return false;
  memcpy(g_modpath, g_selfpath, len * sizeof(WCHAR));
  memcpy(g_patchpath, g_selfpath, len * sizeof(WCHAR));
  memcpy(g_spotpath, g_selfpath, len * sizeof(WCHAR));
  memcpy(g_logpath, g_selfpath, len * sizeof(WCHAR));
  wcscpy(g_modpath + len, L"bf1bot.dll");
  wcscpy(g_patchpath + len, L"bf1bot_patches.txt");
  wcscpy(g_spotpath + len, L"bf1bot_spot.ini");
  memcpy(g_tweakpath, g_selfpath, len * sizeof(WCHAR));
  wcscpy(g_tweakpath + len, L"bf1bot_tweaks.ini");
  memcpy(g_namespath,g_selfpath,len*sizeof(WCHAR));
  wcscpy(g_namespath+len,L"bf1bot_names.txt");
  memcpy(g_aim_live_path,g_selfpath,len*sizeof(WCHAR));
  wcscpy(g_aim_live_path+len,L"bf1bot_aim_live.txt");
  wcscpy(g_logpath + len, L"bf1bot_patch.log");

  DWORD exe_n = GetModuleFileNameW(NULL, g_exepath, PATH_CAP);
  if (!exe_n || exe_n >= PATH_CAP) g_exepath[0] = 0;

  DWORD t = GetTempPathW(PATH_CAP, g_temp_log);
  if (t && t < PATH_CAP - 48) {
    if (g_temp_log[t - 1] != L'\\') {
      g_temp_log[t++] = L'\\';
      g_temp_log[t] = 0;
    }
    swprintf(g_temp_log + t, 48, L"BF1BOT-%lu-patch.log", GetCurrentProcessId());
  } else {
    g_temp_log[0] = 0;
  }
  return true;
}

static bool file_read_at(HANDLE f, LONG offset, void *out, DWORD length) {
  DWORD got = 0;
  return SetFilePointer(f, offset, NULL, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
    ReadFile(f, out, length, &got, NULL) && got == length;
}

static bool same_file(HANDLE modfile) {
  HANDLE self = CreateFileW(g_selfpath, FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, 0, NULL);
  if (self == INVALID_HANDLE_VALUE) return false;
  BY_HANDLE_FILE_INFORMATION a, b;
  bool same = GetFileInformationByHandle(self, &a) && GetFileInformationByHandle(modfile, &b)
    && a.dwVolumeSerialNumber == b.dwVolumeSerialNumber
    && a.nFileIndexHigh == b.nFileIndexHigh
    && a.nFileIndexLow == b.nFileIndexLow;
  CloseHandle(self);
  return same;
}

static bool plausible_mod(HANDLE f) {
  IMAGE_DOS_HEADER dos;
  IMAGE_NT_HEADERS64 nt;
  return file_read_at(f, 0, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
    dos.e_lfanew >= (LONG)sizeof(dos) && dos.e_lfanew <= 0x10000 &&
    file_read_at(f, dos.e_lfanew, &nt, sizeof(nt)) &&
    nt.Signature == IMAGE_NT_SIGNATURE && nt.FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
    (nt.FileHeader.Characteristics & IMAGE_FILE_DLL) &&
    nt.OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
    nt.OptionalHeader.SizeOfImage > 0xeca368;
}

static DWORD WINAPI show_warning(LPVOID param) {
  (void)param;
  HMODULE u32 = GetModuleHandleW(L"user32.dll");
  if (!u32) u32 = LoadLibraryW(L"user32.dll");
  if (u32) {
    PFN_MessageBoxW mb = (PFN_MessageBoxW)GetProcAddress(u32, "MessageBoxW");
    if (mb) {
      mb(NULL, g_warn_msg, L"BF1BOT", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
    } else {
      plog("warning dialog unavailable: MessageBoxW missing (win32=%lu)", GetLastError());
    }
  } else {
    plog("warning dialog unavailable: user32.dll load failed (win32=%lu)", GetLastError());
  }
  return 0;
}

static void warn_user(const WCHAR *message) {
  size_t cap = sizeof(g_warn_msg) / sizeof(g_warn_msg[0]);
  wcsncpy(g_warn_msg, message, cap - 1);
  g_warn_msg[cap - 1] = 0;

  HANDLE t = CreateThread(NULL, 0, show_warning, NULL, 0, NULL);
  if (t) {
    CloseHandle(t);
  } else {
    plog("warning dialog unavailable (win32=%lu)", GetLastError());
  }
}

static void init_mod(void) {
  if (InterlockedCompareExchange(&g_mod_started, 1, 0)) return;
  if (!init_paths()) {
    OutputDebugStringW(L"BF1BOT: proxy path unavailable; System32 passthrough");
    return;
  }
  plog("=== dinput8 proxy attach revision=%s version=%s commit=%s ===",
       PATCH_STRING(BF1BOT_PATCH_REV), BF1BOT_PRODUCT_VERSION, BF1BOT_GIT_COMMIT);

  HMODULE pinned = NULL;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          (const WCHAR *)g_self, &pinned)) {
    plog("cannot pin proxy; System32 passthrough (win32=%lu)", GetLastError());
    return;
  }

  HANDLE f = CreateFileW(g_modpath, GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) {
    DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
      plog("bf1bot.dll missing beside dinput8.dll; System32 passthrough (win32=%lu)", err);
      warn_user(L"未找到原版 bf1bot.dll。请先将原版约 7.5 MB 的 dinput8.dll 改名为 bf1bot.dll 后再启动。\n本次已使用系统 DirectInput。");
    } else {
      plog("bf1bot.dll cannot be opened; System32 passthrough (win32=%lu)", err);
      warn_user(L"无法读取游戏目录中的 bf1bot.dll。请检查文件权限或安全软件拦截。\n本次已使用系统 DirectInput。");
    }
    return;
  }

  bool same = same_file(f);
  bool plausible = !same && plausible_mod(f);
  CloseHandle(f);

  if (!plausible) {
    plog("bf1bot.dll rejected before loading: %s; System32 passthrough",
         same ? "same file as dinput8.dll (self-reference)"
              : "not a BF1BOT x64 image (possible renamed proxy)");
    warn_user(L"bf1bot.dll 不是原版模组，可能误放了补丁代理。请用原版约 7.5 MB 的 DLL 替换 bf1bot.dll。\n本次已使用系统 DirectInput。");
    return;
  }

  HMODULE m = LoadLibraryW(g_modpath);
  DWORD err = m ? 0 : GetLastError();
  plog("LoadLibraryW(adjacent bf1bot.dll) -> %p win32=%lu", (void *)m, err);
  if (!m || m == g_self) {
    plog("offline mod unavailable; System32 passthrough");
    if (!m) {
      WCHAR message[256];
      swprintf(message, sizeof(message) / sizeof(*message),
               L"原版 bf1bot.dll 加载失败（Windows 错误 %lu）。\n"
               L"请核对游戏目录中的 bf1bot.dll 是否来自完整的 BF1BOT v0.3 原版包，并检查依赖文件是否齐全。\n"
               L"本次已使用系统 DirectInput。", err);
      warn_user(message);
    }
    return;
  }

  spot_game = (Addr)GetModuleHandleW(NULL);
  do_patch_work(m);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
  (void)reserved;
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(hinst);
    g_self = (HMODULE)hinst;
    init_mod();
  } else if (reason==DLL_PROCESS_DETACH && end_period) end_period(1);
  return TRUE;
}

static BOOL CALLBACK init_real(PINIT_ONCE once, PVOID arg, PVOID *context) {
  (void)once; (void)arg; (void)context;
  WCHAR path[MAX_PATH];
  UINT n = GetSystemDirectoryW(path, MAX_PATH);
  if (!n || n + sizeof(L"\\dinput8.dll") / sizeof(WCHAR) > MAX_PATH) return FALSE;
  if (path[n - 1] == L'\\') --n;
  wcscpy(path + n, L"\\dinput8.dll");
  g_real = LoadLibraryW(path);
  if (g_real == g_self) g_real = NULL;
  return g_real != NULL;
}

static HMODULE real_dinput8(void) {
  return InitOnceExecuteOnce(&g_real_once, init_real, NULL, NULL) ? g_real : NULL;
}

extern HRESULT WINAPI DirectInput8Create(HINSTANCE hinst, DWORD dwVersion, const IID *riidltf, LPVOID *ppvOut, LPUNKNOWN punkOuter);
extern void *WINAPI GetdfDIJoystick(void);
extern HRESULT WINAPI DllCanUnloadNow(void);
extern HRESULT WINAPI DllGetClassObject(const IID *rclsid, const IID *riid, LPVOID *ppv);
extern HRESULT WINAPI DllRegisterServer(void);
extern HRESULT WINAPI DllUnregisterServer(void);

HRESULT WINAPI DirectInput8Create(HINSTANCE hinst, DWORD dwVersion, const IID *riidltf, LPVOID *ppvOut, LPUNKNOWN punkOuter) {
  HMODULE r = real_dinput8();
  if (!r) return E_FAIL;
  PFN_DirectInput8Create f = (PFN_DirectInput8Create)(void (*)(void))GetProcAddress(r, "DirectInput8Create");
  if (!f) return E_FAIL;
  return f(hinst, dwVersion, riidltf, ppvOut, punkOuter);
}
void *WINAPI GetdfDIJoystick(void) {
  HMODULE r = real_dinput8();
  if (!r) return NULL;
  PFN_GetdfDIJoystick f = (PFN_GetdfDIJoystick)(void (*)(void))GetProcAddress(r, "GetdfDIJoystick");
  return f ? f() : NULL;
}
HRESULT WINAPI DllCanUnloadNow(void) {
  HMODULE r = real_dinput8();
  if (!r) return S_FALSE;
  PFN_DllCanUnloadNow f = (PFN_DllCanUnloadNow)GetProcAddress(r, "DllCanUnloadNow");
  return f ? f() : S_FALSE;
}
HRESULT WINAPI DllGetClassObject(const IID *rclsid, const IID *riid, LPVOID *ppv) {
  HMODULE r = real_dinput8();
  if (!r) return E_FAIL;
  PFN_DllGetClassObject f = (PFN_DllGetClassObject)GetProcAddress(r, "DllGetClassObject");
  return f ? f(rclsid, riid, ppv) : E_FAIL;
}
HRESULT WINAPI DllRegisterServer(void) {
  HMODULE r = real_dinput8();
  if (!r) return E_FAIL;
  PFN_DllRegisterServer f = (PFN_DllRegisterServer)GetProcAddress(r, "DllRegisterServer");
  return f ? f() : E_FAIL;
}
HRESULT WINAPI DllUnregisterServer(void) {
  HMODULE r = real_dinput8();
  if (!r) return E_FAIL;
  PFN_DllUnregisterServer f = (PFN_DllUnregisterServer)GetProcAddress(r, "DllUnregisterServer");
  return f ? f() : E_FAIL;
}
