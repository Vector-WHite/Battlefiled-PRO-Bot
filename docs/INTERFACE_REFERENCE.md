# BF1 反编译底层全量接口清单（纯接口目录）

> **数据来源**：
> - `New Folder/unpacked_dinput8.dll.c`（v0.3，416,812 行 / 6,024 函数）
> - `newbot/unpacked_dinput8_mod2.dll.c`（mod2，454,437 行 / 10,263 函数）及 `unpacked_dinput8_mod2.dll` 符号校验表
> - `bf1_bot-Optimize-0.5.21/proxy/` 既有验证偏移与 Hook 点位
>
> **说明**：本文档仅做客观接口列举（地址、符号名、参数/字段偏移、版本对照），不做任何上层架构归属或调用方分配。

---

## 一、`bf1.exe` 原生函数接口全集（`game + RVA`，跨模组版本不变）

### 1.1 输入系统（`EntryInputState`）

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x61b5940` | `initialize_input` | 初始化输入缓冲 |
| `0x61d2400` | `clear_input` | 清零输入缓冲 `(entry)` |
| `0x61b74e0` | `enable_action` | 启用/禁用动作位 `(entry, hash, enable)` |
| `0x61d3b70` | `set_boolean` | 写入数字按键 `(entry, hash, uint8)` |
| `0x61d4080` | `set_analog` | 写入模拟轴值 `(entry, hash, float)` |
| `0x61bb290` | *(read_input_state)* | 回读输入动作值 `(entry, hash)` |
| `0x61d5160` | `input_tick` | 输入状态步进 |
| `0x73ecc40` | `entry_input_yaw` | 输入偏航读写 |
| `0x6366440` | `player_single_step` | 玩家单步输入提交 `(ServerPlayer*)` |
| `0x13b56f0` | `soldier_single_step` | 士兵单步模拟 |
| `0x721e260` | `uses_single_step` | 判定实体是否走单步通道 |

### 1.2 步兵姿态、特殊动作与场景交互

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x66e73d0` | `infantry_pose` | 查询当前姿态 `(physics_comp)` → `0=站立 / 1=蹲伏 / 2=匍匐 / -1=无效` |
| `0x66fb5e0` | `infantry_pose_request` | 请求切换姿态 `(physics_comp, pose /*0..2*/, 0, 0, 1)` |
| `0x7a8cc00` | `gasmask_set_state` | 防毒面具状态 `(soldier_or_comp, bool)` |
| `0x7a446f0` | `bipod_network_boolean` | 脚架网络同步布尔 |
| `0x7a4dcc0` | `bipod_input_reader` | 脚架输入读取 |
| `0x06d7a40` | `vault_query` | 翻越查询 |
| `0x06da5b0` | `vault_update` | 翻越更新 |
| `0x1609050` | `door_init` | 场景门初始化 |
| `0x7c224c0` | `door_destroy` | 场景门销毁 |
| `0x7c37b40` | `door_in` | 门交互（向内） |
| `0x7c37880` | `door_out` | 门交互（向外） |
| `0x158f640` | `melee_begin` | 近战开始 |
| `0x7a68bf0` | `melee_vector_append` | 近战列表追加 |
| `0x7a80990` | `melee_register` | 近战注册 |
| `0x7c28910` | `charge_can_start` | 刺刀冲锋前置判定 |
| `0x7c350f0` | `charge_init` | 刺刀冲锋初始化 |

### 1.3 医疗针与复活系统

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x14ab6e0` | `syringe_standing_space` | 复活站立空间校验 |
| `0x14ae080` | `syringe_candidate_validate` | 复活目标合法性校验 |
| `0x78abce0` | `syringe_cooldown` | 医疗针冷却查询 |
| `0x78abf30` | `syringe_query_transform` | 医疗针目标变换查询 |
| `0x78ac320` | `syringe_target_snapshot` | 倒地目标快照 |
| `0x78ac590` | `syringe_charge` | 医疗针充能进度 |
| `0x78acca0` | `syringe_min_charge` | 医疗针最小充能阈值 |
| `0x78c3bb0` | `syringe_revive` | 执行医疗针复活 |
| `0x78c3e50` | `syringe_target` | 医疗针当前锁定目标 |
| `0x61cde00` | `revive_accept_action_reader` | 接受复活输入读取 |
| `0x15910d0` | `revived_state_input_update` | 被复活状态输入更新 |
| `0x63d0af0` | `revive_limit` | 复活上限判定 |

### 1.4 武器、伤害、爆炸与特效

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x71fa570` | `active_weapon` | 当前激活武器查询 |
| `0x8bc0420` | `weapon_owner` | 武器归属实体 |
| `0x8beaac0` | `weapon_can_fire` | 武器可开火判定 |
| `0x1582240` | `apply_soldier_damage` | 步兵伤害结算 |
| `0x15f3cd0` | `apply_vehicle_damage` | 载具伤害结算 |
| `0x15f7430` | `dot_update` | 持续伤害（毒气/燃烧等）更新 |
| `0x62d04a0` | `damage_giver` | 伤害来源归属 |
| `0x7a7bdf0` | `soldier_damage_confirmation` | 步兵伤害确认 |
| `0x0d2b2f0` | `projectile_explosion_begin` | 投射物爆炸开始 |
| `0x0ba38b0` | `client_explosion_effect` | 客户端爆炸特效 |
| `0x0af9a70` | `native_client_effect_realm` | 客户端特效域 |

### 1.5 载具与定点武器

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x0d461d0` | `vehicle_enter` | 进入载具 / 切换座位 |
| `0x62f5a20` | `vehicle_entry_eligibility` | 载具座位进入资格判定 |
| `0x6356ba0` | `vehicle_stance_allowed` | 载具内姿态许可判定 |
| `0x06dc9b0` | `vehicle_spatial_query` | 载具周围空间查询 |
| `0x62c72d0` | `vehicle_bounds` | 载具包围盒查询 |
| `0x158d1f0` | `vehicle_crew_spawn` | 载具乘员重生 |
| `0x7b532c0` | `vehicle_model_select` | 载具型号选择 |
| `0x7c28a20` | `vehicle_spawn_permission` | 载具刷出许可 |
| `0x7c34500` | `vehicle_spawn_reserve` | 载具刷出预留 |
| `0x15f8b50` | `mounted_aim_listener` | 定点武器瞄准监听 |
| `0x6677fb0` | `mounted_replication_mark` / `native_network_dirty` | 网络脏标记/定点武器同步 |

### 1.6 物理、射线、空间与据点/战区查询

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x0cc1240` | `geometry_ray` | 几何物理射线检测 |
| `0x10d00a0` | `ray_exclusion_body_filter` | 射线排除刚体过滤器 |
| `0x6ce6a30` | `ray_exclusion_range_constructor` | 射线排除范围构造 |
| `0x1548740` | `capture_contains` | 精确占领区体积包含判定 `(cp_entity, pos4, 0, 0)` |
| `0x7a06d20` | `capture_transform` | 据点世界变换矩阵 |
| `0x7a141f0` | `capture_owner_team` | 据点当前归属队伍 |
| `0x62ba3c0` | `team_combat_area_query` | 队伍作战区（红区）包含查询 |
| `0x64080b0` | `player_outside_combat` | 玩家是否处于红区越界状态 |
| `0x71fc7c0` | `character_origin` | 角色世界坐标原点 |
| `0x50db3e0` | `entity_world_transform` | 实体世界变换矩阵 |
| `0x0b154d0` | `transform_decode_key` | 变换解码键 |
| `0x66fcdf0` | `physics_velocity` | 实体物理速度矢量 |
| `0x671f180` | `physics_body_lookup` | 物理刚体查找 |
| `0x5ad36d0` | `object_query_init` | 对象空间查询初始化 |
| `0x5adfaa0` | `object_query_get` | 对象空间查询读取 |
| `0x5ad7970` | `object_query_destroy` | 对象空间查询销毁 |
| `0x5b5fb30` | `shape_list_query` | 形状列表查询 |
| `0x5bb5cf0` | `shape_bus_matrix` | 形状总线矩阵 |
| `0x5adb360` | `shape_query_node_release` | 形状查询节点释放 |

### 1.7 实体遍历与属性系统

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x5beaa70` | `entity_iteration_info` | 获取指定 `TypeInfo*` 的实体迭代器 `(TypeInfo*, ServerWorld*)` |
| `0x0d325b0` | `entity_iteration_next88` | 实体链表步进（节点步长 `0x58`）`(&cursor)` |
| `0x462eed0` | `property_reader_value` | 读取寒霜属性字段值 |
| `0x4638c90` | `property_value_publish` | 发布寒霜属性变更 |
| `0x5c03e40` | `property_updater_constructor` | 属性更新器构造 |
| `0x5c0c6f0` | `property_updater_register` | 属性更新器注册 |
| `0x5c0c8d0` | `property_allocate_simple` | 简单属性分配 |
| `0x5cbaab0` | `property_allocate_entity` | 实体属性分配 |
| `0x6169970` | `simulation_time` | 引擎模拟时钟 |

### 1.8 玩家、小队与重生管理

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x6365e50` | `player_manager_update` | 玩家管理器每帧主更新 |
| `0x0d456f0` | `create_player` | 创建玩家对象 |
| `0x62ee180` | `register_player` | 注册玩家进服务器 |
| `0x62f1b60` | `remove_player` | 移除玩家 |
| `0x6357310` | `deactivate_player` | 停用玩家 |
| `0x6357680` | `start_player_level` | 玩家关卡启动 |
| `0x6357ab0` | `enter_player_level` | 玩家进入关卡 |
| `0x6364ad0` | `set_identity` | 设置玩家身份/名称 |
| `0x6364cf0` | `set_soldier_blueprint` | 设置士兵蓝图（兵种） |
| `0x6365390` | `set_team` | 设置所属阵营 |
| `0x7a79df0` | `human_change_team` | 人类玩家换边 |
| `0x7a798c0` | `squad_join` | 加入小队 |
| `0x7a8c890` | `squad_order_submit` | 提交/清除小队指令 `(game+0x3a09840, &team, &squad, obj_or_0)` |
| `0x802d790` | `squad_capacity` | 查询小队人数上限 |
| `0x158d960` | `infantry_squad_spawn` | 步兵小队队友重生 |
| `0x63d0a20` | `spawn_controller` | 重生控制器 |
| `0x63d8500` | `spawn_permission` | 重生许可校验 |
| `0x158dc70` | `request_spawn` | 请求重生 |
| `0x7a89850` | `select_spawn` | 选择重生点 |
| `0x1579880` | `spawn_capture_association` | 重生点与据点关联 |

### 1.9 装备、解锁、档案与计分

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x6226db0` | `equipment_unlock_check` | 装备解锁检查 |
| `0x157f360` | `equipment_slot_check` | 装备槽位检查 |
| `0x157ee00` | `equipment_disallowed` | 装备禁用检查 |
| `0x14ac310` | `equipment_content_check` | 装备内容检查 |
| `0x7a7bbf0` | `equipment_faction_check` | 装备阵营检查 |
| `0x1760740` | `unlock_asset_index` | 解锁资产索引 |
| `0x8062180` | `unlock_prepare` | 解锁准备 |
| `0x80671f0` | `unlock_bind` | 解锁绑定 |
| `0x6365530` | `player_unlock_publish` | 发布玩家解锁 |
| `0x5df2bb0` | `client_index_unlock` | 客户端索引解锁 |
| `0x5df2c40` | `client_unlock_predicate` | 客户端解锁谓词 |
| `0x787f490` | `local_content_membership` | 本地内容归属检查 |
| `0x7eeae50` | `local_persistence_unlock_report` | 本地持久化解锁报告 |
| `0x7f04f80` | `client_registry_unlock` | 客户端注册表解锁 |
| `0x61d94f0` | `profile_constructor` | 档案构造 |
| `0x78f6540` | `profile_map_insert` | 档案表插入 |
| `0x7a86c60` | `profile_lookup` | 档案查询 |
| `0x7b82820` | `score_record_create` | 分数记录创建 |
| `0x7b8f7e0` | `score_bind` | 分数绑定 |
| `0x89794b0` | `score_vector_append` | 分数列表追加 |
| `0x7b84a60` | `award_lookup` | 勋章/奖励查询 |
| `0x7b90a10` | `award_create` | 勋章/奖励创建 |
| `0x8062e70` | `statistics_disable` | 禁用统计上报 |
| `0x15009e0` | `statistics_spawn_listener` | 统计重生监听 |

### 1.10 对局模式、开局热身与行动撤退

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x5b558b0` | `level_setup_mode_getter` | 读取关卡模式配置 |
| `0x5b8de50` | `levelsetup_set_inclusion` | 设置关卡包含集 |
| `0x7c82380` | `sector_retreat_event` | 行动模式战区撤退事件 |
| `0x1899bc0` | `retreat_client_decode` | 客户端撤退包解码 |
| `0x7cc56c0` | `preround_add_ready` | 预热阶段增加就绪计数 |
| `0x7ccea90` | `set_team_ready` | 设置队伍就绪 |
| `0x7ccffa0` | `preround_native_warmup_predicate` | 原生热身阶段谓词 |
| `0x7cd0220` | `preround_real_soldier_predicate` | 真实士兵存在谓词 |
| `0x7cd3bc0` | `preround_initialize_formal_start` | 初始化正式开局 |
| `0x7cd7130` | `preround_cleanup` | 预热阶段清理 |
| `0x7cd7220` | `remove_preround_readiness` | 移除预热就绪状态 |
| `0x7cd9600` | `preround_complete_native_start` | 完成原生正式开局 |

### 1.11 聊天、语音、网络消息与底层工具

| `game + RVA` | 符号名 | 说明 |
| :--- | :--- | :--- |
| `0x78389e0` | `chat_server_receive` | 服务端接收聊天消息 |
| `0x78401d0` | `chat_server_send` | 服务端发送聊天消息 |
| `0x7d606c0` | `chat_client_receive` | 客户端接收聊天消息 |
| `0x7d67340` | `chat_client_send` | 客户端发送聊天消息 |
| `0x7888b20` | `chat_ui_producer` | 聊天 HUD 历史写入 |
| `0x79dd110` / `0x79de380` | `chat_manager_create` / `chat_manager_destroy` | 聊天管理器生命周期 |
| `0x15331b0` / `0x4613030` / `0x46185d0` | `chat_manager_membership` / `chat_membership_message` / `chat_bus_tick` | 聊天频道成员与总线步进 |
| `0x46ee130` / `0x46d5850` / `0x46d3fe0` | `chat_packet_constructor` / `chat_packet_text` / `chat_packet_destructor` | 聊天数据包构造/文本/析构 |
| `0x59a84c0` / `0x59b0d00` | `voice_trigger_insert` / `voice_manager_destroy` | 战场角色语音触发与销毁 |
| `0x4618260` / `0x4619ed0` / `0x50cda30` | `dispatch_message` / `owned_message_queue` / `destroy_message` | 寒霜消息总线分发与销毁 |
| `0x635c8b0` / `0x640cb80` / `0x6411220` | `player_network_message` / `connection_player` / `connection_send` | 玩家网络连接与发包 |
| `0x66215c0` / `0x6622110` / `0xbbd8ea0` / `0xbb0d8c0` | `network_message_constructor/destructor` / `player_create_message` / `client_start_multiplayer_constructor` | 网络消息构造与联机启动 |
| `0x473ed50` / `0x1732b10` / `0x463adb0` / `0x6c96fd0` / `0x5d631b0` | `native_allocate` / `native_vector_free` / `owned_cstring_assign` / `native_pointer_merge_sort` / `caller_guard` | 寒霜内存分配/容器/排序/调用保护 |
| `0x81c2be0` | `local_client_player` | 获取本地客户端玩家 |

### 1.12 未命名但被直接调用的 `bf1.exe` 函数（共 47 个）

`0x02e9d80`、`0x0306840`、`0x0309620`、`0x0330450`、`0x035a330`、`0x035afb0`、`0x0c16c30`、`0x0cd4cb0`、`0x0d4b4a0`、`0x0d51710`、`0x0e6dc00`、`0x10b35b0`、`0x10b47a0`、`0x10b6760`、`0x13b5c10`、`0x1503650`、`0x1579fb0`、`0x157f190`、`0x15c5c50`、`0x16b6140`、`0x16b7cb0`、`0x16b80e0`、`0x16b83b0`、`0x1ae5e50`、`0x1ae89a0`、`0x27f1730`、`0x280a3c0`、`0x296e9c0`、`0x4831760`、`0x61f1cd0`、`0x622aa60`、`0x6285a00`、`0x64d1170`、`0x78554a0`、`0x78f7440`、`0x7a8f820`、`0x7b4b380`、`0x7b85330`、`0x7b889c0`、`0x7eeb2d0`、`0x800f4a0`、`0x8015f70`、`0x8018980`、`0x80699e0`、`0x890f510`、`0x89321a0`、`0xbb0dc10`

---

## 二、`EntryInputState` 动作哈希全集（`djb2_xor`，初值 `5381`，`h = h * 33 ^ c`）

| 哈希值 | 动作名 | 类型 |
| :--- | :--- | :---: |
| `0xe5a74ae0` | `EIAThrottle` | 模拟 |
| `0x403a2bdf` | `EIAStrafe` | 模拟 |
| `0x8d79a3e7` | `EIAYaw` | 模拟 |
| `0xd30e818e` | `EIAPitch` | 模拟 |
| `0x3cb631f5` | `EIARoll` | 模拟 |
| `0xd2620df7` | `EIABrake` | 模拟 |
| `0x3caf8530` | `EIAFire` | 数字/模拟 |
| `0x3cb210df` | `EIAZoom` | 数字 |
| `0x4370acd9` | `EIAReload` | 数字/模拟 |
| `0x3ff1a9ca` | `EIASprint` | 数字 |
| `0x3ca9660a` | `EIAJump` | 数字 |
| `0x33ebbc13` | `EIASelectWeapon1` | 数字 |
| `0x33ebbc10` | `EIASelectWeapon2` | 数字 |
| `0x5babcc60` | `EIAThrowGrenade` | 数字 |
| `0x251695e4` | `EIAMeleeAttack` | 数字 |
| `0xd8088bb8` | `EIABayonetCharge` | 数字 |
| `0x5dcb783a` | `EIAInteract` | 数字 |
| `0x5bdca916` | `EIAChangeVehicle` | 数字 |
| `0x1b79ba0d` | `EIAClutch` | 数字 |
| `0x3ad36df4` | `EIAHandBrake` | 数字 |
| `0x5048b09c` | `EIAFireCountermeasure` | 数字/模拟 |
| `0x73c8d45b` / `0x73c8d458` | *载具数字键对（尾字节异或差 3，原名未破解）* | 数字 |

**`EntryInputState` 缓冲结构偏移（stride `0x1000`）**：
- `+0x4d0`、`+0x4dc`、`+0x4e0`、`+0x4e4`、`+0x4e8`（视角/辅助向量字段）
- `+0x4f0`：`float yaw`
- `+0x4f4`：`float pitch`

---

## 三、`bf1.exe` 全局单例、TypeInfo、VTable 与实体内存偏移

### 3.1 核心全局单例（`game + RVA`）
- `0x39c92e0`：`ServerGameContext*`
- `0x39c92e8`：`ServerWorld*`
- `0x3a09840`：`SquadManager`（传给 `squad_order_submit`）
- `0x3a07590`：关卡/模式运行时上下文
- `0x3a298e0`：玩家管理上下文
- `0x3482988`、`0x34aa138`、`0x34a8308`、`0x37f7758`、`0x37f7740`（消息/状态全局指针）
- `0x374e800`、`0x374fb00`、`0x37516b0`、`0x3753260`（原生内存池）
- 其余全局地址引用：`0x3497f10`、`0x34a7998`、`0x35136e8`、`0x35136f0`、`0x35136f8`、`0x3513768`、`0x3767408`、`0x37d70a8`、`0x380a8a0`、`0x392c980`、`0x39cb1b0`、`0x39cb840`、`0x39eb8d0`、`0x39f58b8`、`0x3a05650`、`0x3a05670`、`0x3a057e8`、`0x3a09690`、`0x3a09848`、`0x3a0e4a8`、`0x3a0f648`、`0x3a1f3f0`、`0x3a1fa80`、`0x3a45308`、`0x3a46ec8`

### 3.2 `TypeInfo*`（传给 `entity_iteration_info 0x5beaa70`）
- `0x3e347d0`（配对 VTable `0x2b56578`）
- `0x3ea6370`
- `0x3eb4150`（配对 VTable `0x2cef2f8`）
- `0x3eb4310`（配对 VTable `0x2cf0778`）
- `0x3eaea80`（配对 VTable `0x2cdee10`）
- `0x3f35940`（配对 VTable `0x2df7600`）
- `0x3e39a60`、`0x3eb1590`、`0x3eb37b0`
- 其余类型描述引用：`0x3dc5688`、`0x3dc5708`、`0x3dc57a8`、`0x3e17560`、`0x3e3ddf0`、`0x3ead790`、`0x3f1c640`

### 3.3 核心 VTable（`game + RVA`）
- `0x2b4c5c0`：`ServerPlayer`
- `0x2c6f538`：`ServerSoldierEntity`
- `0x2cc9230`：`ServerSoldierHealthComponent`
- `0x2cf01f0`：`ServerTicketCounterEntity`
- 其余高频校验 VTable（共 72 个）：`0x2b56578`、`0x2c6c788`、`0x2c715e0`、`0x2cb5d58`、`0x2cc0578`、`0x2d29d60`、`0x2dfe890`、`0x2dff3a0`、`0x2b4a9d8`、`0x2b47978`、`0x2cdf600`、`0x2ce7c40`、`0x2cef2f8`、`0x2ce8d48`、`0x2a61ee0`、`0x2a620b0`、`0x2afb518`、`0x2cc9918`、`0x2cae4b8`、`0x2cae990`、`0x2cdf1b8`、`0x2ce94f0`、`0x2cdee10`、`0x2cf0778`、`0x2ceba58`、`0x2cc4648`、`0x2cc8f90`、`0x2cfae80`、`0x2d0cf10`、`0x2d0d468` 等。

### 3.4 实体对象内存偏移（`bf1.exe`）
- **`ServerPlayer`**：
  - `+0x38`：`uint64_t identity`（Bot 标识前缀 `0x42463144000000xx`）
  - `+0x1d18` / `+0x1d58`：当前附身实体指针（`ServerSoldierEntity*` 等）
  - `+0x1d30`：载具/附身状态标志
- **`ServerSoldierEntity`**：
  - `+0x210`：`ServerSoldierHealthComponent*` → `+0x20` 为 `float current_hp`
- **`ServerCapturePointEntity`**：
  - `+0x180`：归属队伍
  - `+0x2fc`：激活/占领状态
- **`ServerTicketCounterEntity`**：
  - `+0x90`：`int32_t current_tickets`

---

## 四、上游模组在 `bf1.exe` 上安装的 Hook 点位全集（`MH_CreateHook`）

| `game + RVA` | 对应 `bf1.exe` 符号名 | `v0.3` Detour RVA |
| :--- | :--- | :--- |
| `0x06da5b0` | `vault_update` | `0x143250` |
| `0x15009e0` | `statistics_spawn_listener` | `0x136870` |
| `0x1582240` | `apply_soldier_damage` | `0x6a6a0` |
| `0x158d960` | `infantry_squad_spawn` | `0xb61e0` |
| `0x158f640` | `melee_begin` | `0xc6310` |
| `0x15f3cd0` | `apply_vehicle_damage` | `0x6bf00` |
| `0x15f7430` | `dot_update` | `0x141700` |
| `0x1609050` | `door_init` | `0xbbef0` |
| `0x16b7140` | *(unlock/content hook)* | `0xb8c80` |
| `0x16bac70` | *(entity/equipment hook)* | `0x104e20` |
| `0x181ab80` | *(runtime hook)* | `0xb0830` |
| `0x1899bc0` | `retreat_client_decode` | `0x88680` |
| `0x4618260` | `dispatch_message` | `0x8a670` |
| `0x4ca0bc0` | *(engine hook)* | `0xec380` |
| `0x59a84c0` | `voice_trigger_insert` | `0xbdec0` |
| `0x59b0d00` | `voice_manager_destroy` | `0x899f0` |
| `0x5c0c6f0` | `property_updater_register` | `0x110520` |
| `0x5c0c8d0` | `property_allocate_simple` | `0x6a0e0` |
| `0x5cbaab0` | `property_allocate_entity` | `0x6a090` |
| `0x5d631b0` | `caller_guard` | `0x6a310` |
| `0x5df2bb0` | `client_index_unlock` | `0xb8d80` |
| `0x5df2c40` | `client_unlock_predicate` | `0xb8e80` |
| `0x6226db0` | `equipment_unlock_check` | `0xb8fc0` |
| `0x62c2960` | *(vehicle/movement hook)* | `0x89b50` |
| `0x62c7d70` | *(vehicle/movement hook)* | `0x86520` |
| `0x62ee180` | `register_player` | `0x1105b0` |
| `0x6365e50` | `player_manager_update` | `0x13f120` |
| `0x6366440` | `player_single_step` | `0xebb30` |
| `0x6411220` | `connection_send` | `0xebd70` |
| `0x6c96fd0` | `native_pointer_merge_sort` | `0x135ad0` |
| `0x787f490` | `local_content_membership` | `0xb9140` |
| `0x7a0c1d0` | *(capture/objective hook)* | `0x817f0` |
| `0x7a80990` | `melee_register` | `0x110560` |
| `0x7c224c0` | `door_destroy` | `0x89820` |
| `0x7c350f0` | `charge_init` | `0xbbc20` |
| `0x7c82380` | `sector_retreat_event` | `0xaefd0` |
| `0x7eeae50` | `local_persistence_unlock_report` | `0xb9400` |
| `0x7f04f80` | `client_registry_unlock` | `0xb9520` |
| `0x8062e70` | `statistics_disable` | `0x8a230` |
| `0x81c2be0` | `local_client_player` | `0xec000` |

---

## 五、上游模组内部数据表、结构体、函数与锁清单（`mod + RVA`）

### 5.1 核心全局表与函数对照（`v0.3` vs `mod2`）

| 名称 | 说明 | `v0.3` RVA | `mod2` RVA |
| :--- | :--- | :--- | :--- |
| `game_base` | `bf1.exe` 模块基址 | `0xeca360` | `0x3f8270` |
| `MOD_TICK` | 30 Hz 模拟 tick 计数器 | `0xcb08f8` | `0x7ac24e0` |
| `MOD_GENERATION` | 对局代数计数器 | `0xcb0908` | *(待定位)* |
| `MOD_COMBAT` | 战斗状态数组（stride `0x1f8`，254 槽） | `0x629f50` | `0x5951eb0` |
| `MOD_ENTRY_INPUT` | `EntryInputState` 数组（stride `0x1000`，254 槽） | `0xbb27f0` | `0x7607c60` |
| `MOD_SOLDIER_COUNT` | 活跃士兵行数 | `0xb7f8a8` | *(待定位)* |
| `MOD_SOLDIER_ROWS` | 士兵快照数组（stride `0x40`，最多 255 行） | `0xb80ca0` | *(待定位)* |
| `MOD_LOCAL_ID` | 本地玩家身份 ID | `0xe7a308` | *(待定位)* |
| `MOD_OBJECTIVES` | 据点表（stride `0x38` / 56 字节） | `0x3145a0` | *(待定位)* |
| `MOD_OBJECTIVE_PRESSURE` | 各据点敌人数数组 | `0x8f0750` | *(待定位)* |
| `MOD_ROUTE_OWNER` | 载具/路线占用表 | `0x613eb8` | *(待定位)* |
| `MOD_SIGHT_DEFERRED` | 视线延迟标志 | `0x7edfb6` | *(待定位)* |
| `match_mode` | 模式枚举（`2`=行动） | `0x7edff8` | `0x7afcc10` |
| `mode_name_fn` | 模式名称查询函数 | `0xc6cd0` | *(待定位)* |
| `ticket_entity` | 行动模式 `ServerTicketCounterEntity*` | `0x7edfb8` | `0x79059f8` |
| `ticket_world` | 票数关联世界指针 | `0x7edfc0` | `0x78bd408` |
| `fn_battalion` | 行动进攻批次查询（返回 1～4） | `0xe2d00` | `0x125260` |
| `bot_target_count` | `!setbot` 目标人数双变量（0～254） | `0x7edffc` / `0xbb27e8` | `0x7afcc20` / `0x73ef8e4` |
| `bot_current_count` | 当前 Bot 人数（只读） | `0xbadc18` | `0x73be2b0` |
| `bot_count_lock` | 目标人数写锁（`SRWLOCK`） | `0xe7a320` | *(待定位)* |
| `MOD_SCAN` | 索敌扫描函数（调用点 `0x0b9c01`） | `0x66e60` | *(待定位)* |
| `MOD_RAY` | 物理射线封装（调用点 `0x058e43`） | `0x80780` | *(待定位)* |
| `MOD_CACHED_RAY` | 缓存射线函数 | `0xc7390` | *(待定位)* |
| `MOD_VEHICLE` | 载具辅助函数 | `0x104060` | *(待定位)* |
| `MOD_FIXED_KIND` | 定点武器类型查询 | `0xaaf40` | *(待定位)* |
| `fn_veh_air` | 空中载具 AI 主函数 | `0x8dd80` | *(待定位)* |
| `fn_veh_ground` | 地面/水面/定点/骑兵/巨兽 AI 分发器 | `0x85050` | *(待定位)* |
| `fn_nav_init` | 2.5D A\* 初始化（含动态代价层拷贝） | `0x110e0` | *(待定位)* |
| `fn_nav_step` | 2.5D A\* 分片步进（60,000 / 120,000 节点预算） | `0x120e0` | `0x432e0` / `0x45230` |
| `fn_nav_relax` | 2.5D A\* 松弛入堆 | `0x195d0` | *(待定位)* |
| `fn_nav_neighbor` | 2.5D A\* 8 方向邻居查询 | `0x1bae0` | *(待定位)* |

### 5.2 上游关键结构体字段偏移

- **`MOD_SOLDIER_ROWS[i]`（stride `0x40`）**：
  - `+0x00`：`Addr player`
  - `+0x08`：`Addr body`
  - `+0x10..+0x1b`：`float pos[3]`
  - `+0x1c`：`uint32_t team`
  - `+0x20`：`uint8_t alive`
- **`MOD_COMBAT[bot]`（stride `0x1f8`）**：
  - `+0x00` / `+0x08`：目标 `player` / `body`
  - `+0x50`：`uint64_t last_seen_tick`
  - `+0x5c` / `+0x5d`：可见状态标志
  - `+0x150..+0x15c`：`float last_known_pos[3]`
  - `+0x168`：记忆倒计时
  - `+0x1f0` / `+0x1f2`：开火许可 / 开火态标志
- **`NavGrid`（`*query`）与 `PathQuery` 动态代价字段**：
  - `NavGrid + 0x20 / +0x24`：`float origin_x, origin_z`
  - `NavGrid + 0x28`：`float cell_size`
  - `NavGrid + 0x2c / +0x30`：`int32 width, height`
  - `NavGrid + 0x38`：`float* node_y[W*H*6]`
  - `NavGrid + 0x40`：`uint8* node_flags`（`&1` 可行走，`&2` 禁行）
  - `NavGrid + 0x48`：`uint8* walk_edge_mask`（8 方向连通位）
  - `NavGrid + 0x50`：`uint8* climb_mask`（4 方向翻越位）
  - `NavGrid + 0x70`：地图序列号
  - `NavGrid + 0x78`：`uint8* edge_block_mask`（8 方向边阻挡位）
  - `query[0x77]` / `query[0x79]` / `query[0xe0]` / `query[0xe1]`：2D / 3D 动态代价数组与缩放因子

### 5.3 上游内部 `SRWLOCK` 列表（`v0.3` RVA）

`0xde7b88`、`0xa2aeb0`、`0xde7b48`、`0xa2f170`、`0x77b2f0`、`0xbad890`、`0x8fb7e0`、`0xee4940`、`0x71b1d00`、`0xb6f230`、`0xe064a0`、`0x8f9320`、`0x8b9bb0`、`0xeabbe8`、`0xa2ac30`、`0xeb5300`、`0xa2ac88`、`0xe7a320`

### 5.4 既有 `proxy/` 模块已验证的 Hook 入口清单

- `combat_sight.inc`：`sight_aim`、`sight_aim_turn`、`sight_fire_cone`、`sight_fire_burst`、`sight_native_reaction_delay`、`sight_clouds`（烟雾云表）
- `perf_lod.inc`：`MOD_SCAN (0x0b9c01 -> 0x66e60)`、`MOD_RAY (0x058e43 -> 0x80780)`、`PerfSoldierSnap`
- `bot_hunt.inc`：`0xe6c96 -> 0x110e0`
- `defender_relief.inc`：`defender_relief_hook`
- `bot_respawn.inc`：`respawn_permission`、`respawn_kill`、`respawn_revive`、`respawn_body_change`
- `ammo_supply.inc` / `vehicle_claims.inc` / `fixed_takeover.inc` / `foot_avoidance.inc` / `elite_kits.inc` / `loadout_rules.inc` / `pro_bots.inc` / `hpa_nav.inc` / `nav_dump.inc`
