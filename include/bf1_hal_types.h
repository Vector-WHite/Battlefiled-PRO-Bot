#ifndef BF1_HAL_TYPES_H
#define BF1_HAL_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uintptr_t Bf1Addr;

typedef struct {
  float x;
  float y;
  float z;
} Bf1Vec3;

typedef struct {
  float x;
  float y;
  float z;
  float w;
} Bf1Vec4;

typedef struct {
  Bf1Vec4 rows[4];
} Bf1Mat4;

/* Infantry stance returned by infantry_pose / requested via infantry_pose_request */
typedef enum {
  BF1_POSE_INVALID = -1,
  BF1_POSE_STAND   = 0,
  BF1_POSE_CROUCH  = 1,
  BF1_POSE_PRONE   = 2
} Bf1Pose;

/* Supported upstream BF1BOT DLL variants */
typedef enum {
  BF1_MOD_UNKNOWN = 0,
  BF1_MOD_V03     = 1,  /* BF1BOT_3779779 Pre-Alpha v0.3 */
  BF1_MOD_MOD2    = 2   /* Newer unpacked_dinput8_mod2 build */
} Bf1ModVersion;

/* EntryInputState action hashes (djb2_xor: init=5381, h = h*33 ^ ch) */
typedef enum {
  BF1_EIA_THROTTLE           = 0xe5a74ae0u, /* EIAThrottle           (analog)  */
  BF1_EIA_STRAFE             = 0x403a2bdfu, /* EIAStrafe             (analog)  */
  BF1_EIA_YAW                = 0x8d79a3e7u, /* EIAYaw                (analog)  */
  BF1_EIA_PITCH              = 0xd30e818eu, /* EIAPitch              (analog)  */
  BF1_EIA_ROLL               = 0x3cb631f5u, /* EIARoll               (analog)  */
  BF1_EIA_BRAKE              = 0xd2620df7u, /* EIABrake              (analog)  */
  BF1_EIA_FIRE               = 0x3caf8530u, /* EIAFire               (bool/an) */
  BF1_EIA_ZOOM               = 0x3cb210dfu, /* EIAZoom               (bool)    */
  BF1_EIA_RELOAD             = 0x4370acd9u, /* EIAReload             (bool/an) */
  BF1_EIA_SPRINT             = 0x3ff1a9cau, /* EIASprint             (bool)    */
  BF1_EIA_JUMP               = 0x3ca9660au, /* EIAJump               (bool)    */
  BF1_EIA_SELECT_WEAPON_1    = 0x33ebbc13u, /* EIASelectWeapon1      (bool)    */
  BF1_EIA_SELECT_WEAPON_2    = 0x33ebbc10u, /* EIASelectWeapon2      (bool)    */
  BF1_EIA_THROW_GRENADE      = 0x5babcc60u, /* EIAThrowGrenade       (bool)    */
  BF1_EIA_MELEE_ATTACK       = 0x251695e4u, /* EIAMeleeAttack        (bool)    */
  BF1_EIA_BAYONET_CHARGE     = 0xd8088bb8u, /* EIABayonetCharge      (bool)    */
  BF1_EIA_INTERACT           = 0x5dcb783au, /* EIAInteract           (bool)    */
  BF1_EIA_CHANGE_VEHICLE     = 0x5bdca916u, /* EIAChangeVehicle      (bool)    */
  BF1_EIA_CLUTCH             = 0x1b79ba0du, /* EIAClutch             (bool)    */
  BF1_EIA_HAND_BRAKE         = 0x3ad36df4u, /* EIAHandBrake          (bool)    */
  BF1_EIA_FIRE_COUNTERMEASURE= 0x5048b09cu, /* EIAFireCountermeasure (bool/an) */
  BF1_EIA_VEHICLE_KEY_1      = 0x73c8d45bu, /* Vehicle secondary key 1         */
  BF1_EIA_VEHICLE_KEY_2      = 0x73c8d458u  /* Vehicle secondary key 2         */
} Bf1EiaHash;

/* Runtime djb2_xor hash for arbitrary EntryInputActionEnum names */
static inline uint32_t bf1_eia_hash(const char *name) {
  uint32_t h = 5381u;
  if (!name) return 0u;
  while (*name) {
    h = (h * 33u) ^ (uint8_t)(*name++);
  }
  return h;
}

/* Limits matching upstream arrays */
enum {
  BF1_MAX_BOTS       = 254,
  BF1_MAX_SOLDIERS   = 255,
  BF1_MAX_OBJECTIVES = 64,
  BF1_ENTRY_STRIDE   = 0x1000,
  BF1_COMBAT_STRIDE  = 0x1f8,
  BF1_SOLDIER_STRIDE = 0x40,
  BF1_OBJ_STRIDE     = 0x38
};

/* Snapshot of one row in MOD_SOLDIER_ROWS (stride 0x40) */
typedef struct {
  Bf1Addr  player;
  Bf1Addr  body;
  Bf1Vec3  pos;
  uint32_t team;
  uint8_t  alive;
  uint8_t  is_bot;
  uint8_t  is_local;
  uint8_t  _pad;
} Bf1SoldierRow;

/* Snapshot of key fields from MOD_COMBAT[slot] (stride 0x1f8) */
typedef struct {
  Bf1Addr  target_player;    /* +0x000 */
  Bf1Addr  target_body;      /* +0x008 */
  uint64_t last_seen_tick;   /* +0x050 */
  uint8_t  target_visible;   /* +0x05c */
  Bf1Vec3  last_known_pos;   /* +0x150..+0x158 */
  float    memory_timer;     /* +0x168 */
  uint8_t  fire_allowed;     /* +0x1f0 */
  uint8_t  is_firing;        /* +0x1f2 */
} Bf1CombatView;

/* Snapshot of one objective entry from MOD_OBJECTIVES (stride 0x38) */
typedef struct {
  Bf1Addr  entity;
  uint32_t owner_team;
  uint32_t state_flags;
  uint32_t enemy_pressure;
  Bf1Vec3  pos;
} Bf1ObjectiveView;

/* Read-only view of upstream 2.5D 6-layer NavGrid */
typedef struct {
  Bf1Addr        grid_ptr;
  float          origin_x;
  float          origin_z;
  float          cell_size;
  int32_t        width;
  int32_t        height;
  uint32_t       serial;
  const float   *node_y;          /* [width * height * 6] */
  const uint8_t *node_flags;      /* &1 walkable, &2 blocked */
  const uint8_t *walk_edge_mask;  /* 8-dir connectivity bitmask */
  const uint8_t *climb_mask;      /* 4-dir vaultable mask */
  const uint8_t *edge_block_mask; /* 8-dir dynamic edge block */
} Bf1NavGridView;

/* Generic Frostbite entity iterator cursor (backed by 0x5beaa70 + 0xd325b0) */
typedef struct {
  Bf1Addr cursor[4];
  bool    valid;
} Bf1EntityIter;

/* Version-specific upstream mod RVA table (0 = unavailable in that mod build) */
typedef struct {
  Bf1ModVersion version;
  uint32_t game_base;
  uint32_t tick_counter;
  uint32_t generation;
  uint32_t combat_table;
  uint32_t entry_input_buf;
  uint32_t soldier_count;
  uint32_t soldier_rows;
  uint32_t local_player_id;
  uint32_t objectives_table;
  uint32_t objectives_count;
  uint32_t objective_pressure;
  uint32_t route_owner;
  uint32_t match_mode;
  uint32_t fn_mode_name;
  uint32_t ticket_entity;
  uint32_t ticket_world;
  uint32_t fn_battalion;
  uint32_t bot_target_count_a;
  uint32_t bot_target_count_b;
  uint32_t bot_current_count;
  uint32_t bot_count_lock;
  uint32_t fn_combat_scan;
  uint32_t callsite_combat_scan;
  uint32_t fn_raycast;
  uint32_t callsite_raycast;
  uint32_t fn_cached_ray;
  uint32_t fn_nav_init;
  uint32_t callsite_nav_init;
  uint32_t fn_nav_step;
  uint32_t callsite_nav_step;
  uint32_t callsite_veh_nav_init;
  uint32_t callsite_veh_nav_step;
  uint32_t fn_nav_relax;
  uint32_t fn_nav_neighbor;
  uint32_t fn_nav_walk_step;
  uint32_t nav_spec_entries;
  uint32_t nav_spec_buckets;
  uint32_t fn_obj_goal;
  uint32_t callsite_obj_goal;
  uint32_t fn_supply_begin;
  uint32_t callsite_supply_begin;
  uint32_t fn_tank_claim;
  uint32_t callsite_tank_claim;
  uint32_t fn_vehicle_snap;
  uint32_t callsite_board_snap_a;
  uint32_t callsite_board_snap_b;
  uint32_t fn_veh_air;
  uint32_t fn_veh_ground;
  uint32_t fn_fixed_kind;
  uint32_t fn_move_steer;
} Bf1ModOffsets;

/* Exact 20-byte movement command layout passed to upstream FUN_180082420 (v0.3) */
typedef struct {
  float   throttle; /* +0x00 -> EIAThrottle (0xe5a74ae0) */
  float   strafe;   /* +0x04 -> EIAStrafe   (0x403a2bdf) */
  float   yaw;      /* +0x08 -> EntryInputState +0x4f0 (-atan2f(dx, dz)) */
  float   pitch;    /* +0x0c -> EntryInputState +0x4f4 */
  uint8_t fire;     /* +0x10 -> fire analog */
  uint8_t aim;      /* +0x11 -> aim analog  */
  uint8_t jump;     /* +0x12 -> jump bool   (0x3cb210df) */
  uint8_t sprint;   /* +0x13 -> sprint bool (0x3ff1a9ca) */
} Bf1MoveCmd;

#ifdef __cplusplus
}
#endif

#endif /* BF1_HAL_TYPES_H */
