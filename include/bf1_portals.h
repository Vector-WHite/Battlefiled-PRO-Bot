#ifndef BF1_PORTALS_H
#define BF1_PORTALS_H

#include "bf1_hal_types.h"
#include "bf1_config.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  BF1_MAX_CUSTOM_PORTALS = 126 /* Fits directly in 1-byte Flow Field dir encoding (0x80..0xFD) */
};

typedef struct {
  float   out_x, out_y, out_z; /* Outdoor doorway position A */
  float   in_x,  in_y,  in_z;  /* Indoor doorway position B */
  int32_t out_node;            /* Snapped NavGrid node for A (-1 if unresolved) */
  int32_t in_node;             /* Snapped NavGrid node for B (-1 if unresolved) */
  float   cost;                /* Traversal cost */
  uint8_t bidirectional;       /* 1 = A <-> B, 0 = A -> B only */
} Bf1PortalLink;

typedef struct {
  uint64_t      map_hash;
  uint32_t      version;
  uint32_t      count;
  Bf1PortalLink links[BF1_MAX_CUSTOM_PORTALS];
} Bf1PortalTable;

/* Compute deterministic map hash from NavGrid dimensions/origin (shared with nav_dump & flowcache) */
uint64_t bf1_nav_compute_map_hash(const Bf1NavGridView *gv);

/* Snap a 3D world point to nearest walkable NavGrid node within search_radius_cells */
int32_t  bf1_portals_snap_node(const Bf1NavGridView *gv, float wx, float wy, float wz, int search_radius_cells);

void     bf1_portals_init(const Bf1ProBotConfig *cfg);
void     bf1_portals_start_editor(void);
void     bf1_portals_shutdown(void);

/* Ensure portals for this NavGrid are loaded from <data_dir>\portals\portals_<hash>.csv
 * and all (out_node, in_node) indices are snapped to gv. */
void     bf1_portals_sync_grid(const Bf1NavGridView *gv);

/* Thread-safe snapshot copy of active portals for the current map */
void     bf1_portals_get_snapshot(Bf1PortalTable *out);
uint32_t bf1_portals_version(void);

/* Programmatic add / undo / save / reload (also used by F7/F8/F9/F10 editor & unit tests) */
bool     bf1_portals_add(const Bf1NavGridView *gv,
                         Bf1Vec3 outdoor_pos, Bf1Vec3 indoor_pos,
                         bool bidirectional);
bool     bf1_portals_undo(void);
bool     bf1_portals_save_csv(const wchar_t *csv_path);
bool     bf1_portals_load_csv(const wchar_t *csv_path, const Bf1NavGridView *gv_or_null);

/* Optional callback invoked when user presses F10 or modifies portals */
void     bf1_portals_set_on_change(void (*cb)(void));

#ifdef __cplusplus
}
#endif

#endif /* BF1_PORTALS_H */
