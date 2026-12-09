#ifndef BF1_PERF_LOD_H
#define BF1_PERF_LOD_H

#include "bf1_hal_types.h"
#include "bf1_config.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
  BF1_PERF_LOD_MIN_BOTS  = 32,
  BF1_PERF_RAY_SLOTS     = 4096,
  BF1_PERF_RAY_STRIPES   = 16,
  BF1_PERF_RAY_TTL_BASE  = 4
};

typedef struct {
  Bf1Addr       world;
  uint32_t      generation;
  uint32_t      count;
  uint64_t      at_ms;
  Bf1Addr       local_player;
  Bf1Addr       local_body;
  Bf1Vec3       local_pos;
  bool          has_local;
  Bf1SoldierRow rows[BF1_MAX_SOLDIERS];
} Bf1SoldierSnap;

typedef struct {
  int32_t scan_skips;
  int32_t ray_hits;
  int32_t ray_misses;
} Bf1PerfMetrics;

void bf1_perf_init(const Bf1ProBotConfig *cfg);
void bf1_perf_start_worker(void);
void bf1_perf_shutdown(void);

/* Shared-read access to the 100ms background soldier snapshot.
 * Caller MUST pair every acquire with bf1_perf_snap_release(). */
const Bf1SoldierSnap *bf1_perf_snap_acquire(void);
void                  bf1_perf_snap_release(void);

/* Lock-free fast anchor read for hot paths */
int32_t bf1_perf_active_count(void);

/* 3-tier adaptive distance LOD gate for MOD_SCAN.
 * Returns true if this tick's scan should be skipped (preserves active target tracking). */
bool bf1_perf_lod_should_skip_scan(uint32_t bot_idx, const Bf1Vec3 *origin);

/* 4096-slot 16-way lock-striped spatial raycast cache (always bypassed for local human player). */
bool bf1_perf_ray_lookup(const Bf1Vec3 *a, const Bf1Vec3 *b,
                         Bf1Addr owner, Bf1Addr target,
                         uint64_t *out_key, bool *out_clear);
void bf1_perf_ray_store(uint64_t key, bool clear);

void bf1_perf_drain_metrics(Bf1PerfMetrics *out);

#ifdef __cplusplus
}
#endif

#endif /* BF1_PERF_LOD_H */
