/*
 * Standalone offline precomputation tool for BF1 Pro Bot.
 *
 * Reads a BF1NDMP1 navdump_*.bin (and optional portals_<hash>.csv) completely offline
 * and pre-generates:
 *   1. <out_data_dir>\zonecache\zones_<hash>.bf1io   (2.5D Indoor/Outdoor/Doorway/Roof map)
 *   2. <out_data_dir>\flowcache\ff_<hash>_<goal>.bf1ff (Pre-built objective Flow Fields)
 *
 * Usage:
 *   bf1_offline_precompute.exe <navdump.bin> <out_data_dir> [portals.csv]
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bf1_hal_types.h"
#include "bf1_portals.h"
#include "bf1_zone_map.h"
#include "bf1_flow_nav.h"
#include "hpa_nav_core.h"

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
} DumpHeader;

typedef struct {
  float    x, y, z;
  uint32_t owner_team;
  uint32_t flags;
} DumpObj;
#pragma pack(pop)

int wmain(int argc, wchar_t **argv) {
  if (argc < 3) {
    fwprintf(stderr, L"Usage: bf1_offline_precompute.exe <navdump.bin> <out_data_dir> [portals.csv]\n");
    return 1;
  }
  const wchar_t *dump_path   = argv[1];
  const wchar_t *out_dir     = argv[2];
  const wchar_t *portal_path = (argc >= 4) ? argv[3] : NULL;

  FILE *f = _wfopen(dump_path, L"rb");
  if (!f) {
    fwprintf(stderr, L"Failed to open %ls\n", dump_path);
    return 1;
  }

  DumpHeader hdr;
  if (fread(&hdr, sizeof(hdr), 1, f) != 1 || memcmp(hdr.magic, "BF1NDMP1", 8) != 0 ||
      hdr.layers != HPA_LAYERS || hdr.width == 0 || hdr.height == 0 || hdr.obj_count > 64) {
    fwprintf(stderr, L"Invalid BF1NDMP1 header in %ls\n", dump_path);
    fclose(f);
    return 1;
  }

  DumpObj objs[64];
  if (hdr.obj_count > 0 && fread(objs, sizeof(DumpObj), hdr.obj_count, f) != hdr.obj_count) {
    fwprintf(stderr, L"Failed to read objectives\n");
    fclose(f);
    return 1;
  }

  size_t nodes = (size_t)hdr.width * (size_t)hdr.height * (size_t)hdr.layers;
  float   *node_y     = (float *)malloc(nodes * sizeof(float));
  uint8_t *node_flags = (uint8_t *)malloc(nodes);
  uint8_t *walk_mask  = (uint8_t *)malloc(nodes);
  uint8_t *climb_mask = (uint8_t *)malloc(nodes);
  if (!node_y || !node_flags || !walk_mask || !climb_mask) {
    fwprintf(stderr, L"Out of memory (%zu nodes)\n", nodes);
    fclose(f);
    return 1;
  }

  bool ok = fread(node_y, sizeof(float), nodes, f) == nodes &&
            fread(node_flags, 1, nodes, f) == nodes &&
            fread(walk_mask, 1, nodes, f) == nodes &&
            fread(climb_mask, 1, nodes, f) == nodes;
  fclose(f);
  if (!ok) {
    fwprintf(stderr, L"Truncated navdump file\n");
    return 1;
  }

  Bf1NavGridView gv;
  memset(&gv, 0, sizeof(gv));
  gv.origin_x       = hdr.origin_x;
  gv.origin_z       = hdr.origin_z;
  gv.cell_size      = hdr.cell_size;
  gv.width          = (int32_t)hdr.width;
  gv.height         = (int32_t)hdr.height;
  gv.node_y         = node_y;
  gv.node_flags     = node_flags;
  gv.walk_edge_mask = walk_mask;
  gv.climb_mask     = climb_mask;

  uint64_t map_hash = bf1_nav_compute_map_hash(&gv);
  wprintf(L"Loaded %ux%ux6 (cs=%.2f, objs=%u, map_hash=%08llx)\n",
          hdr.width, hdr.height, hdr.cell_size, hdr.obj_count,
          (unsigned long long)(map_hash & 0xffffffffULL));

  bf1_portals_init(NULL);
  if (portal_path) {
    if (bf1_portals_load_csv(portal_path, &gv)) {
      Bf1PortalTable pt_tmp;
      bf1_portals_get_snapshot(&pt_tmp);
      wprintf(L"Loaded %u custom portals from %ls\n", pt_tmp.count, portal_path);
    }
  }
  Bf1PortalTable portals;
  bf1_portals_get_snapshot(&portals);

  /* Ensure output directories exist */
  wchar_t zdir[4096], zpath[4096];
  CreateDirectoryW(out_dir, NULL);
  _snwprintf(zdir, 4096, L"%ls\\zonecache", out_dir);
  zdir[4095] = 0;
  CreateDirectoryW(zdir, NULL);
  _snwprintf(zpath, 4096, L"%ls\\zones_%08llx.bf1io", zdir,
             (unsigned long long)(map_hash & 0xffffffffULL));
  zpath[4095] = 0;

  /* 1. Build & save 2.5D Indoor/Outdoor/Doorway/Roof Zone Map */
  uint8_t *zones = (uint8_t *)malloc(nodes);
  Bf1ZoneStats zst;
  if (!zones || !bf1_zone_build_from_grid(&gv, &portals, zones, &zst)) {
    fwprintf(stderr, L"Zone classification failed\n");
    return 1;
  }
  if (!bf1_zone_save_rle_file(zpath, zones, (int32_t)nodes, hdr.width, hdr.height, map_hash, portals.version)) {
    fwprintf(stderr, L"Failed to save %ls\n", zpath);
    return 1;
  }

  WIN32_FILE_ATTRIBUTE_DATA fad;
  unsigned long long zbytes = 0;
  if (GetFileAttributesExW(zpath, GetFileExInfoStandard, &fad)) {
    zbytes = ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
  }
  wprintf(L"[OK] Zone map saved: %ls (%llu bytes RLE)\n", zpath, zbytes);
  wprintf(L"     walkable=%u | outdoor=%u (%.1f%%) | indoor=%u (%.1f%%) | doorway=%u | roof=%u\n",
          zst.total_walkable,
          zst.outdoor_nodes, zst.total_walkable ? (100.0 * zst.outdoor_nodes / zst.total_walkable) : 0.0,
          zst.indoor_nodes,  zst.total_walkable ? (100.0 * zst.indoor_nodes  / zst.total_walkable) : 0.0,
          zst.doorway_nodes, zst.roof_nodes);

  free(zones);
  free(node_y);
  free(node_flags);
  free(walk_mask);
  free(climb_mask);
  return 0;
}
