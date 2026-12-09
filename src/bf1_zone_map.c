#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "bf1_zone_map.h"
#include "bf1_hal.h"
#include "hpa_nav_core.h"

#pragma pack(push, 1)
typedef struct {
  char     magic[8];        /* "BF1IO01\0" */
  uint32_t version;         /* 1 */
  uint32_t width;
  uint32_t height;
  uint32_t layers;          /* 6 */
  uint64_t map_hash;
  uint32_t portal_version;
  uint32_t rle_bytes;
} Bf1ZoneFileHeader;
#pragma pack(pop)

typedef struct {
  Bf1Addr  grid_ptr;
  uint32_t serial;
} Bf1ZoneBuildJob;

static bool          g_zone_disk_cache = true;
static SRWLOCK       g_zone_lock       = SRWLOCK_INIT;
static Bf1Addr       g_zone_grid_ptr   = 0;
static uint32_t      g_zone_serial     = 0;
static uint32_t      g_zone_portal_ver = 0;
static Bf1NavGridView g_zone_gv;
static uint8_t      *g_zone_data       = NULL;
static int32_t       g_zone_total      = 0;
static Bf1ZoneStats  g_zone_stats;
static volatile LONG g_zone_build_busy = 0;

/* ================= RLE Persistent Disk I/O (.bf1io) ================= */

bool bf1_zone_save_rle_file(const wchar_t *path, const uint8_t *zones, int32_t total_nodes,
                            uint32_t width, uint32_t height, uint64_t map_hash,
                            uint32_t portal_version) {
  if (!path || !zones || total_nodes <= 0) return false;
  uint8_t *rle = (uint8_t *)malloc((size_t)total_nodes * 2u);
  if (!rle) return false;

  size_t out_n = 0;
  int32_t i = 0;
  while (i < total_nodes) {
    uint8_t val = zones[i];
    uint32_t run = 1u;
    while (i + (int32_t)run < total_nodes && zones[i + (int32_t)run] == val && run < 256u) {
      ++run;
    }
    rle[out_n++] = (uint8_t)(run - 1u);
    rle[out_n++] = val;
    i += (int32_t)run;
  }

  wchar_t tmp_path[4096];
  _snwprintf(tmp_path, 4096, L"%ls.tmp", path);
  tmp_path[4095] = 0;

  HANDLE f = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) {
    free(rle);
    return false;
  }

  Bf1ZoneFileHeader hdr;
  memset(&hdr, 0, sizeof(hdr));
  memcpy(hdr.magic, "BF1IO01", 8);
  hdr.version        = 1u;
  hdr.width          = width;
  hdr.height         = height;
  hdr.layers         = HPA_LAYERS;
  hdr.map_hash       = map_hash;
  hdr.portal_version = portal_version;
  hdr.rle_bytes      = (uint32_t)out_n;

  DWORD written = 0;
  bool ok = WriteFile(f, &hdr, (DWORD)sizeof(hdr), &written, NULL) && written == sizeof(hdr) &&
            WriteFile(f, rle, (DWORD)out_n, &written, NULL) && written == (DWORD)out_n;
  CloseHandle(f);
  free(rle);

  if (ok) MoveFileExW(tmp_path, path, MOVEFILE_REPLACE_EXISTING);
  else    DeleteFileW(tmp_path);
  return ok;
}

bool bf1_zone_load_rle_file(const wchar_t *path, uint8_t *out_zones, int32_t total_nodes,
                            uint32_t width, uint32_t height, uint64_t expected_map_hash,
                            uint32_t expected_portal_version) {
  if (!path || !out_zones || total_nodes <= 0) return false;
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) return false;

  Bf1ZoneFileHeader hdr;
  DWORD got = 0;
  bool hdr_ok = ReadFile(f, &hdr, (DWORD)sizeof(hdr), &got, NULL) && got == sizeof(hdr) &&
                memcmp(hdr.magic, "BF1IO01", 8) == 0 && hdr.version == 1u &&
                hdr.width == width && hdr.height == height && hdr.layers == HPA_LAYERS &&
                hdr.map_hash == expected_map_hash &&
                hdr.portal_version == expected_portal_version &&
                hdr.rle_bytes > 0 && (hdr.rle_bytes & 1u) == 0 &&
                hdr.rle_bytes <= (uint32_t)total_nodes * 2u;
  if (!hdr_ok) {
    CloseHandle(f);
    return false;
  }

  uint8_t *rle = (uint8_t *)malloc(hdr.rle_bytes);
  if (!rle) {
    CloseHandle(f);
    return false;
  }
  bool read_ok = ReadFile(f, rle, hdr.rle_bytes, &got, NULL) && got == hdr.rle_bytes;
  CloseHandle(f);
  if (!read_ok) {
    free(rle);
    return false;
  }

  int32_t pos = 0;
  for (uint32_t i = 0; i < hdr.rle_bytes; i += 2u) {
    int32_t run = (int32_t)rle[i] + 1;
    uint8_t val = rle[i + 1u];
    if (pos + run > total_nodes) {
      free(rle);
      return false;
    }
    memset(out_zones + pos, val, (size_t)run);
    pos += run;
  }
  free(rle);
  return pos == total_nodes;
}

static bool build_zone_cache_path(uint64_t map_hash, wchar_t *out, size_t cap) {
  const wchar_t *data_dir = bf1_hal_data_dir();
  if (!data_dir || !data_dir[0] || !map_hash) return false;
  wchar_t zdir[4096];
  _snwprintf(zdir, 4096, L"%lszonecache\\", data_dir);
  zdir[4095] = 0;
  CreateDirectoryW(data_dir, NULL);
  CreateDirectoryW(zdir, NULL);
  _snwprintf(out, cap, L"%lszones_%08llx.bf1io", zdir, (unsigned long long)(map_hash & 0xffffffffULL));
  out[cap - 1] = 0;
  return true;
}

/* ================= 2.5D Indoor/Outdoor Classification Algorithm ================= */

static inline int popcount8(uint8_t m) {
  int c = 0;
  while (m) { c += (m & 1); m >>= 1; }
  return c;
}

static void tally_stats(const uint8_t *zones, int32_t total, bool from_disk, Bf1ZoneStats *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  for (int32_t i = 0; i < total; ++i) {
    uint8_t k = zones[i] & BF1_ZONE_KIND_MASK;
    if (k == BF1_ZONE_OUTDOOR) { out->outdoor_nodes++; out->total_walkable++; }
    else if (k == BF1_ZONE_INDOOR)  { out->indoor_nodes++;  out->total_walkable++; }
    else if (k == BF1_ZONE_DOORWAY) { out->doorway_nodes++; out->total_walkable++; }
    else if (k == BF1_ZONE_ROOF)    { out->roof_nodes++;    out->total_walkable++; }
  }
  out->ready = true;
  out->loaded_from_disk = from_disk;
}

bool bf1_zone_build_from_grid(const Bf1NavGridView *gv, const Bf1PortalTable *portals,
                              uint8_t *out_zones, Bf1ZoneStats *out_stats) {
  if (!gv || !out_zones || !gv->node_y || !gv->node_flags || !gv->walk_edge_mask) return false;
  int32_t W = gv->width, H = gv->height;
  int32_t total = W * H * HPA_LAYERS;
  if (W <= 0 || H <= 0 || total <= 0) return false;

  memset(out_zones, 0, (size_t)total);

  /* Pass 1: Multi-layer ceiling/roof detection + wall-adjacency (narrow) flag */
  for (int32_t cell = 0; cell < W * H; ++cell) {
    int32_t base = cell * HPA_LAYERS;
    float max_y = -1e30f;
    int32_t top_nid = -1;
    int32_t walkable_layers = 0;

    for (int32_t l = 0; l < HPA_LAYERS; ++l) {
      int32_t nid = base + l;
      if ((gv->node_flags[nid] & 1u) == 0) continue;
      walkable_layers++;
      if (gv->node_y[nid] > max_y) {
        max_y = gv->node_y[nid];
        top_nid = nid;
      }
    }
    if (walkable_layers == 0) continue;

    for (int32_t l = 0; l < HPA_LAYERS; ++l) {
      int32_t nid = base + l;
      if ((gv->node_flags[nid] & 1u) == 0) continue;

      uint8_t flags = 0u;
      if (popcount8(gv->walk_edge_mask[nid]) <= 5) {
        flags |= BF1_ZONE_FLAG_NARROW;
      }

      /* Any walkable layer >= 2.0m overhead -> guaranteed under roof / indoor */
      bool has_ceiling = false;
      if (walkable_layers >= 2 && nid != top_nid && (max_y - gv->node_y[nid]) >= 2.0f) {
        has_ceiling = true;
        flags |= BF1_ZONE_FLAG_HAS_CEILING;
      }

      uint8_t kind = has_ceiling ? BF1_ZONE_INDOOR : BF1_ZONE_OUTDOOR;
      if (!has_ceiling && walkable_layers >= 2 && nid == top_nid) {
        /* Check if there's an actual indoor floor >= 2.0m directly below this top layer */
        for (int32_t l2 = 0; l2 < HPA_LAYERS; ++l2) {
          int32_t below = base + l2;
          if (below == nid || (gv->node_flags[below] & 1u) == 0) continue;
          if ((max_y - gv->node_y[below]) >= 2.0f) {
            kind = BF1_ZONE_ROOF;
            break;
          }
        }
      }
      out_zones[nid] = kind | flags;
    }
  }

  /* Pass 2: Seeded indoor flood-fill from user-marked F7/F8 custom portals (in_node seeds).
   * Stops at out_node barriers and wide open outdoor terrain (8-dir open for 2 rings). */
  if (portals && portals->count > 0) {
    int32_t *queue = (int32_t *)malloc((size_t)total * sizeof(int32_t));
    uint8_t *is_barrier = (uint8_t *)calloc((size_t)total, 1);
    if (queue && is_barrier) {
      int32_t qh = 0, qt = 0;
      for (uint32_t pi = 0; pi < portals->count; ++pi) {
        const Bf1PortalLink *p = &portals->links[pi];
        if (p->out_node >= 0 && p->out_node < total) {
          is_barrier[p->out_node] = 1u;
          out_zones[p->out_node] = (uint8_t)((out_zones[p->out_node] & ~BF1_ZONE_KIND_MASK) |
                                             BF1_ZONE_DOORWAY | BF1_ZONE_FLAG_CUSTOM_PORTAL);
        }
        if (p->in_node >= 0 && p->in_node < total && (gv->node_flags[p->in_node] & 1u)) {
          out_zones[p->in_node] = (uint8_t)((out_zones[p->in_node] & ~BF1_ZONE_KIND_MASK) |
                                            BF1_ZONE_INDOOR | BF1_ZONE_FLAG_CUSTOM_PORTAL);
          queue[qt++] = p->in_node;
        }
      }

      /* Bounded BFS up to 16 cells from each custom indoor seed */
      uint8_t *vis = (uint8_t *)calloc((size_t)total, 1);
      if (vis) {
        for (int32_t i = 0; i < qt; ++i) vis[queue[i]] = 1u;
        while (qh < qt) {
          int32_t u = queue[qh++];
          if (vis[u] >= 16u) continue;
          uint8_t wm = gv->walk_edge_mask[u];
          int32_t uc = u / HPA_LAYERS;
          int32_t ux = uc % W, uz = uc / W;
          float uy = gv->node_y[u];

          for (int d = 0; d < 8; ++d) {
            if ((wm & (1u << d)) == 0) continue;
            int32_t nx = ux + HPA_DX[d], nz = uz + HPA_DZ[d];
            if (nx < 0 || nx >= W || nz < 0 || nz >= H) continue;
            int32_t nbase = (nz * W + nx) * HPA_LAYERS;
            for (int32_t l = 0; l < HPA_LAYERS; ++l) {
              int32_t v = nbase + l;
              if (vis[v] || is_barrier[v] || (gv->node_flags[v] & 1u) == 0) continue;
              if (fabsf(gv->node_y[v] - uy) >= 1.65f) continue;

              /* Stop flood-fill if we spill into wide open outdoor ground (full 8-dir & no ceiling) */
              bool wide_open = (popcount8(gv->walk_edge_mask[v]) == 8) &&
                               ((out_zones[v] & BF1_ZONE_FLAG_HAS_CEILING) == 0);
              if (wide_open && vis[u] > 4u) continue;

              vis[v] = (uint8_t)(vis[u] + 1u);
              uint8_t keep_flags = out_zones[v] & (uint8_t)(~BF1_ZONE_KIND_MASK);
              out_zones[v] = (uint8_t)(BF1_ZONE_INDOOR | keep_flags);
              if (qt < total) queue[qt++] = v;
            }
          }
        }
        free(vis);
      }
    }
    free(is_barrier);
    free(queue);
  }

  /* Pass 3: Detect doorway/threshold nodes (walkable OUTDOOR/INDOOR nodes bridging INDOOR <-> OUTDOOR) */
  for (int32_t u = 0; u < total; ++u) {
    uint8_t kind = out_zones[u] & BF1_ZONE_KIND_MASK;
    if (kind != BF1_ZONE_INDOOR && kind != BF1_ZONE_OUTDOOR) continue;

    uint8_t wm = gv->walk_edge_mask[u];
    int32_t uc = u / HPA_LAYERS;
    int32_t ux = uc % W, uz = uc / W;
    float uy = gv->node_y[u];
    bool touches_opposite = false;

    for (int d = 0; d < 8 && !touches_opposite; d += 2) {
      if ((wm & (1u << d)) == 0) continue;
      int32_t nx = ux + HPA_DX[d], nz = uz + HPA_DZ[d];
      if (nx < 0 || nx >= W || nz < 0 || nz >= H) continue;
      int32_t nbase = (nz * W + nx) * HPA_LAYERS;
      for (int32_t l = 0; l < HPA_LAYERS; ++l) {
        int32_t v = nbase + l;
        if ((gv->node_flags[v] & 1u) == 0 || fabsf(gv->node_y[v] - uy) >= 1.65f) continue;
        uint8_t vk = out_zones[v] & BF1_ZONE_KIND_MASK;
        if ((kind == BF1_ZONE_INDOOR && vk == BF1_ZONE_OUTDOOR) ||
            (kind == BF1_ZONE_OUTDOOR && vk == BF1_ZONE_INDOOR)) {
          touches_opposite = true;
          break;
        }
      }
    }
    if (touches_opposite && kind == BF1_ZONE_OUTDOOR) {
      uint8_t keep_flags = out_zones[u] & (uint8_t)(~BF1_ZONE_KIND_MASK);
      out_zones[u] = (uint8_t)(BF1_ZONE_DOORWAY | keep_flags);
    }
  }

  tally_stats(out_zones, total, false, out_stats);
  return true;
}

/* ================= Async Background Builder & Runtime Queries ================= */

static DWORD WINAPI zone_build_worker(LPVOID arg) {
  Bf1ZoneBuildJob job = *(Bf1ZoneBuildJob *)arg;
  HeapFree(GetProcessHeap(), 0, arg);
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

  Bf1NavGridView gv;
  if (!bf1_hal_read_navgrid(job.grid_ptr, &gv) || !gv.node_y || !gv.node_flags ||
      !gv.walk_edge_mask || gv.serial != job.serial) {
    InterlockedExchange(&g_zone_build_busy, 0);
    return 0;
  }
  int32_t total = gv.width * gv.height * HPA_LAYERS;
  if (total <= 0 || total > 16777216) {
    InterlockedExchange(&g_zone_build_busy, 0);
    return 0;
  }

  bf1_portals_sync_grid(&gv);
  Bf1PortalTable portals;
  bf1_portals_get_snapshot(&portals);
  uint64_t map_hash = bf1_nav_compute_map_hash(&gv);

  uint8_t *zones = (uint8_t *)malloc((size_t)total);
  Bf1ZoneStats st;
  memset(&st, 0, sizeof(st));
  bool ok = false;

  wchar_t disk_path[4096];
  bool has_disk = g_zone_disk_cache && build_zone_cache_path(map_hash, disk_path, 4096);

  if (zones && has_disk &&
      bf1_zone_load_rle_file(disk_path, zones, total, (uint32_t)gv.width, (uint32_t)gv.height,
                             map_hash, portals.version)) {
    tally_stats(zones, total, true, &st);
    ok = true;
  }

  if (!ok && zones) {
    if (bf1_zone_build_from_grid(&gv, &portals, zones, &st)) {
      ok = true;
      if (has_disk) {
        bf1_zone_save_rle_file(disk_path, zones, total, (uint32_t)gv.width, (uint32_t)gv.height,
                               map_hash, portals.version);
      }
    }
  }

  if (ok) {
    AcquireSRWLockExclusive(&g_zone_lock);
    free(g_zone_data);
    g_zone_data       = zones;
    g_zone_total      = total;
    g_zone_gv         = gv;
    g_zone_grid_ptr   = job.grid_ptr;
    g_zone_serial     = job.serial;
    g_zone_portal_ver = portals.version;
    g_zone_stats      = st;
    zones = NULL;
    ReleaseSRWLockExclusive(&g_zone_lock);
  }
  free(zones);
  InterlockedExchange(&g_zone_build_busy, 0);
  return 0;
}

void bf1_zone_init(const Bf1ProBotConfig *cfg) {
  g_zone_disk_cache = cfg ? cfg->flow_disk_cache : true;
}

void bf1_zone_invalidate(void) {
  AcquireSRWLockExclusive(&g_zone_lock);
  g_zone_portal_ver = ~(uint32_t)0;
  ReleaseSRWLockExclusive(&g_zone_lock);
}

void bf1_zone_shutdown(void) {
  AcquireSRWLockExclusive(&g_zone_lock);
  free(g_zone_data);
  g_zone_data     = NULL;
  g_zone_total    = 0;
  g_zone_grid_ptr = 0;
  g_zone_serial   = 0;
  memset(&g_zone_stats, 0, sizeof(g_zone_stats));
  ReleaseSRWLockExclusive(&g_zone_lock);
}

void bf1_zone_sync_grid_async(Bf1Addr grid_ptr, uint32_t serial) {
  if (!grid_ptr) return;
  uint32_t pver = bf1_portals_version();
  AcquireSRWLockShared(&g_zone_lock);
  bool up_to_date = (g_zone_data != NULL && g_zone_grid_ptr == grid_ptr &&
                     g_zone_serial == serial && g_zone_portal_ver == pver);
  ReleaseSRWLockShared(&g_zone_lock);
  if (up_to_date) return;

  if (InterlockedCompareExchange(&g_zone_build_busy, 1, 0) != 0) return;
  Bf1ZoneBuildJob *job = (Bf1ZoneBuildJob *)HeapAlloc(GetProcessHeap(), 0, sizeof(*job));
  if (!job) {
    InterlockedExchange(&g_zone_build_busy, 0);
    return;
  }
  job->grid_ptr = grid_ptr;
  job->serial   = serial;
  HANDLE h = CreateThread(NULL, 0, zone_build_worker, job, 0, NULL);
  if (h) CloseHandle(h);
  else {
    HeapFree(GetProcessHeap(), 0, job);
    InterlockedExchange(&g_zone_build_busy, 0);
  }
}

uint8_t bf1_zone_get_node_raw(int32_t node_id) {
  AcquireSRWLockShared(&g_zone_lock);
  uint8_t v = (g_zone_data && node_id >= 0 && node_id < g_zone_total) ? g_zone_data[node_id] : 0u;
  ReleaseSRWLockShared(&g_zone_lock);
  return v;
}

Bf1ZoneKind bf1_zone_query_world(float wx, float wy, float wz, uint8_t *out_flags) {
  AcquireSRWLockShared(&g_zone_lock);
  if (!g_zone_data) {
    ReleaseSRWLockShared(&g_zone_lock);
    if (out_flags) *out_flags = 0u;
    return BF1_ZONE_INVALID;
  }
  int32_t nid = bf1_portals_snap_node(&g_zone_gv, wx, wy, wz, 2);
  uint8_t raw = (nid >= 0 && nid < g_zone_total) ? g_zone_data[nid] : 0u;
  ReleaseSRWLockShared(&g_zone_lock);
  if (out_flags) *out_flags = (uint8_t)(raw & ~BF1_ZONE_KIND_MASK);
  return (Bf1ZoneKind)(raw & BF1_ZONE_KIND_MASK);
}

bool bf1_zone_is_indoors(float wx, float wy, float wz) {
  Bf1ZoneKind k = bf1_zone_query_world(wx, wy, wz, NULL);
  return k == BF1_ZONE_INDOOR;
}

bool bf1_zone_is_under_roof(float wx, float wy, float wz) {
  uint8_t flags = 0u;
  bf1_zone_query_world(wx, wy, wz, &flags);
  return (flags & BF1_ZONE_FLAG_HAS_CEILING) != 0u;
}

void bf1_zone_get_stats(Bf1ZoneStats *out) {
  if (!out) return;
  AcquireSRWLockShared(&g_zone_lock);
  *out = g_zone_stats;
  ReleaseSRWLockShared(&g_zone_lock);
}
