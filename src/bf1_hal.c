#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <string.h>
#include <math.h>
#include "bf1_hal.h"
#include "bf1_detour_nav.h"

/* ================= Version-specific ModOffsets Tables ================= */

static const Bf1ModOffsets k_offsets_v03 = {
  .version              = BF1_MOD_V03,
  .game_base            = 0xeca360u,
  .tick_counter         = 0xcb08f8u,
  .generation           = 0xcb0908u,
  .combat_table         = 0x629f50u,
  .entry_input_buf      = 0xbb27f0u,
  .soldier_count        = 0xb7f8a8u,
  .soldier_rows         = 0xb80ca0u,
  .local_player_id      = 0xe7a308u,
  .objectives_table     = 0x3145a0u,
  .objectives_count     = 0x7f3898u,
  .objective_pressure   = 0x8f0750u,
  .route_owner          = 0x613eb8u,
  .match_mode           = 0x7edff8u,
  .fn_mode_name         = 0x0c6cd0u,
  .ticket_entity        = 0x7edfb8u,
  .ticket_world         = 0x7edfc0u,
  .fn_battalion         = 0x0e2d00u,
  .bot_target_count_a   = 0x7edffcu,
  .bot_target_count_b   = 0xbb27e8u,
  .bot_current_count    = 0xbadc18u,
  .bot_count_lock       = 0xe7a320u,
  .fn_combat_scan       = 0x066e60u,
  .callsite_combat_scan = 0x0b9c01u,
  .fn_raycast           = 0x080780u,
  .callsite_raycast     = 0x058e43u,
  .fn_cached_ray        = 0x0c7390u,
  .fn_nav_init          = 0x0110e0u,
  .callsite_nav_init    = 0x0e6c96u,
  .fn_nav_step          = 0x0120e0u,
  .callsite_nav_step    = 0x0e6e0fu,
  .callsite_veh_nav_init= 0x0b26bbu,
  .callsite_veh_nav_step= 0x0fa50bu,
  .fn_nav_relax         = 0x0195d0u,
  .fn_nav_neighbor      = 0x01bae0u,
  .fn_nav_walk_step     = 0x0171b0u,
  .nav_spec_entries     = 0x7cd760u,
  .nav_spec_buckets     = 0x7e5770u,
  .fn_obj_goal          = 0x09b480u,
  .callsite_obj_goal    = 0x0d0e49u,
  .fn_supply_begin      = 0x0a92e0u,
  .callsite_supply_begin= 0x11f1bau,
  .fn_tank_claim        = 0x07bb80u,
  .callsite_tank_claim  = 0x07cf9cu,
  .fn_vehicle_snap      = 0x104060u,
  .callsite_board_snap_a= 0x06cba3u,
  .callsite_board_snap_b= 0x06cf24u,
  .fn_veh_air           = 0x08dd80u,
  .fn_veh_ground        = 0x085050u,
  .fn_fixed_kind        = 0x0aaf40u,
  .fn_move_steer        = 0x082420u
};

static const Bf1ModOffsets k_offsets_mod2 = {
  .version              = BF1_MOD_MOD2,
  .game_base            = 0x3f8270u,
  .tick_counter         = 0x7ac24e0u,
  .generation           = 0u,
  .combat_table         = 0x5951eb0u,
  .entry_input_buf      = 0x7607c60u,
  .soldier_count        = 0u,
  .soldier_rows         = 0u,
  .local_player_id      = 0u,
  .objectives_table     = 0u,
  .objectives_count     = 0u,
  .objective_pressure   = 0u,
  .route_owner          = 0u,
  .match_mode           = 0x7afcc10u,
  .fn_mode_name         = 0u,
  .ticket_entity        = 0x79059f8u,
  .ticket_world         = 0x78bd408u,
  .fn_battalion         = 0x125260u,
  .bot_target_count_a   = 0x7afcc20u,
  .bot_target_count_b   = 0x73ef8e4u,
  .bot_current_count    = 0x73be2b0u,
  .bot_count_lock       = 0u,
  .fn_combat_scan       = 0u,
  .callsite_combat_scan = 0u,
  .fn_raycast           = 0u,
  .callsite_raycast     = 0u,
  .fn_cached_ray        = 0u,
  .fn_nav_init          = 0u,
  .callsite_nav_init    = 0u,
  .fn_nav_step          = 0x0432e0u,
  .callsite_nav_step    = 0u,
  .fn_nav_relax         = 0u,
  .fn_nav_neighbor      = 0u,
  .fn_nav_walk_step     = 0u,
  .nav_spec_entries     = 0u,
  .nav_spec_buckets     = 0u,
  .fn_veh_air           = 0u,
  .fn_veh_ground        = 0u,
  .fn_fixed_kind        = 0u
};

static const Bf1ModOffsets k_offsets_unknown = { .version = BF1_MOD_UNKNOWN };

/* ================= Global HAL State ================= */

static Bf1Addr              g_game = 0;
static Bf1Addr              g_mod = 0;
static const Bf1ModOffsets *g_off = &k_offsets_unknown;
static Bf1HookTable         g_mod_hooks;
static Bf1HookCallbacks     g_cb;
static SRWLOCK              g_cb_lock = SRWLOCK_INIT;
static volatile LONG        g_ready = 0;
static wchar_t              g_base_dir[4096];
static wchar_t              g_data_dir[4096];

void bf1_hal_set_base_dir(const wchar_t *dir_with_trailing_slash) {
  if (!dir_with_trailing_slash) { g_base_dir[0] = 0; return; }
  wcsncpy(g_base_dir, dir_with_trailing_slash, (sizeof(g_base_dir) / sizeof(g_base_dir[0])) - 1);
  g_base_dir[(sizeof(g_base_dir) / sizeof(g_base_dir[0])) - 1] = 0;
}

const wchar_t *bf1_hal_base_dir(void) {
  return g_base_dir;
}

void bf1_hal_set_data_dir(const wchar_t *dir_with_trailing_slash) {
  if (!dir_with_trailing_slash) { g_data_dir[0] = 0; return; }
  wcsncpy(g_data_dir, dir_with_trailing_slash, (sizeof(g_data_dir) / sizeof(g_data_dir[0])) - 1);
  g_data_dir[(sizeof(g_data_dir) / sizeof(g_data_dir[0])) - 1] = 0;
}

const wchar_t *bf1_hal_data_dir(void) {
  return g_data_dir[0] ? g_data_dir : g_base_dir;
}

/* ================= Safe Memory Helpers ================= */

bool bf1_hal_read_mem(Bf1Addr addr, void *out, size_t len) {
  if (!addr || !out || len == 0) return false;
  SIZE_T got = 0;
  return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, out, len, &got) && got == len;
}

Bf1Addr bf1_hal_read_ptr(Bf1Addr addr) {
  Bf1Addr v = 0;
  return bf1_hal_read_mem(addr, &v, sizeof(v)) ? v : 0;
}

uint32_t bf1_hal_read_u32(Bf1Addr addr) {
  uint32_t v = 0;
  return bf1_hal_read_mem(addr, &v, sizeof(v)) ? v : 0;
}

int32_t bf1_hal_read_i32(Bf1Addr addr) {
  int32_t v = 0;
  return bf1_hal_read_mem(addr, &v, sizeof(v)) ? v : 0;
}

uint64_t bf1_hal_read_u64(Bf1Addr addr) {
  uint64_t v = 0;
  return bf1_hal_read_mem(addr, &v, sizeof(v)) ? v : 0;
}

float bf1_hal_read_f32(Bf1Addr addr) {
  float v = 0.0f;
  return bf1_hal_read_mem(addr, &v, sizeof(v)) ? v : 0.0f;
}

bool bf1_hal_is_bot_player(Bf1Addr server_player) {
  uint64_t id = bf1_hal_read_u64(server_player + BF1_OFF_PLAYER_IDENTITY);
  return id > UINT64_C(0x4246314400000000) &&
         (id >> 8) == (UINT64_C(0x4246314400000000) >> 8);
}

/* ================= Mod Version Detection & Lifecycle ================= */

static Bf1ModVersion detect_mod_version(Bf1Addr game, Bf1Addr mod) {
  if (!mod) return BF1_MOD_UNKNOWN;

  /* 1. Direct game_base global check if already initialized */
  if (game) {
    if (bf1_hal_read_ptr(mod + k_offsets_v03.game_base) == game)  return BF1_MOD_V03;
    if (bf1_hal_read_ptr(mod + k_offsets_mod2.game_base) == game) return BF1_MOD_MOD2;
  }

  /* 2. Check v0.3 known callsite E8 rel32 -> 0x66e60 at 0x0b9c01 */
  uint8_t b[5];
  if (bf1_hal_read_mem(mod + k_offsets_v03.callsite_combat_scan, b, 5) && b[0] == 0xe8u) {
    int32_t rel = 0;
    memcpy(&rel, b + 1, sizeof(rel));
    if ((int64_t)k_offsets_v03.callsite_combat_scan + 5 + (int64_t)rel ==
        (int64_t)k_offsets_v03.fn_combat_scan) {
      return BF1_MOD_V03;
    }
  }

  /* 3. Fallback: inspect PE SizeOfImage (mod2 has large .bss > 0x7000000) */
  IMAGE_DOS_HEADER dos;
  IMAGE_NT_HEADERS64 nt;
  if (bf1_hal_read_mem(mod, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
      dos.e_lfanew > 0 && dos.e_lfanew <= 0x10000 &&
      bf1_hal_read_mem(mod + (Bf1Addr)dos.e_lfanew, &nt, sizeof(nt)) &&
      nt.Signature == IMAGE_NT_SIGNATURE) {
    if (nt.OptionalHeader.SizeOfImage >= 0x7000000u) return BF1_MOD_MOD2;
    if (nt.OptionalHeader.SizeOfImage >= 0x0e00000u) return BF1_MOD_V03;
  }
  return BF1_MOD_UNKNOWN;
}

bool bf1_hal_init(Bf1Addr game_base, Bf1Addr mod_base) {
  g_game = game_base ? game_base : (Bf1Addr)GetModuleHandleW(NULL);
  g_mod  = mod_base;
  memset(&g_cb, 0, sizeof(g_cb));
  bf1_hook_table_init(&g_mod_hooks, g_mod);

  Bf1ModVersion ver = detect_mod_version(g_game, g_mod);
  if (ver == BF1_MOD_V03)       g_off = &k_offsets_v03;
  else if (ver == BF1_MOD_MOD2) g_off = &k_offsets_mod2;
  else                          g_off = &k_offsets_unknown;

  InterlockedExchange(&g_ready, (g_game != 0) ? 1 : 0);
  return g_game != 0;
}

void bf1_hal_shutdown(void) {
  InterlockedExchange(&g_ready, 0);
  bf1_hook_table_uninstall_all(&g_mod_hooks);
  AcquireSRWLockExclusive(&g_cb_lock);
  memset(&g_cb, 0, sizeof(g_cb));
  ReleaseSRWLockExclusive(&g_cb_lock);
}

bool bf1_hal_is_ready(void) {
  return InterlockedCompareExchange(&g_ready, 0, 0) != 0;
}

Bf1Addr              bf1_hal_game_base(void)   { return g_game; }
Bf1Addr              bf1_hal_mod_base(void)    { return g_mod; }
Bf1ModVersion        bf1_hal_mod_version(void) { return g_off->version; }
const Bf1ModOffsets *bf1_hal_offsets(void)     { return g_off; }

void bf1_hal_set_callbacks(const Bf1HookCallbacks *cb) {
  AcquireSRWLockExclusive(&g_cb_lock);
  if (cb) g_cb = *cb;
  else    memset(&g_cb, 0, sizeof(g_cb));
  ReleaseSRWLockExclusive(&g_cb_lock);
}

/* ================= Mod-side Hook Detour Trampolines ================= */

static uintptr_t __fastcall detour_combat_scan(Bf1Addr player, uint32_t bot_idx,
                                               const Bf1Vec3 *origin, const Bf1Vec3 *eye,
                                               float heading) {
  bool (*fn_cb)(Bf1Addr, uint32_t, const Bf1Vec3 *, const Bf1Vec3 *, float, uintptr_t *, void *) =
      g_cb.on_combat_scan;
  void *ud = g_cb.user_data;
  uintptr_t skip_ret = 0;
  if (fn_cb && !fn_cb(player, bot_idx, origin, eye, heading, &skip_ret, ud)) {
    return skip_ret;
  }
  if (g_mod && g_off->fn_combat_scan) {
    typedef uintptr_t (__fastcall *PFN_Scan)(Bf1Addr, uint32_t, const Bf1Vec3 *, const Bf1Vec3 *, float);
    return ((PFN_Scan)(g_mod + g_off->fn_combat_scan))(player, bot_idx, origin, eye, heading);
  }
  return 0;
}

static bool __fastcall detour_raycast(const Bf1Vec3 *from, const Bf1Vec3 *to,
                                      Bf1Addr owner, Bf1Addr target, float tolerance) {
  bool (*fn_pre)(const Bf1Vec3 *, const Bf1Vec3 *, Bf1Addr, Bf1Addr, float, uint64_t *, bool *, void *) =
      g_cb.on_raycast;
  void *ud = g_cb.user_data;
  uint64_t key = 0;
  bool clear = false;
  if (fn_pre && fn_pre(from, to, owner, target, tolerance, &key, &clear, ud)) {
    return clear;
  }
  if (g_mod && g_off->fn_raycast) {
    typedef bool (__fastcall *PFN_Ray)(const Bf1Vec3 *, const Bf1Vec3 *, Bf1Addr, Bf1Addr, float);
    clear = ((PFN_Ray)(g_mod + g_off->fn_raycast))(from, to, owner, target, tolerance);
  }
  void (*fn_post)(uint64_t, bool, void *) = g_cb.on_raycast_post;
  if (fn_post && key) {
    fn_post(key, clear, ud);
  }
  return clear;
}

static int32_t __fastcall detour_nav_init(Bf1Addr query, Bf1Addr filter,
                                          float sx, float sy, float sz,
                                          float gx, float gy, float gz) {
  bool (*fn_cb)(Bf1Addr, Bf1Addr, float, float, float, float, float, float, int32_t *, void *) =
      g_cb.on_nav_init;
  void *ud = g_cb.user_data;
  int32_t override_ret = 0;
  if (fn_cb && !fn_cb(query, filter, sx, sy, sz, gx, gy, gz, &override_ret, ud)) {
    return override_ret;
  }
  if (g_mod && g_off->fn_nav_init) {
    /* When F6 Rally is active, redirect every infantry nav_init goal straight to the human player! */
    Bf1Vec3 rally_pt;
    if (bf1_detour_nav_get_rally_target(query, &rally_pt)) {
      gx = rally_pt.x;
      gy = rally_pt.y;
      gz = rally_pt.z;
    }
    typedef int32_t (__fastcall *PFN_NavInit)(Bf1Addr, Bf1Addr, float, float, float, float, float, float);
    return ((PFN_NavInit)(g_mod + g_off->fn_nav_init))(query, filter, sx, sy, sz, gx, gy, gz);
  }
  return 0;
}

static int32_t __fastcall detour_nav_step(Bf1Addr query, int32_t max_nodes, double max_ms) {
  bool (*fn_cb)(Bf1Addr, int32_t, double, int32_t *, void *) = g_cb.on_nav_step;
  void *ud = g_cb.user_data;
  int32_t state = 0;
  if (fn_cb && fn_cb(query, max_nodes, max_ms, &state, ud)) {
    return state;
  }
  if (g_mod && g_off->fn_nav_step) {
    typedef int32_t (__fastcall *PFN_NavStep)(Bf1Addr, int32_t, double);
    return ((PFN_NavStep)(g_mod + g_off->fn_nav_step))(query, max_nodes, max_ms);
  }
  return -1;
}

static int32_t __fastcall detour_veh_nav_init(Bf1Addr query, Bf1Addr filter,
                                              float sx, float sy, float sz,
                                              float gx, float gy, float gz) {
  bool (*fn_cb)(Bf1Addr, Bf1Addr, float, float, float, float, float, float, int32_t *, void *) =
      g_cb.on_veh_nav_init;
  void *ud = g_cb.user_data;
  int32_t override_ret = 0;
  if (fn_cb && !fn_cb(query, filter, sx, sy, sz, gx, gy, gz, &override_ret, ud)) {
    return override_ret;
  }
  if (g_mod && g_off->fn_nav_init) {
    /* When F6 Rally is active, redirect every infantry nav_init goal straight to the human player! */
    Bf1Vec3 rally_pt;
    if (bf1_detour_nav_get_rally_target(query, &rally_pt)) {
      gx = rally_pt.x;
      gy = rally_pt.y;
      gz = rally_pt.z;
    }
    typedef int32_t (__fastcall *PFN_NavInit)(Bf1Addr, Bf1Addr, float, float, float, float, float, float);
    return ((PFN_NavInit)(g_mod + g_off->fn_nav_init))(query, filter, sx, sy, sz, gx, gy, gz);
  }
  return 0;
}

static int32_t __fastcall detour_veh_nav_step(Bf1Addr query, int32_t max_nodes, double max_ms) {
  bool (*fn_cb)(Bf1Addr, int32_t, double, int32_t *, void *) = g_cb.on_veh_nav_step;
  void *ud = g_cb.user_data;
  int32_t state = 0;
  if (fn_cb && fn_cb(query, max_nodes, max_ms, &state, ud)) {
    return state;
  }
  if (g_mod && g_off->fn_nav_step) {
    typedef int32_t (__fastcall *PFN_NavStep)(Bf1Addr, int32_t, double);
    return ((PFN_NavStep)(g_mod + g_off->fn_nav_step))(query, max_nodes, max_ms);
  }
  return -1;
}

static int32_t __fastcall detour_obj_goal(Bf1Addr player) {
  bool (*fn_cb)(Bf1Addr, int32_t *, void *) = g_cb.on_objective_goal;
  void *ud = g_cb.user_data;
  int32_t out_goal = -1;
  if (fn_cb && !fn_cb(player, &out_goal, ud)) {
    return out_goal;
  }
  if (g_mod && g_off->fn_obj_goal) {
    typedef int32_t (__fastcall *PFN_ObjGoal)(Bf1Addr);
    return ((PFN_ObjGoal)(g_mod + g_off->fn_obj_goal))(player);
  }
  return -1;
}

static void __fastcall detour_supply_begin(Bf1Addr task, uint32_t bot) {
  bool (*fn_cb)(Bf1Addr, uint32_t, void *) = g_cb.on_supply_begin;
  void *ud = g_cb.user_data;
  if (fn_cb && !fn_cb(task, bot, ud)) {
    return;
  }
  if (g_mod && g_off->fn_supply_begin) {
    typedef void (__fastcall *PFN_Supply)(Bf1Addr, uint32_t);
    ((PFN_Supply)(g_mod + g_off->fn_supply_begin))(task, bot);
  }
}

static const char *__fastcall detour_tank_claim(const char *const *keys, uint32_t count,
                                                uint32_t team, uint32_t seat) {
  bool (*fn_cb)(const char *const *, uint32_t, uint32_t, uint32_t, const char **, void *) =
      g_cb.on_tank_claim;
  void *ud = g_cb.user_data;
  const char *out_key = NULL;
  if (fn_cb && !fn_cb(keys, count, team, seat, &out_key, ud)) {
    return out_key;
  }
  if (g_mod && g_off->fn_tank_claim) {
    typedef const char *(__fastcall *PFN_TankClaim)(const char *const *, uint32_t, uint32_t, uint32_t);
    return ((PFN_TankClaim)(g_mod + g_off->fn_tank_claim))(keys, count, team, seat);
  }
  return NULL;
}

static uint8_t __fastcall detour_board_snapshot(Bf1Addr entity, Bf1Addr snapshot_out) {
  bool (*fn_cb)(Bf1Addr, Bf1Addr, const char *, void *) = g_cb.on_board_snapshot;
  void *ud = g_cb.user_data;
  /* Pre-check (model_or_null == NULL) allows unconditional fast-reject */
  if (fn_cb && !fn_cb(entity, snapshot_out, NULL, ud)) {
    return 0u;
  }
  uint8_t ok = 0u;
  if (g_mod && g_off->fn_vehicle_snap) {
    typedef uint8_t (__fastcall *PFN_VehSnap)(Bf1Addr, Bf1Addr);
    ok = ((PFN_VehSnap)(g_mod + g_off->fn_vehicle_snap))(entity, snapshot_out);
  }
  if (ok && fn_cb && snapshot_out) {
    const char *model = (const char *)(snapshot_out + 0x80u);
    if (!fn_cb(entity, snapshot_out, model, ud)) {
      return 0u;
    }
  }
  return ok;
}

static uint8_t __fastcall detour_move_steer(uint32_t bot_slot, const Bf1Vec3 *bot_pos,
                                            float dt, Bf1MoveCmd *cmd) {
  if (bf1_detour_nav_steer_bot(bot_slot, bot_pos, dt, cmd)) {
    return 1u;
  }
  if (g_mod && g_off->fn_move_steer) {
    typedef uint8_t (__fastcall *PFN_MoveSteer)(uint32_t, const Bf1Vec3 *, float, Bf1MoveCmd *);
    return ((PFN_MoveSteer)(g_mod + g_off->fn_move_steer))(bot_slot, bot_pos, dt, cmd);
  }
  return 0u;
}

static uint32_t find_unique_callsite(Bf1Addr mod, uint32_t target_rva) {
  if (!mod || !target_rva) return 0u;
  IMAGE_DOS_HEADER dos;
  IMAGE_NT_HEADERS64 nt;
  if (!bf1_hal_read_mem(mod, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
      dos.e_lfanew <= 0 || dos.e_lfanew > 0x10000) {
    return 0u;
  }
  if (!bf1_hal_read_mem(mod + (Bf1Addr)dos.e_lfanew, &nt, sizeof(nt)) ||
      nt.Signature != IMAGE_NT_SIGNATURE) {
    return 0u;
  }
  uint16_t nsec = nt.FileHeader.NumberOfSections;
  if (nsec == 0 || nsec > 64) return 0u;
  Bf1Addr sec_base = mod + (Bf1Addr)dos.e_lfanew + sizeof(DWORD) +
                     sizeof(IMAGE_FILE_HEADER) + nt.FileHeader.SizeOfOptionalHeader;
  for (uint16_t s = 0; s < nsec; ++s) {
    IMAGE_SECTION_HEADER sh;
    if (!bf1_hal_read_mem(sec_base + (Bf1Addr)s * sizeof(sh), &sh, sizeof(sh))) continue;
    if ((sh.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
    uint32_t va = sh.VirtualAddress;
    uint32_t sz = sh.Misc.VirtualSize ? sh.Misc.VirtualSize : sh.SizeOfRawData;
    if (sz < 5 || sz > 0x2000000u) continue;
    const uint8_t *code = (const uint8_t *)(uintptr_t)(mod + (Bf1Addr)va);
    for (uint32_t i = 0; i + 5 <= sz; ++i) {
      if (code[i] == 0xe8u) {
        int32_t rel = 0;
        memcpy(&rel, code + i + 1, sizeof(rel));
        if ((int64_t)(va + i) + 5 + (int64_t)rel == (int64_t)target_rva) {
          return va + i;
        }
      }
    }
  }
  return 0u;
}

bool bf1_hal_install_mod_hooks(void) {
  if (!g_mod || g_off->version == BF1_MOD_UNKNOWN) return false;
  bf1_hook_table_init(&g_mod_hooks, g_mod);
  if (g_off->callsite_combat_scan && g_off->fn_combat_scan) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_SCAN",
                                g_off->callsite_combat_scan, g_off->fn_combat_scan,
                                (Bf1Addr)&detour_combat_scan);
  }
  if (g_off->callsite_raycast && g_off->fn_raycast) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_RAY",
                                g_off->callsite_raycast, g_off->fn_raycast,
                                (Bf1Addr)&detour_raycast);
  }
  if (g_off->callsite_nav_init && g_off->fn_nav_init) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_NAV_INIT",
                                g_off->callsite_nav_init, g_off->fn_nav_init,
                                (Bf1Addr)&detour_nav_init);
  }
  if (g_off->callsite_nav_step && g_off->fn_nav_step) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_NAV_STEP",
                                g_off->callsite_nav_step, g_off->fn_nav_step,
                                (Bf1Addr)&detour_nav_step);
  }
  if (g_off->callsite_veh_nav_init && g_off->fn_nav_init) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_VEH_NAV_INIT",
                                g_off->callsite_veh_nav_init, g_off->fn_nav_init,
                                (Bf1Addr)&detour_veh_nav_init);
  }
  if (g_off->callsite_veh_nav_step && g_off->fn_nav_step) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_VEH_NAV_STEP",
                                g_off->callsite_veh_nav_step, g_off->fn_nav_step,
                                (Bf1Addr)&detour_veh_nav_step);
  }
  if (g_off->callsite_obj_goal && g_off->fn_obj_goal) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_OBJ_GOAL",
                                g_off->callsite_obj_goal, g_off->fn_obj_goal,
                                (Bf1Addr)&detour_obj_goal);
  }
  if (g_off->callsite_supply_begin && g_off->fn_supply_begin) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_SUPPLY_BEGIN",
                                g_off->callsite_supply_begin, g_off->fn_supply_begin,
                                (Bf1Addr)&detour_supply_begin);
  }
  if (g_off->callsite_tank_claim && g_off->fn_tank_claim) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_TANK_CLAIM",
                                g_off->callsite_tank_claim, g_off->fn_tank_claim,
                                (Bf1Addr)&detour_tank_claim);
  }
  if (g_off->callsite_board_snap_a && g_off->fn_vehicle_snap) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_BOARD_SNAP_A",
                                g_off->callsite_board_snap_a, g_off->fn_vehicle_snap,
                                (Bf1Addr)&detour_board_snapshot);
  }
  if (g_off->callsite_board_snap_b && g_off->fn_vehicle_snap) {
    bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_BOARD_SNAP_B",
                                g_off->callsite_board_snap_b, g_off->fn_vehicle_snap,
                                (Bf1Addr)&detour_board_snapshot);
  }
  if (g_off->fn_move_steer) {
    uint32_t steer_site = find_unique_callsite(g_mod, g_off->fn_move_steer);
    if (steer_site) {
      bf1_hook_table_add_callsite(&g_mod_hooks, "MOD_MOVE_STEER",
                                  steer_site, g_off->fn_move_steer,
                                  (Bf1Addr)&detour_move_steer);
    }
  }
  if (g_mod_hooks.count == 0) return false;
  return bf1_hook_table_install_all(&g_mod_hooks);
}

unsigned bf1_hal_verify_hooks(void) {
  return bf1_hook_table_verify_intact(&g_mod_hooks);
}

/* ================= Time, Tick & World ================= */

Bf1Addr bf1_hal_game_context(void) {
  return g_game ? bf1_hal_read_ptr(g_game + BF1_RVA_GAME_CONTEXT) : 0;
}

Bf1Addr bf1_hal_server_world(void) {
  return g_game ? bf1_hal_read_ptr(g_game + BF1_RVA_SERVER_WORLD) : 0;
}

double bf1_hal_sim_time(void) {
  if (!g_game) return 0.0;
  typedef double (__fastcall *PFN_SimTime)(void);
  return ((PFN_SimTime)(g_game + BF1_RVA_FN_SIMULATION_TIME))();
}

uint64_t bf1_hal_tick(void) {
  if (!g_mod || !g_off->tick_counter) return 0;
  return __atomic_load_n((const uint64_t *)(g_mod + g_off->tick_counter), __ATOMIC_RELAXED);
}

uint32_t bf1_hal_generation(void) {
  if (!g_mod || !g_off->generation) return 0;
  return __atomic_load_n((const uint32_t *)(g_mod + g_off->generation), __ATOMIC_RELAXED);
}

/* ================= Input (EntryInputState) ================= */

Bf1Addr bf1_hal_input_buf(uint32_t bot_slot) {
  if (!g_mod || !g_off->entry_input_buf || bot_slot >= BF1_MAX_BOTS) return 0;
  return g_mod + g_off->entry_input_buf + (Bf1Addr)bot_slot * BF1_ENTRY_STRIDE;
}

void bf1_hal_input_clear(uint32_t bot_slot) {
  Bf1Addr entry = bf1_hal_input_buf(bot_slot);
  if (!g_game || !entry) return;
  typedef void (__fastcall *PFN_Clear)(Bf1Addr);
  ((PFN_Clear)(g_game + BF1_RVA_FN_CLEAR_INPUT))(entry);
}

void bf1_hal_input_set_analog(uint32_t bot_slot, uint32_t eia_hash, float value) {
  Bf1Addr entry = bf1_hal_input_buf(bot_slot);
  if (!g_game || !entry) return;
  typedef void (__fastcall *PFN_Enable)(Bf1Addr, uint32_t, int);
  typedef void (__fastcall *PFN_Analog)(Bf1Addr, uint32_t, float);
  ((PFN_Enable)(g_game + BF1_RVA_FN_ENABLE_ACTION))(entry, eia_hash, 1);
  ((PFN_Analog)(g_game + BF1_RVA_FN_SET_ANALOG))(entry, eia_hash, value);
}

void bf1_hal_input_set_bool(uint32_t bot_slot, uint32_t eia_hash, bool pressed) {
  Bf1Addr entry = bf1_hal_input_buf(bot_slot);
  if (!g_game || !entry) return;
  typedef void (__fastcall *PFN_Enable)(Bf1Addr, uint32_t, int);
  typedef void (__fastcall *PFN_Bool)(Bf1Addr, uint32_t, uint8_t);
  ((PFN_Enable)(g_game + BF1_RVA_FN_ENABLE_ACTION))(entry, eia_hash, 1);
  ((PFN_Bool)(g_game + BF1_RVA_FN_SET_BOOLEAN))(entry, eia_hash, pressed ? 1u : 0u);
}

float bf1_hal_input_read(uint32_t bot_slot, uint32_t eia_hash) {
  Bf1Addr entry = bf1_hal_input_buf(bot_slot);
  if (!g_game || !entry) return 0.0f;
  typedef float (__fastcall *PFN_Read)(Bf1Addr, uint32_t);
  return ((PFN_Read)(g_game + BF1_RVA_FN_READ_INPUT_STATE))(entry, eia_hash);
}

bool bf1_hal_input_set_view(uint32_t bot_slot, float yaw, float pitch) {
  Bf1Addr entry = bf1_hal_input_buf(bot_slot);
  if (!entry || !isfinite(yaw) || !isfinite(pitch)) return false;
  *(uint32_t *)(entry + 0x4d0u) |= 1u;
  *(uint8_t  *)(entry + 0x4dcu) &= 0xfcu;
  *(float    *)(entry + BF1_OFF_ENTRY_YAW)   = yaw;
  *(float    *)(entry + BF1_OFF_ENTRY_PITCH) = pitch;
  return true;
}

bool bf1_hal_input_get_view(uint32_t bot_slot, float *out_yaw, float *out_pitch) {
  Bf1Addr entry = bf1_hal_input_buf(bot_slot);
  if (!entry) return false;
  if (out_yaw)   *out_yaw   = bf1_hal_read_f32(entry + BF1_OFF_ENTRY_YAW);
  if (out_pitch) *out_pitch = bf1_hal_read_f32(entry + BF1_OFF_ENTRY_PITCH);
  return true;
}

void bf1_hal_player_single_step(Bf1Addr server_player) {
  if (!g_game || !server_player) return;
  typedef void (__fastcall *PFN_Step)(Bf1Addr);
  ((PFN_Step)(g_game + BF1_RVA_FN_PLAYER_SINGLE_STEP))(server_player);
}

/* ================= Infantry Pose & Special Actions ================= */

Bf1Pose bf1_hal_get_pose(Bf1Addr physics_comp) {
  if (!g_game || !physics_comp) return BF1_POSE_INVALID;
  typedef int32_t (__fastcall *PFN_Pose)(Bf1Addr);
  int32_t p = ((PFN_Pose)(g_game + BF1_RVA_FN_INFANTRY_POSE))(physics_comp);
  if (p < 0 || p > 2) return BF1_POSE_INVALID;
  return (Bf1Pose)p;
}

bool bf1_hal_request_pose(Bf1Addr physics_comp, Bf1Pose target_pose) {
  if (!g_game || !physics_comp || target_pose < 0 || target_pose > 2) return false;
  typedef uint8_t (__fastcall *PFN_PoseReq)(Bf1Addr, uint32_t, int, int, int);
  return ((PFN_PoseReq)(g_game + BF1_RVA_FN_INFANTRY_POSE_REQUEST))(
             physics_comp, (uint32_t)target_pose, 0, 0, 1) != 0;
}

void bf1_hal_set_gasmask(Bf1Addr soldier_or_comp, bool equip) {
  if (!g_game || !soldier_or_comp) return;
  typedef void (__fastcall *PFN_GasMask)(Bf1Addr, uint8_t);
  ((PFN_GasMask)(g_game + BF1_RVA_FN_GASMASK_SET_STATE))(soldier_or_comp, equip ? 1u : 0u);
}

bool bf1_hal_charge_can_start(Bf1Addr soldier_or_comp) {
  if (!g_game || !soldier_or_comp) return false;
  typedef uint8_t (__fastcall *PFN_ChargeCan)(Bf1Addr);
  return ((PFN_ChargeCan)(g_game + BF1_RVA_FN_CHARGE_CAN_START))(soldier_or_comp) != 0;
}

void bf1_hal_door_interact(Bf1Addr door_entity, bool inward) {
  if (!g_game || !door_entity) return;
  typedef void (__fastcall *PFN_Door)(Bf1Addr);
  uint32_t rva = inward ? BF1_RVA_FN_DOOR_IN : BF1_RVA_FN_DOOR_OUT;
  ((PFN_Door)(g_game + rva))(door_entity);
}

/* ================= Soldier, Health, Weapon & Physics ================= */

bool bf1_hal_get_soldier_hp(Bf1Addr soldier_body, float *out_hp) {
  if (!g_game || !soldier_body || !out_hp) return false;
  Bf1Addr hc = bf1_hal_read_ptr(soldier_body + BF1_OFF_SOLDIER_HEALTH_COMP);
  if (!hc) return false;
  if (bf1_hal_read_ptr(hc) != g_game + BF1_RVA_VT_SOLDIER_HEALTH) return false;
  *out_hp = bf1_hal_read_f32(hc + BF1_OFF_HEALTH_CURRENT_HP);
  return true;
}

Bf1Addr bf1_hal_get_active_weapon(Bf1Addr soldier_body) {
  if (!g_game || !soldier_body) return 0;
  typedef Bf1Addr (__fastcall *PFN_ActiveWep)(Bf1Addr);
  return ((PFN_ActiveWep)(g_game + BF1_RVA_FN_ACTIVE_WEAPON))(soldier_body);
}

bool bf1_hal_weapon_can_fire(Bf1Addr weapon_ptr) {
  if (!g_game || !weapon_ptr) return false;
  typedef uint8_t (__fastcall *PFN_CanFire)(Bf1Addr);
  return ((PFN_CanFire)(g_game + BF1_RVA_FN_WEAPON_CAN_FIRE))(weapon_ptr) != 0;
}

bool bf1_hal_get_character_origin(Bf1Addr soldier_body, Bf1Vec3 *out_pos) {
  if (!g_game || !soldier_body || !out_pos) return false;
  Bf1Vec4 tmp = {0};
  typedef void (__fastcall *PFN_Origin)(Bf1Addr, Bf1Vec4 *);
  ((PFN_Origin)(g_game + BF1_RVA_FN_CHARACTER_ORIGIN))(soldier_body, &tmp);
  out_pos->x = tmp.x;
  out_pos->y = tmp.y;
  out_pos->z = tmp.z;
  return isfinite(tmp.x) && isfinite(tmp.y) && isfinite(tmp.z);
}

bool bf1_hal_get_entity_transform(Bf1Addr entity, Bf1Mat4 *out_mat) {
  if (!g_game || !entity || !out_mat) return false;
  memset(out_mat, 0, sizeof(*out_mat));
  typedef void (__fastcall *PFN_Xform)(Bf1Addr, Bf1Mat4 *);
  ((PFN_Xform)(g_game + BF1_RVA_FN_ENTITY_WORLD_TRANSFORM))(entity, out_mat);
  return true;
}

bool bf1_hal_get_velocity(Bf1Addr physics_comp, Bf1Vec3 *out_vel) {
  if (!g_game || !physics_comp || !out_vel) return false;
  Bf1Vec4 tmp = {0};
  typedef void (__fastcall *PFN_Vel)(Bf1Addr, Bf1Vec4 *);
  ((PFN_Vel)(g_game + BF1_RVA_FN_PHYSICS_VELOCITY))(physics_comp, &tmp);
  out_vel->x = tmp.x;
  out_vel->y = tmp.y;
  out_vel->z = tmp.z;
  return isfinite(tmp.x) && isfinite(tmp.y) && isfinite(tmp.z);
}

/* ================= Spatial, Capture & Combat Area ================= */

bool bf1_hal_capture_contains(Bf1Addr capture_entity, const Bf1Vec3 *pos) {
  if (!g_game || !capture_entity || !pos) return false;
  float pos4[4] = { pos->x, pos->y, pos->z, 1.0f };
  typedef uint8_t (__fastcall *PFN_CapContains)(Bf1Addr, const float *, int, int);
  return ((PFN_CapContains)(g_game + BF1_RVA_FN_CAPTURE_CONTAINS))(
             capture_entity, pos4, 0, 0) != 0;
}

uint32_t bf1_hal_capture_owner(Bf1Addr capture_entity) {
  if (!g_game || !capture_entity) return 0;
  typedef uint32_t (__fastcall *PFN_CapOwner)(Bf1Addr);
  return ((PFN_CapOwner)(g_game + BF1_RVA_FN_CAPTURE_OWNER_TEAM))(capture_entity);
}

bool bf1_hal_capture_transform(Bf1Addr capture_entity, Bf1Mat4 *out_mat) {
  if (!g_game || !capture_entity || !out_mat) return false;
  memset(out_mat, 0, sizeof(*out_mat));
  typedef void (__fastcall *PFN_CapXform)(Bf1Addr, Bf1Mat4 *);
  ((PFN_CapXform)(g_game + BF1_RVA_FN_CAPTURE_TRANSFORM))(capture_entity, out_mat);
  return true;
}

bool bf1_hal_in_combat_area(uint32_t team_id, const Bf1Vec3 *pos) {
  if (!g_game || !pos) return false;
  Bf1Addr world = bf1_hal_server_world();
  if (!world) return false;
  float pos4[4] = { pos->x, pos->y, pos->z, 0.0f };
  typedef uint8_t (__fastcall *PFN_CombatArea)(const float *, uint32_t, uint8_t, Bf1Addr);
  return ((PFN_CombatArea)(g_game + BF1_RVA_FN_TEAM_COMBAT_AREA_QUERY))(
             pos4, team_id, 1u, world) != 0;
}

bool bf1_hal_player_outside_combat(Bf1Addr server_player) {
  if (!g_game || !server_player) return false;
  typedef uint8_t (__fastcall *PFN_Outside)(Bf1Addr);
  return ((PFN_Outside)(g_game + BF1_RVA_FN_PLAYER_OUTSIDE_COMBAT))(server_player) != 0;
}

/* ================= Entity Iteration ================= */

Bf1EntityIter bf1_hal_iter_begin(uint32_t type_info_rva) {
  Bf1EntityIter it;
  memset(&it, 0, sizeof(it));
  if (!g_game || !type_info_rva) return it;
  Bf1Addr world = bf1_hal_server_world();
  if (!world) return it;
  typedef Bf1Addr (__fastcall *PFN_IterInfo)(Bf1Addr, Bf1Addr);
  Bf1Addr info = ((PFN_IterInfo)(g_game + BF1_RVA_FN_ENTITY_ITER_INFO))(
      g_game + type_info_rva, world);
  if (!info) return it;
  it.cursor[0] = info;
  it.valid = true;
  return it;
}

Bf1Addr bf1_hal_iter_next(Bf1EntityIter *iter) {
  if (!g_game || !iter || !iter->valid) return 0;
  typedef Bf1Addr (__fastcall *PFN_IterNext)(Bf1Addr *);
  Bf1Addr node = ((PFN_IterNext)(g_game + BF1_RVA_FN_ENTITY_ITER_NEXT88))(iter->cursor);
  if (!node) iter->valid = false;
  return node;
}

/* ================= Squad & Vehicle ================= */

bool bf1_hal_squad_order_submit(uint32_t team_id, uint32_t squad_id, Bf1Addr objective_or_0) {
  if (!g_game || team_id < 1 || team_id > 2 || squad_id < 1 || squad_id > 32) return false;
  uint32_t t = team_id;
  uint32_t s = squad_id;
  typedef uint8_t (__fastcall *PFN_SquadOrder)(Bf1Addr, uint32_t *, uint32_t *, Bf1Addr);
  return ((PFN_SquadOrder)(g_game + BF1_RVA_FN_SQUAD_ORDER_SUBMIT))(
             g_game + BF1_RVA_SQUAD_MANAGER, &t, &s, objective_or_0) != 0;
}

bool bf1_hal_vehicle_enter(Bf1Addr server_player, Bf1Addr vehicle_entity, int32_t seat_index) {
  if (!g_game || !server_player || !vehicle_entity) return false;
  typedef uint8_t (__fastcall *PFN_VehEnter)(Bf1Addr, Bf1Addr, int32_t);
  return ((PFN_VehEnter)(g_game + BF1_RVA_FN_VEHICLE_ENTER))(
             server_player, vehicle_entity, seat_index) != 0;
}

bool bf1_hal_vehicle_entry_eligible(Bf1Addr server_player, Bf1Addr vehicle_entity, int32_t seat_index) {
  if (!g_game || !server_player || !vehicle_entity) return false;
  typedef uint8_t (__fastcall *PFN_VehElig)(Bf1Addr, Bf1Addr, int32_t);
  return ((PFN_VehElig)(g_game + BF1_RVA_FN_VEHICLE_ENTRY_ELIGIBLE))(
             server_player, vehicle_entity, seat_index) != 0;
}

uint32_t bf1_hal_fixed_weapon_kind(const char *model_name) {
  if (!g_mod || !g_off->fn_fixed_kind || !model_name || !model_name[0]) return 0u;
  typedef uint32_t (__fastcall *PFN_FixedKind)(const char *);
  return ((PFN_FixedKind)(g_mod + g_off->fn_fixed_kind))(model_name);
}

/* ================= Mod State Snapshots & Match Controls ================= */

uint32_t bf1_hal_read_soldiers(Bf1SoldierRow *out_rows, uint32_t max_rows) {
  if (!g_mod || !out_rows || max_rows == 0 ||
      !g_off->soldier_count || !g_off->soldier_rows) {
    return 0;
  }
  uint32_t count = bf1_hal_read_u32(g_mod + g_off->soldier_count);
  if (count == 0 || count > BF1_MAX_SOLDIERS) return 0;
  if (count > max_rows) count = max_rows;

  uint8_t raw[BF1_MAX_SOLDIERS][BF1_SOLDIER_STRIDE];
  if (!bf1_hal_read_mem(g_mod + g_off->soldier_rows, raw, (size_t)count * BF1_SOLDIER_STRIDE)) {
    return 0;
  }
  uint64_t local_id = g_off->local_player_id ? bf1_hal_read_u64(g_mod + g_off->local_player_id) : 0;

  for (uint32_t i = 0; i < count; ++i) {
    Bf1SoldierRow *dst = &out_rows[i];
    memset(dst, 0, sizeof(*dst));
    memcpy(&dst->player, raw[i] + 0x00, sizeof(dst->player));
    memcpy(&dst->body,   raw[i] + 0x08, sizeof(dst->body));
    memcpy(&dst->pos,    raw[i] + 0x10, sizeof(dst->pos));
    memcpy(&dst->team,   raw[i] + 0x1c, sizeof(dst->team));
    dst->alive = raw[i][0x20] != 0 ? 1u : 0u;
    if (dst->player) {
      bool is_bot = bf1_hal_is_bot_player(dst->player);
      dst->is_bot = is_bot ? 1u : 0u;
      if (local_id) {
        dst->is_local = (bf1_hal_read_u64(dst->player + BF1_OFF_PLAYER_IDENTITY) == local_id) ? 1u : 0u;
      } else {
        dst->is_local = (!is_bot) ? 1u : 0u;
      }
    }
  }
  return count;
}

bool bf1_hal_read_combat(uint32_t bot_slot, Bf1CombatView *out_view) {
  if (!g_mod || !out_view || !g_off->combat_table || bot_slot >= BF1_MAX_BOTS) return false;
  uint8_t raw[BF1_COMBAT_STRIDE];
  Bf1Addr base = g_mod + g_off->combat_table + (Bf1Addr)bot_slot * BF1_COMBAT_STRIDE;
  if (!bf1_hal_read_mem(base, raw, sizeof(raw))) return false;
  memset(out_view, 0, sizeof(*out_view));
  memcpy(&out_view->target_player,  raw + 0x000, sizeof(out_view->target_player));
  memcpy(&out_view->target_body,    raw + 0x008, sizeof(out_view->target_body));
  memcpy(&out_view->last_seen_tick, raw + 0x050, sizeof(out_view->last_seen_tick));
  out_view->target_visible = raw[0x05c];
  memcpy(&out_view->last_known_pos, raw + 0x150, sizeof(out_view->last_known_pos));
  memcpy(&out_view->memory_timer,   raw + 0x168, sizeof(out_view->memory_timer));
  out_view->fire_allowed = raw[0x1f0];
  out_view->is_firing    = raw[0x1f2];
  return true;
}

bool bf1_hal_write_combat_last_seen(uint32_t bot_slot, uint64_t tick) {
  if (!g_mod || !g_off->combat_table || bot_slot >= BF1_MAX_BOTS) return false;
  Bf1Addr field = g_mod + g_off->combat_table + (Bf1Addr)bot_slot * BF1_COMBAT_STRIDE + 0x50u;
  *(uint64_t *)field = tick;
  return true;
}

bool bf1_hal_clear_combat_state(uint32_t bot_slot) {
  if (!g_mod || !g_off->combat_table || bot_slot >= BF1_MAX_BOTS) return false;
  Bf1Addr row = g_mod + g_off->combat_table + (Bf1Addr)bot_slot * BF1_COMBAT_STRIDE;
  *(Bf1Addr *)(row + 0x000u)  = 0;
  *(Bf1Addr *)(row + 0x008u)  = 0;
  *(uint8_t *)(row + 0x05cu)  = 0;
  *(uint8_t *)(row + 0x1f0u)  = 0;
  *(uint8_t *)(row + 0x1f2u)  = 0;
  return true;
}

uint32_t bf1_hal_read_objectives(Bf1ObjectiveView *out_objs, uint32_t max_objs) {
  if (!g_mod || !out_objs || max_objs == 0 || !g_off->objectives_table) return 0;
  uint32_t limit = max_objs < BF1_MAX_OBJECTIVES ? max_objs : BF1_MAX_OBJECTIVES;
  uint32_t out_n = 0;
  for (uint32_t i = 0; i < limit; ++i) {
    Bf1Addr row = g_mod + g_off->objectives_table + (Bf1Addr)i * BF1_OBJ_STRIDE;
    Bf1Addr ent = bf1_hal_read_ptr(row);
    if (!ent) break;
    Bf1ObjectiveView *o = &out_objs[out_n++];
    memset(o, 0, sizeof(*o));
    o->entity      = ent;
    o->owner_team  = bf1_hal_read_u32(ent + BF1_OFF_CAPTURE_OWNER_TEAM);
    o->state_flags = bf1_hal_read_u32(ent + BF1_OFF_CAPTURE_STATE_FLAGS);
    if (g_off->objective_pressure) {
      o->enemy_pressure = bf1_hal_read_u32(g_mod + g_off->objective_pressure + (Bf1Addr)i * 4u);
    }
    Bf1Mat4 mat;
    if (bf1_hal_capture_transform(ent, &mat)) {
      o->pos.x = mat.rows[3].x;
      o->pos.y = mat.rows[3].y;
      o->pos.z = mat.rows[3].z;
    }
  }
  return out_n;
}

bool bf1_hal_read_navgrid(Bf1Addr grid_ptr, Bf1NavGridView *out_view) {
  if (!grid_ptr || !out_view) return false;
  uint8_t hdr[0x80];
  if (!bf1_hal_read_mem(grid_ptr, hdr, sizeof(hdr))) return false;
  memset(out_view, 0, sizeof(*out_view));
  out_view->grid_ptr = grid_ptr;
  memcpy(&out_view->origin_x,        hdr + 0x20, sizeof(float));
  memcpy(&out_view->origin_z,        hdr + 0x24, sizeof(float));
  memcpy(&out_view->cell_size,       hdr + 0x28, sizeof(float));
  memcpy(&out_view->width,           hdr + 0x2c, sizeof(int32_t));
  memcpy(&out_view->height,          hdr + 0x30, sizeof(int32_t));
  memcpy(&out_view->node_y,          hdr + 0x38, sizeof(void *));
  memcpy(&out_view->node_flags,      hdr + 0x40, sizeof(void *));
  memcpy(&out_view->walk_edge_mask,  hdr + 0x48, sizeof(void *));
  memcpy(&out_view->climb_mask,      hdr + 0x50, sizeof(void *));
  memcpy(&out_view->serial,          hdr + 0x70, sizeof(uint32_t));
  memcpy(&out_view->edge_block_mask, hdr + 0x78, sizeof(void *));
  return out_view->width > 0 && out_view->height > 0 && out_view->cell_size > 0.0f;
}

uint32_t bf1_hal_get_match_mode(void) {
  if (!g_mod || !g_off->match_mode) return 0;
  return bf1_hal_read_u32(g_mod + g_off->match_mode);
}

bool bf1_hal_get_ops_tickets(int32_t *out_tickets) {
  if (!g_game || !g_mod || !out_tickets || !g_off->ticket_entity) return false;
  Bf1Addr tc = bf1_hal_read_ptr(g_mod + g_off->ticket_entity);
  if (!tc) return false;
  if (bf1_hal_read_ptr(tc) != g_game + BF1_RVA_VT_TICKET_COUNTER) return false;
  *out_tickets = bf1_hal_read_i32(tc + BF1_OFF_TICKET_CURRENT);
  return true;
}

uint32_t bf1_hal_get_ops_battalion(void) {
  if (!g_mod || !g_off->fn_battalion) return 0;
  typedef uint32_t (__fastcall *PFN_Battalion)(void);
  return ((PFN_Battalion)(g_mod + g_off->fn_battalion))();
}

uint32_t bf1_hal_get_bot_count(void) {
  if (!g_mod || !g_off->bot_current_count) return 0;
  return bf1_hal_read_u32(g_mod + g_off->bot_current_count);
}

bool bf1_hal_set_target_bot_count(uint32_t target_count) {
  if (!g_mod || target_count > BF1_MAX_BOTS ||
      !g_off->bot_target_count_a || !g_off->bot_target_count_b) {
    return false;
  }
  SRWLOCK *lk = g_off->bot_count_lock ? (SRWLOCK *)(g_mod + g_off->bot_count_lock) : NULL;
  if (lk) AcquireSRWLockExclusive(lk);
  *(uint32_t *)(g_mod + g_off->bot_target_count_a) = target_count;
  *(uint32_t *)(g_mod + g_off->bot_target_count_b) = target_count;
  if (lk) ReleaseSRWLockExclusive(lk);
  return true;
}
