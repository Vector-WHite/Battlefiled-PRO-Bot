#ifndef BF1_ENGINE_RVA_H
#define BF1_ENGINE_RVA_H

/*
 * Verified Frostbite / bf1.exe engine RVAs (relative to GetModuleHandleW(NULL)).
 * Independent of upstream BF1BOT DLL versions (v0.3, mod2, etc.).
 */

/* --- Global Singletons --- */
#define BF1_RVA_GAME_CONTEXT              0x39c92e0u
#define BF1_RVA_SERVER_WORLD              0x39c92e8u
#define BF1_RVA_SQUAD_MANAGER             0x3a09840u
#define BF1_RVA_LEVEL_RUNTIME_CTX         0x3a07590u
#define BF1_RVA_PLAYER_MANAGER_CTX        0x3a298e0u
#define BF1_RVA_MESSAGE_BUS_DISPATCHER    0x37f7758u

/* --- Core VTables --- */
#define BF1_RVA_VT_PLAYER                 0x2b4c5c0u
#define BF1_RVA_VT_SOLDIER                0x2c6f538u
#define BF1_RVA_VT_SOLDIER_HEALTH         0x2cc9230u
#define BF1_RVA_VT_VEHICLE                0x2b49d30u
#define BF1_RVA_VT_VEHICLE_HEALTH         0x2cda528u
#define BF1_RVA_VT_TICKET_COUNTER         0x2cf01f0u
#define BF1_RVA_VT_SPOT_COMPONENT         0x2cbcae8u

/* --- Core TypeInfos (for entity_iteration_info) --- */
#define BF1_RVA_TI_ENTITY_A               0x3e347d0u
#define BF1_RVA_TI_ENTITY_B               0x3ea6370u
#define BF1_RVA_TI_CAPTURE_OR_OBJ_A       0x3eb4150u
#define BF1_RVA_TI_CAPTURE_OR_OBJ_B       0x3eb4310u
#define BF1_RVA_TI_SPOT                   0x3ea5830u
#define BF1_RVA_TI_SPOT_DATA              0x3ea57c0u

/* --- Entity Field Offsets --- */
#define BF1_OFF_PLAYER_IDENTITY           0x38u
#define BF1_OFF_PLAYER_ATTACHED_A         0x1d18u
#define BF1_OFF_PLAYER_VEHICLE_STATE      0x1d30u
#define BF1_OFF_PLAYER_ATTACHED_B         0x1d58u
#define BF1_OFF_SOLDIER_HEALTH_COMP       0x210u
#define BF1_OFF_HEALTH_CURRENT_HP         0x20u
#define BF1_OFF_CAPTURE_OWNER_TEAM        0x180u
#define BF1_OFF_CAPTURE_STATE_FLAGS       0x2fcu
#define BF1_OFF_TICKET_CURRENT            0x90u
#define BF1_OFF_ENTRY_YAW                 0x4f0u
#define BF1_OFF_ENTRY_PITCH               0x4f4u

/* --- Input System (EntryInputState) --- */
#define BF1_RVA_FN_INITIALIZE_INPUT       0x61b5940u
#define BF1_RVA_FN_ENABLE_ACTION          0x61b74e0u
#define BF1_RVA_FN_READ_INPUT_STATE       0x61bb290u
#define BF1_RVA_FN_CLEAR_INPUT            0x61d2400u
#define BF1_RVA_FN_SET_BOOLEAN            0x61d3b70u
#define BF1_RVA_FN_SET_ANALOG             0x61d4080u
#define BF1_RVA_FN_INPUT_TICK             0x61d5160u
#define BF1_RVA_FN_ENTRY_INPUT_YAW        0x73ecc40u
#define BF1_RVA_FN_PLAYER_SINGLE_STEP     0x6366440u
#define BF1_RVA_FN_SOLDIER_SINGLE_STEP    0x13b56f0u
#define BF1_RVA_FN_USES_SINGLE_STEP       0x721e260u

/* --- Infantry Pose & Special Actions --- */
#define BF1_RVA_FN_INFANTRY_POSE          0x66e73d0u
#define BF1_RVA_FN_INFANTRY_POSE_REQUEST  0x66fb5e0u
#define BF1_RVA_FN_GASMASK_SET_STATE      0x7a8cc00u
#define BF1_RVA_FN_BIPOD_NET_BOOL         0x7a446f0u
#define BF1_RVA_FN_BIPOD_INPUT_READER     0x7a4dcc0u
#define BF1_RVA_FN_VAULT_QUERY            0x06d7a40u
#define BF1_RVA_FN_VAULT_UPDATE           0x06da5b0u
#define BF1_RVA_FN_DOOR_INIT              0x1609050u
#define BF1_RVA_FN_DOOR_DESTROY           0x7c224c0u
#define BF1_RVA_FN_DOOR_OUT               0x7c37880u
#define BF1_RVA_FN_DOOR_IN                0x7c37b40u
#define BF1_RVA_FN_MELEE_BEGIN            0x158f640u
#define BF1_RVA_FN_MELEE_REGISTER         0x7a80990u
#define BF1_RVA_FN_CHARGE_CAN_START       0x7c28910u
#define BF1_RVA_FN_CHARGE_INIT            0x7c350f0u

/* --- Syringe & Revive --- */
#define BF1_RVA_FN_SYRINGE_STANDING_SPACE 0x14ab6e0u
#define BF1_RVA_FN_SYRINGE_CANDIDATE_VAL  0x14ae080u
#define BF1_RVA_FN_SYRINGE_COOLDOWN       0x78abce0u
#define BF1_RVA_FN_SYRINGE_QUERY_XFORM    0x78abf30u
#define BF1_RVA_FN_SYRINGE_TARGET_SNAP    0x78ac320u
#define BF1_RVA_FN_SYRINGE_CHARGE         0x78ac590u
#define BF1_RVA_FN_SYRINGE_MIN_CHARGE     0x78acca0u
#define BF1_RVA_FN_SYRINGE_REVIVE         0x78c3bb0u
#define BF1_RVA_FN_SYRINGE_TARGET         0x78c3e50u
#define BF1_RVA_FN_REVIVE_ACCEPT_READER   0x61cde00u
#define BF1_RVA_FN_REVIVED_INPUT_UPDATE   0x15910d0u
#define BF1_RVA_FN_REVIVE_LIMIT           0x63d0af0u

/* --- Weapon, Damage & Explosion --- */
#define BF1_RVA_FN_ACTIVE_WEAPON          0x71fa570u
#define BF1_RVA_FN_WEAPON_OWNER           0x8bc0420u
#define BF1_RVA_FN_WEAPON_CAN_FIRE        0x8beaac0u
#define BF1_RVA_FN_APPLY_SOLDIER_DAMAGE   0x1582240u
#define BF1_RVA_FN_APPLY_VEHICLE_DAMAGE   0x15f3cd0u
#define BF1_RVA_FN_DOT_UPDATE             0x15f7430u
#define BF1_RVA_FN_DAMAGE_GIVER           0x62d04a0u
#define BF1_RVA_FN_SOLDIER_DAMAGE_CONFIRM 0x7a7bdf0u
#define BF1_RVA_FN_PROJECTILE_EXPL_BEGIN  0x0d2b2f0u

/* --- Vehicle & Mounted --- */
#define BF1_RVA_FN_VEHICLE_ENTER          0x0d461d0u
#define BF1_RVA_FN_VEHICLE_ENTRY_ELIGIBLE 0x62f5a20u
#define BF1_RVA_FN_VEHICLE_STANCE_ALLOWED 0x6356ba0u
#define BF1_RVA_FN_VEHICLE_SPATIAL_QUERY  0x06dc9b0u
#define BF1_RVA_FN_VEHICLE_BOUNDS         0x62c72d0u
#define BF1_RVA_FN_VEHICLE_CREW_SPAWN     0x158d1f0u
#define BF1_RVA_FN_VEHICLE_MODEL_SELECT   0x7b532c0u
#define BF1_RVA_FN_VEHICLE_SPAWN_PERM     0x7c28a20u
#define BF1_RVA_FN_VEHICLE_SPAWN_RESERVE  0x7c34500u
#define BF1_RVA_FN_MOUNTED_AIM_LISTENER   0x15f8b50u
#define BF1_RVA_FN_VEHICLE_HP             0x0d2f760u

/* --- Physics, Raycast, Spatial & Capture --- */
#define BF1_RVA_FN_GEOMETRY_RAY           0x0cc1240u
#define BF1_RVA_FN_RAY_EXCLUSION_FILTER   0x10d00a0u
#define BF1_RVA_FN_CAPTURE_CONTAINS       0x1548740u
#define BF1_RVA_FN_CAPTURE_TRANSFORM      0x7a06d20u
#define BF1_RVA_FN_CAPTURE_OWNER_TEAM     0x7a141f0u
#define BF1_RVA_FN_TEAM_COMBAT_AREA_QUERY 0x62ba3c0u
#define BF1_RVA_FN_PLAYER_OUTSIDE_COMBAT  0x64080b0u
#define BF1_RVA_FN_CHARACTER_ORIGIN       0x71fc7c0u
#define BF1_RVA_FN_ENTITY_WORLD_TRANSFORM 0x50db3e0u
#define BF1_RVA_FN_PHYSICS_VELOCITY       0x66fcdf0u
#define BF1_RVA_FN_PHYSICS_BODY_LOOKUP    0x671f180u
#define BF1_RVA_FN_FIND_COMPONENT         0x0d7fb90u
#define BF1_RVA_FN_ACTIVE_SPOT            0x153dc00u

/* --- Entity Iteration & Time --- */
#define BF1_RVA_FN_ENTITY_ITER_INFO       0x5beaa70u
#define BF1_RVA_FN_ENTITY_ITER_NEXT88     0x0d325b0u
#define BF1_RVA_FN_SIMULATION_TIME        0x6169970u

/* --- Player, Squad & Spawn --- */
#define BF1_RVA_FN_PLAYER_MANAGER_UPDATE  0x6365e50u
#define BF1_RVA_FN_CREATE_PLAYER          0x0d456f0u
#define BF1_RVA_FN_REGISTER_PLAYER        0x62ee180u
#define BF1_RVA_FN_REMOVE_PLAYER          0x62f1b60u
#define BF1_RVA_FN_DEACTIVATE_PLAYER      0x6357310u
#define BF1_RVA_FN_SET_IDENTITY           0x6364ad0u
#define BF1_RVA_FN_SET_SOLDIER_BLUEPRINT  0x6364cf0u
#define BF1_RVA_FN_SET_TEAM               0x6365390u
#define BF1_RVA_FN_SQUAD_JOIN             0x7a798c0u
#define BF1_RVA_FN_SQUAD_ORDER_SUBMIT     0x7a8c890u
#define BF1_RVA_FN_SQUAD_CAPACITY         0x802d790u
#define BF1_RVA_FN_INFANTRY_SQUAD_SPAWN   0x158d960u
#define BF1_RVA_FN_SPAWN_CONTROLLER       0x63d0a20u
#define BF1_RVA_FN_SPAWN_PERMISSION       0x63d8500u
#define BF1_RVA_FN_REQUEST_SPAWN          0x158dc70u
#define BF1_RVA_FN_SELECT_SPAWN           0x7a89850u

/* --- Match, Mode, Preround & Retreat --- */
#define BF1_RVA_FN_LEVEL_SETUP_MODE       0x5b558b0u
#define BF1_RVA_FN_SECTOR_RETREAT_EVENT   0x7c82380u
#define BF1_RVA_FN_PREROUND_ADD_READY     0x7cc56c0u
#define BF1_RVA_FN_SET_TEAM_READY         0x7ccea90u
#define BF1_RVA_FN_PREROUND_FORMAL_START  0x7cd3bc0u
#define BF1_RVA_FN_PREROUND_COMPLETE      0x7cd9600u

/* --- Chat & Voice --- */
#define BF1_RVA_FN_CHAT_SERVER_RECEIVE    0x78389e0u
#define BF1_RVA_FN_CHAT_SERVER_SEND       0x78401d0u
#define BF1_RVA_FN_CHAT_CLIENT_RECEIVE    0x7d606c0u
#define BF1_RVA_FN_CHAT_CLIENT_SEND       0x7d67340u
#define BF1_RVA_FN_CHAT_UI_PRODUCER       0x7888b20u
#define BF1_RVA_FN_VOICE_TRIGGER_INSERT   0x59a84c0u

#endif /* BF1_ENGINE_RVA_H */
