/* One-shot background NavGrid dumper for offline tactical map visualization.
   Captures decrypted in-memory NavGrid* from bot_path_start (0x110e0) once per map,
   writes <game_dir>\navdump_<W>x<H>_<hash>.bin off the simulation thread. */

#pragma pack(push, 1)
typedef struct {
  char magic[8];      /* "BF1NDMP1" */
  uint32_t version;   /* 1 */
  float origin_x;
  float origin_z;
  float cell_size;
  uint32_t width;
  uint32_t height;
  uint32_t layers;    /* 6 */
  uint32_t obj_count; /* up to 64 */
} NavDumpHeader;

typedef struct {
  float x, y, z;
  uint32_t owner_team;
  uint32_t flags;
} NavDumpObj;
#pragma pack(pop)

static bool nav_dump_enabled = true;
static volatile LONG nav_dump_busy;
static Addr nav_dump_last_grid;
static unsigned nav_dump_last_gen;

typedef struct {
  Addr grid;
  Addr mod;
} NavDumpJob;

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
  const BYTE *p = (const BYTE *)buf;
  while (bytes) {
    DWORD chunk = bytes > (1u << 22) ? (1u << 22) : (DWORD)bytes;
    DWORD written = 0;
    if (!WriteFile(f, p, chunk, &written, NULL) || written != chunk) return false;
    p += chunk;
    bytes -= chunk;
  }
  return true;
}

static bool nav_dump_array(HANDLE f, Addr src, size_t bytes) {
  const size_t block = 1u << 18; /* 256 KB scratch */
  BYTE *tmp = (BYTE *)HeapAlloc(GetProcessHeap(), 0, block);
  if (!tmp) return false;
  bool ok = true;
  for (size_t off = 0; off < bytes; off += block) {
    size_t n = bytes - off;
    if (n > block) n = block;
    if (src) {
      if (!spot_read(src + off, tmp, n)) { ok = false; break; }
    } else {
      memset(tmp, 0, n);
    }
    if (!nav_write_all(f, tmp, n)) { ok = false; break; }
  }
  HeapFree(GetProcessHeap(), 0, tmp);
  return ok;
}

static DWORD WINAPI nav_dump_worker(LPVOID arg) {
  NavDumpJob job = *(NavDumpJob *)arg;
  HeapFree(GetProcessHeap(), 0, arg);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

  do {
    float ox = 0, oz = 0, cs = 0;
    uint32_t w = 0, h = 0;
    if (!spot_read(job.grid + 0x20, &ox, 4) || !spot_read(job.grid + 0x24, &oz, 4) ||
        !spot_read(job.grid + 0x28, &cs, 4) || !spot_read(job.grid + 0x2c, &w, 4) ||
        !spot_read(job.grid + 0x30, &h, 4))
      break;
    if (!isfinite(ox) || !isfinite(oz) || !isfinite(cs) || cs <= 0.01f || cs > 50.0f) break;
    if (!w || !h || w > 4096 || h > 4096 || (uint64_t)w * (uint64_t)h > 4194304ULL) break;

    Addr p_y = spot_ptr(job.grid + 0x38);
    Addr p_flags = spot_ptr(job.grid + 0x40);
    Addr p_walk = spot_ptr(job.grid + 0x48);
    Addr p_climb = spot_ptr(job.grid + 0x50);
    if (!p_y || !p_flags) break;

    uint64_t key = nav_dump_hash(w, h, ox, oz, cs);
    WCHAR dir[PATH_CAP];
    size_t dlen = wcslen(g_selfpath);
    while (dlen && g_selfpath[dlen - 1] != L'\\' && g_selfpath[dlen - 1] != L'/') --dlen;
    if (!dlen || dlen + 64 >= PATH_CAP) break;
    memcpy(dir, g_selfpath, dlen * sizeof(WCHAR));
    dir[dlen] = 0;

    WCHAR final_path[PATH_CAP], tmp_path[PATH_CAP];
    _snwprintf(final_path, PATH_CAP, L"%lsnavdump_%ux%u_%08llx.bin",
               dir, w, h, (unsigned long long)(key & 0xffffffffULL));
    final_path[PATH_CAP - 1] = 0;
    if (GetFileAttributesW(final_path) != INVALID_FILE_ATTRIBUTES) {
      plog("nav_dump exists=%ux%u key=%08llx", w, h, (unsigned long long)(key & 0xffffffffULL));
      break;
    }
    _snwprintf(tmp_path, PATH_CAP, L"%ls.tmp", final_path);
    tmp_path[PATH_CAP - 1] = 0;

    /* Snapshot objectives */
    NavDumpObj objs[64];
    uint32_t obj_n = 0;
    unsigned goals = spot_int(job.mod + 0x7f3898);
    if (goals > 64) goals = 64;
    for (unsigned i = 0; i < goals; ++i) {
      Addr row = job.mod + 0x3145a0 + 56 * i;
      Addr ent = spot_ptr(row);
      SpotVec c;
      if (!ent || !spot_read(row + 8, &c, sizeof c) || !isfinite(c.x) || !isfinite(c.z)) continue;
      BYTE fl = 0;
      spot_read(ent + 0x2fc, &fl, 1);
      objs[obj_n++] = (NavDumpObj){
        .x = c.x, .y = c.y, .z = c.z,
        .owner_team = spot_int(ent + 0x180),
        .flags = fl
      };
    }

    HANDLE f = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) break;

    NavDumpHeader hdr;
    memcpy(hdr.magic, "BF1NDMP1", 8);
    hdr.version = 1;
    hdr.origin_x = ox;
    hdr.origin_z = oz;
    hdr.cell_size = cs;
    hdr.width = w;
    hdr.height = h;
    hdr.layers = 6;
    hdr.obj_count = obj_n;

    size_t nodes = (size_t)w * (size_t)h * 6u;
    bool ok = nav_write_all(f, &hdr, sizeof hdr) &&
              (!obj_n || nav_write_all(f, objs, obj_n * sizeof objs[0])) &&
              nav_dump_array(f, p_y, nodes * sizeof(float)) &&
              nav_dump_array(f, p_flags, nodes) &&
              nav_dump_array(f, p_walk, nodes) &&
              nav_dump_array(f, p_climb, nodes);
    CloseHandle(f);
    if (ok) {
      MoveFileExW(tmp_path, final_path, MOVEFILE_REPLACE_EXISTING);
      plog("nav_dump saved=navdump_%ux%u_%08llx.bin origin=(%.1f,%.1f) cs=%.2f objs=%u bytes=%zu",
           w, h, (unsigned long long)(key & 0xffffffffULL), ox, oz, cs, obj_n,
           sizeof hdr + obj_n * sizeof objs[0] + nodes * 7u);
    } else {
      DeleteFileW(tmp_path);
      plog("nav_dump failed=%ux%u", w, h);
    }
  } while (0);

  InterlockedExchange(&nav_dump_busy, 0);
  return 0;
}

static void nav_dump_maybe_capture(Addr query, Addr mod) {
  if (!nav_dump_enabled || !query || !mod) return;
  Addr grid = spot_ptr(query);
  if (!grid) return;
  unsigned gen = __atomic_load_n((const unsigned *)(mod + MOD_GENERATION), __ATOMIC_RELAXED);
  if (grid == nav_dump_last_grid && gen == nav_dump_last_gen) return;
  if (InterlockedCompareExchange(&nav_dump_busy, 1, 0) != 0) return;
  nav_dump_last_grid = grid;
  nav_dump_last_gen = gen;

  NavDumpJob *job = (NavDumpJob *)HeapAlloc(GetProcessHeap(), 0, sizeof *job);
  if (!job) { InterlockedExchange(&nav_dump_busy, 0); return; }
  job->grid = grid;
  job->mod = mod;
  HANDLE h = CreateThread(NULL, 0, nav_dump_worker, job, 0, NULL);
  if (h) CloseHandle(h);
  else { HeapFree(GetProcessHeap(), 0, job); InterlockedExchange(&nav_dump_busy, 0); }
}
