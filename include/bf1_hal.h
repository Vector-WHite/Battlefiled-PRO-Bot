#ifndef BF1_HAL_H
#define BF1_HAL_H

#include "bf1_hal_types.h"
#include "bf1_engine_rva.h"
#include "bf1_hook_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Event callbacks that upper-level modules can register without touching
 * raw x64 hooks or memory protection. Any NULL callback passes straight through
 * to the original upstream function with minimal overhead.
 */
typedef struct {
  /* Called at MOD_SCAN callsite (v0.3: 0x0b9c01 -> 0x66e60).
   * Return true to invoke original MOD_SCAN; return false to skip (returns *out_ret). */
  bool (*on_combat_scan)(Bf1Addr player, uint32_t bot_idx,
                         const Bf1Vec3 *origin, const Bf1Vec3 *eye, float heading,
                         uintptr_t *out_ret, void *user_data);

  /* Called at MOD_RAY callsite (v0.3: 0x058e43 -> 0x80780).
   * If callback handles the ray (e.g. cache hit), set *out_clear and return true.
   * Otherwise set *out_key (optional cache key) and return false to run native MOD_RAY. */
  bool (*on_raycast)(const Bf1Vec3 *from, const Bf1Vec3 *to,
                     Bf1Addr owner, Bf1Addr target, float tolerance,
                     uint64_t *out_key, bool *out_clear, void *user_data);

  /* Called after original MOD_RAY completes (for cache population / metrics). */
  void (*on_raycast_post)(uint64_t key, bool clear, void *user_data);

  /* Called before MOD nav A* init (v0.3: 0x0e6c96 -> 0x110e0).
   * Return true to run original nav_init; return false to skip and return *out_ret. */
  bool (*on_nav_init)(Bf1Addr query, Bf1Addr filter,
                      float sx, float sy, float sz,
                      float gx, float gy, float gz,
                      int32_t *out_ret, void *user_data);

  /* Called at MOD nav A* step callsite (v0.3: 0x0e6e0f -> 0x120e0).
   * Return true if handled (result written to *out_state); return false to fall back to native 0x120e0. */
  bool (*on_nav_step)(Bf1Addr query, int32_t max_nodes, double max_ms,
                      int32_t *out_state, void *user_data);

  /* Called at vehicle nav A* init (v0.3: 0x0b26bb -> 0x110e0).
   * Return true to run native init; return false to skip and return *out_ret. */
  bool (*on_veh_nav_init)(Bf1Addr query, Bf1Addr filter,
                          float sx, float sy, float sz,
                          float gx, float gy, float gz,
                          int32_t *out_ret, void *user_data);

  /* Called at vehicle nav A* step (v0.3: 0x0fa50b -> 0x120e0).
   * Return true if handled (*out_state); return false to fall back to native 0x120e0. */
  bool (*on_veh_nav_step)(Bf1Addr query, int32_t max_nodes, double max_ms,
                          int32_t *out_state, void *user_data);

  /* Called at macro objective selection (v0.3: 0x0d0e49 -> 0x09b480).
   * Return true to run native; return false to override with *out_goal. */
  bool (*on_objective_goal)(Bf1Addr player, int32_t *out_goal, void *user_data);

  /* Called at support/ammo supply trigger (v0.3: 0x11f1ba -> 0x0a92e0).
   * Return true to run native; return false to suppress. */
  bool (*on_supply_begin)(Bf1Addr task, uint32_t bot, void *user_data);

  /* Called at tank/vehicle claim (v0.3: 0x07cf9c -> 0x07bb80).
   * Return true to run native; return false to override with *out_key (NULL = suppress). */
  bool (*on_tank_claim)(const char *const *keys, uint32_t count, uint32_t team, uint32_t seat,
                        const char **out_key, void *user_data);

  /* Called at on-foot vehicle/fixed-weapon boarding snapshot (v0.3: 0x6cba3 & 0x6cf24 -> 0x104060).
   * Runs AFTER native snapshot fills snapshot_out (model string at +0x80) if *out_allow is not
   * already blocked. Return true to run native & allow; return false to reject boarding (return 0). */
  bool (*on_board_snapshot)(Bf1Addr entity, Bf1Addr snapshot_out,
                            const char *model_or_null, void *user_data);

  void *user_data;
} Bf1HookCallbacks;

/* ================= Lifecycle & Version ================= */
bool                 bf1_hal_init(Bf1Addr game_base, Bf1Addr mod_base);
void                 bf1_hal_shutdown(void);
bool                 bf1_hal_is_ready(void);
Bf1Addr              bf1_hal_game_base(void);
Bf1Addr              bf1_hal_mod_base(void);
Bf1ModVersion        bf1_hal_mod_version(void);
const Bf1ModOffsets *bf1_hal_offsets(void);
void                 bf1_hal_set_base_dir(const wchar_t *dir_with_trailing_slash);
const wchar_t       *bf1_hal_base_dir(void);
void                 bf1_hal_set_data_dir(const wchar_t *dir_with_trailing_slash);
const wchar_t       *bf1_hal_data_dir(void);

/* Register/replace event callbacks and install mod-side callsite hooks */
void                 bf1_hal_set_callbacks(const Bf1HookCallbacks *cb);
bool                 bf1_hal_install_mod_hooks(void);
unsigned             bf1_hal_verify_hooks(void);

/* ================= Safe Memory & Identity ================= */
bool     bf1_hal_read_mem(Bf1Addr addr, void *out, size_t len);
Bf1Addr  bf1_hal_read_ptr(Bf1Addr addr);
uint32_t bf1_hal_read_u32(Bf1Addr addr);
int32_t  bf1_hal_read_i32(Bf1Addr addr);
uint64_t bf1_hal_read_u64(Bf1Addr addr);
float    bf1_hal_read_f32(Bf1Addr addr);
bool     bf1_hal_is_bot_player(Bf1Addr server_player);

/* ================= Time, Tick & World ================= */
Bf1Addr  bf1_hal_game_context(void);
Bf1Addr  bf1_hal_server_world(void);
double   bf1_hal_sim_time(void);
uint64_t bf1_hal_tick(void);
uint32_t bf1_hal_generation(void);

/* ================= Input (EntryInputState) ================= */
Bf1Addr  bf1_hal_input_buf(uint32_t bot_slot);
void     bf1_hal_input_clear(uint32_t bot_slot);
void     bf1_hal_input_set_analog(uint32_t bot_slot, uint32_t eia_hash, float value);
void     bf1_hal_input_set_bool(uint32_t bot_slot, uint32_t eia_hash, bool pressed);
float    bf1_hal_input_read(uint32_t bot_slot, uint32_t eia_hash);
bool     bf1_hal_input_set_view(uint32_t bot_slot, float yaw, float pitch);
bool     bf1_hal_input_get_view(uint32_t bot_slot, float *out_yaw, float *out_pitch);
void     bf1_hal_player_single_step(Bf1Addr server_player);

/* ================= Infantry Pose & Special Actions ================= */
Bf1Pose  bf1_hal_get_pose(Bf1Addr physics_comp);
bool     bf1_hal_request_pose(Bf1Addr physics_comp, Bf1Pose target_pose);
void     bf1_hal_set_gasmask(Bf1Addr soldier_or_comp, bool equip);
bool     bf1_hal_charge_can_start(Bf1Addr soldier_or_comp);
void     bf1_hal_door_interact(Bf1Addr door_entity, bool inward);

/* ================= Soldier, Health, Weapon & Physics ================= */
bool     bf1_hal_get_soldier_hp(Bf1Addr soldier_body, float *out_hp);
Bf1Addr  bf1_hal_get_active_weapon(Bf1Addr soldier_body);
bool     bf1_hal_weapon_can_fire(Bf1Addr weapon_ptr);
bool     bf1_hal_get_character_origin(Bf1Addr soldier_body, Bf1Vec3 *out_pos);
bool     bf1_hal_get_entity_transform(Bf1Addr entity, Bf1Mat4 *out_mat);
bool     bf1_hal_get_velocity(Bf1Addr physics_comp, Bf1Vec3 *out_vel);

/* ================= Spatial, Capture & Combat Area ================= */
bool     bf1_hal_capture_contains(Bf1Addr capture_entity, const Bf1Vec3 *pos);
uint32_t bf1_hal_capture_owner(Bf1Addr capture_entity);
bool     bf1_hal_capture_transform(Bf1Addr capture_entity, Bf1Mat4 *out_mat);
bool     bf1_hal_in_combat_area(uint32_t team_id, const Bf1Vec3 *pos);
bool     bf1_hal_player_outside_combat(Bf1Addr server_player);

/* ================= Entity Iteration ================= */
Bf1EntityIter bf1_hal_iter_begin(uint32_t type_info_rva);
Bf1Addr       bf1_hal_iter_next(Bf1EntityIter *iter);

/* ================= Squad & Vehicle ================= */
bool     bf1_hal_squad_order_submit(uint32_t team_id, uint32_t squad_id, Bf1Addr objective_or_0);
bool     bf1_hal_vehicle_enter(Bf1Addr server_player, Bf1Addr vehicle_entity, int32_t seat_index);
bool     bf1_hal_vehicle_entry_eligible(Bf1Addr server_player, Bf1Addr vehicle_entity, int32_t seat_index);
uint32_t bf1_hal_fixed_weapon_kind(const char *model_name);

/* ================= Mod State Snapshots & Match Controls ================= */
uint32_t bf1_hal_read_soldiers(Bf1SoldierRow *out_rows, uint32_t max_rows);
bool     bf1_hal_read_combat(uint32_t bot_slot, Bf1CombatView *out_view);
bool     bf1_hal_write_combat_last_seen(uint32_t bot_slot, uint64_t tick);
bool     bf1_hal_clear_combat_state(uint32_t bot_slot);
uint32_t bf1_hal_read_objectives(Bf1ObjectiveView *out_objs, uint32_t max_objs);
bool     bf1_hal_read_navgrid(Bf1Addr grid_ptr, Bf1NavGridView *out_view);

uint32_t bf1_hal_get_match_mode(void);
bool     bf1_hal_get_ops_tickets(int32_t *out_tickets);
uint32_t bf1_hal_get_ops_battalion(void);
uint32_t bf1_hal_get_bot_count(void);
bool     bf1_hal_set_target_bot_count(uint32_t target_count);

#ifdef __cplusplus
}
#endif

#endif /* BF1_HAL_H */
