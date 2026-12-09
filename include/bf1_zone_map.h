#ifndef BF1_ZONE_MAP_H
#define BF1_ZONE_MAP_H

#include "bf1_hal_types.h"
#include "bf1_config.h"
#include "bf1_portals.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 2.5D Indoor / Outdoor / Doorway / Roof Zone Classifier with RLE offline disk cache (.bf1io).
 *
 * Byte encoding per NavGrid node (total_nodes = W * H * 6):
 *   bits 0..3 : Bf1ZoneKind (0=INVALID, 1=OUTDOOR, 2=INDOOR, 3=DOORWAY, 4=ROOF)
 *   bit  4    : BF1_ZONE_FLAG_HAS_CEILING    (walkable layer >= 2.0m directly overhead)
 *   bit  5    : BF1_ZONE_FLAG_NARROW         (tight corridor / wall-adjacent, clearance <= 1)
 *   bit  6    : BF1_ZONE_FLAG_CUSTOM_PORTAL  (endpoint of user-marked F7/F8 portal)
 */
typedef enum {
  BF1_ZONE_INVALID = 0,
  BF1_ZONE_OUTDOOR = 1,
  BF1_ZONE_INDOOR  = 2,
  BF1_ZONE_DOORWAY = 3,
  BF1_ZONE_ROOF    = 4
} Bf1ZoneKind;

enum {
  BF1_ZONE_KIND_MASK         = 0x0Fu,
  BF1_ZONE_FLAG_HAS_CEILING  = 0x10u,
  BF1_ZONE_FLAG_NARROW       = 0x20u,
  BF1_ZONE_FLAG_CUSTOM_PORTAL= 0x40u
};

typedef struct {
  uint32_t outdoor_nodes;
  uint32_t indoor_nodes;
  uint32_t doorway_nodes;
  uint32_t roof_nodes;
  uint32_t total_walkable;
  bool     ready;
  bool     loaded_from_disk;
} Bf1ZoneStats;

void bf1_zone_init(const Bf1ProBotConfig *cfg);
void bf1_zone_shutdown(void);
void bf1_zone_invalidate(void);

/* Ensure zone map is built or loaded from <data_dir>\zonecache\zones_<hash>.bf1io (async on live game) */
void bf1_zone_sync_grid_async(Bf1Addr grid_ptr, uint32_t serial);

/* Fast runtime queries (thread-safe shared lock) */
uint8_t     bf1_zone_get_node_raw(int32_t node_id);
Bf1ZoneKind bf1_zone_query_world(float wx, float wy, float wz, uint8_t *out_flags);
bool        bf1_zone_is_indoors(float wx, float wy, float wz);
bool        bf1_zone_is_under_roof(float wx, float wy, float wz);
void        bf1_zone_get_stats(Bf1ZoneStats *out);

/* Direct synchronous build + RLE .bf1io disk I/O (used by background worker, offline CLI tool, and tests) */
bool bf1_zone_build_from_grid(const Bf1NavGridView *gv, const Bf1PortalTable *portals,
                              uint8_t *out_zones, Bf1ZoneStats *out_stats);

bool bf1_zone_save_rle_file(const wchar_t *path, const uint8_t *zones, int32_t total_nodes,
                            uint32_t width, uint32_t height, uint64_t map_hash,
                            uint32_t portal_version);

bool bf1_zone_load_rle_file(const wchar_t *path, uint8_t *out_zones, int32_t total_nodes,
                            uint32_t width, uint32_t height, uint64_t expected_map_hash,
                            uint32_t expected_portal_version);

#ifdef __cplusplus
}
#endif

#endif /* BF1_ZONE_MAP_H */
