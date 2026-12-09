#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "bf1_nav_dump.h"
#include "bf1_hal.h"

#pragma pack(push, 1)
typedef struct {
  char     magic[8];  /* "BF1NDMP1" */
  uint32_t version;   /* 1 */
  float    origin_x;
  float    origin_z;
  float    cell_size;
  uint32_t width;
  uint32_t height;
  uint32_t layers;    /* 6 */
  uint32_t obj_count; /* up to 64 */
} Bf1NavDumpHeader;

typedef struct {
  float    x, y, z;
  uint32_t owner_team;
  uint32_t flags;
} Bf1NavDumpObj;
#pragma pack(pop)

static bool          g_dump_enabled   = false;
static volatile LONG g_dump_busy      = 0;
static Bf1Addr       g_dump_last_grid = 0;
static uint32_t      g_dump_last_gen  = 0;

static uint64_t nav_dump_hash(uint32_t w, uint32_t h, float ox, float oz, float cs) {
  uint32_t ix = 0, iz = 0, ic = 0;
  memcpy(&ix, &ox, 4);
  memcpy(&iz, &oz, 4);
  memcpy(&ic, &cs, 4);
  uint64_t k = ((uint64_t)w << 32) | h;
  k ^= ((uint64_t)ix << 17) ^ ((uint64_t)iz << 3) ^ ic;
  k *= UINT64_C(0xbf58476d1ce4e5b9);
  return k ^ (k >> 31);
}

static bool nav_write_all(HANDLE f, const void *buf, size_t bytes) {
  const uint8_t *p = (const uint8_t *)buf;
  while (bytes) {
    DWORD chunk = bytes > (1u << 22) ? (1u << 22) : (DWORD)bytes;
    DWORD written = 0;
    if (!WriteFile(f, p, chunk, &written, NULL) || written != chunk) return false;
    p += chunk;
    bytes -= chunk;
  }
  return true;
}

static bool nav_dump_array(HANDLE f, Bf1Addr src, size_t bytes) {
  const size_t block = 1u << 18; /* 256 KB scratch */
  uint8_t *tmp = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, block);
  if (!tmp) return false;
  bool ok = true;
  for (size_t off = 0; off < bytes; off += block) {
    size_t n = bytes - off;
    if (n > block) n = block;
    if (src) {
      if (!bf1_hal_read_mem(src + off, tmp, n)) { ok = false; break; }
    } else {
      memset(tmp, 0, n);
    }
    if (!nav_write_all(f, tmp, n)) { ok = false; break; }
  }
  HeapFree(GetProcessHeap(), 0, tmp);
  return ok;
}

static DWORD WINAPI nav_dump_worker(LPVOID arg) {
  Bf1Addr grid = (Bf1Addr)(uintptr_t)arg;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

  do {
    Bf1NavGridView gv;
    if (!bf1_hal_read_navgrid(grid, &gv)) break;
    if (!isfinite(gv.origin_x) || !isfinite(gv.origin_z) || !isfinite(gv.cell_size) ||
        gv.cell_size <= 0.01f || gv.cell_size > 50.0f) {
      break;
    }
    uint32_t w = (uint32_t)gv.width;
    uint32_t h = (uint32_t)gv.height;
    if (!w || !h || w > 4096u || h > 4096u || (uint64_t)w * (uint64_t)h > 4194304ULL) break;
    if (!gv.node_y || !gv.node_flags) break;

    const wchar_t *data_dir = bf1_hal_data_dir();
    if (!data_dir || !data_dir[0]) break;

    wchar_t dump_dir[4096];
    _snwprintf(dump_dir, 4096, L"%lsnavdumps\\", data_dir);
    dump_dir[4095] = 0;
    CreateDirectoryW(data_dir, NULL);
    CreateDirectoryW(dump_dir, NULL);

    uint64_t key = nav_dump_hash(w, h, gv.origin_x, gv.origin_z, gv.cell_size);
    wchar_t final_path[4096], tmp_path[4096];
    _snwprintf(final_path, 4096, L"%lsnavdump_%ux%u_%08llx.bin",
               dump_dir, w, h, (unsigned long long)(key & 0xffffffffULL));
    final_path[4095] = 0;
    if (GetFileAttributesW(final_path) != INVALID_FILE_ATTRIBUTES) break;

    _snwprintf(tmp_path, 4096, L"%ls.tmp", final_path);
    tmp_path[4095] = 0;

    Bf1ObjectiveView obj_views[BF1_MAX_OBJECTIVES];
    Bf1NavDumpObj objs[BF1_MAX_OBJECTIVES];
    uint32_t obj_n = bf1_hal_read_objectives(obj_views, BF1_MAX_OBJECTIVES);
    for (uint32_t i = 0; i < obj_n; ++i) {
      objs[i].x          = obj_views[i].pos.x;
      objs[i].y          = obj_views[i].pos.y;
      objs[i].z          = obj_views[i].pos.z;
      objs[i].owner_team = obj_views[i].owner_team;
      objs[i].flags      = obj_views[i].state_flags;
    }

    HANDLE f = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) break;

    Bf1NavDumpHeader hdr;
    memcpy(hdr.magic, "BF1NDMP1", 8);
    hdr.version   = 1u;
    hdr.origin_x  = gv.origin_x;
    hdr.origin_z  = gv.origin_z;
    hdr.cell_size = gv.cell_size;
    hdr.width     = w;
    hdr.height    = h;
    hdr.layers    = 6u;
    hdr.obj_count = obj_n;

    size_t nodes = (size_t)w * (size_t)h * 6u;
    bool ok = nav_write_all(f, &hdr, sizeof(hdr)) &&
              (!obj_n || nav_write_all(f, objs, (size_t)obj_n * sizeof(objs[0]))) &&
              nav_dump_array(f, (Bf1Addr)gv.node_y,         nodes * sizeof(float)) &&
              nav_dump_array(f, (Bf1Addr)gv.node_flags,     nodes) &&
              nav_dump_array(f, (Bf1Addr)gv.walk_edge_mask, nodes) &&
              nav_dump_array(f, (Bf1Addr)gv.climb_mask,     nodes);
    CloseHandle(f);

    if (ok) {
      MoveFileExW(tmp_path, final_path, MOVEFILE_REPLACE_EXISTING);
    } else {
      DeleteFileW(tmp_path);
    }
  } while (0);

  InterlockedExchange(&g_dump_busy, 0);
  return 0;
}

void bf1_nav_dump_init(const Bf1ProBotConfig *cfg) {
  g_dump_enabled = cfg ? cfg->dump_navgrid : false;
  g_dump_last_grid = 0;
  g_dump_last_gen = 0;
}

void bf1_nav_dump_maybe_capture(Bf1Addr query_ptr) {
  if (!g_dump_enabled || !query_ptr || !bf1_hal_is_ready()) return;
  Bf1Addr grid = bf1_hal_read_ptr(query_ptr);
  if (!grid) return;
  uint32_t gen = bf1_hal_generation();
  if (grid == g_dump_last_grid && gen == g_dump_last_gen) return;
  if (InterlockedCompareExchange(&g_dump_busy, 1, 0) != 0) return;

  g_dump_last_grid = grid;
  g_dump_last_gen  = gen;
  HANDLE h = CreateThread(NULL, 0, nav_dump_worker, (LPVOID)(uintptr_t)grid, 0, NULL);
  if (h) CloseHandle(h);
  else   InterlockedExchange(&g_dump_busy, 0);
}
