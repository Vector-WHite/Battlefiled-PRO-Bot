/* The offline mod owns these server players. Its deployment planner asks the
   engine for permission before choosing infantry, squad or vehicle spawns. */
enum BotSpawnStage { BOT_UNTRACKED, BOT_ALIVE, BOT_DOWN, BOT_DETACHED, BOT_WAITING };
typedef struct {
  Addr player, body, world;
  unsigned life, generation, team;
  enum BotSpawnStage stage;
  ULONGLONG since;
} BotRespawn;

/* The creator and the body-detach path both check index < 0xfe. The 255th
   server roster position is available to the local player. */
enum { RESPAWN_BOT_LIMIT=254 };
static BotRespawn bot_respawns[RESPAWN_BOT_LIMIT];
static SRWLOCK respawn_lock=SRWLOCK_INIT;
static unsigned bot_extra_ms;
static unsigned bot_respawn_mask;
static Addr respawn_round;
static unsigned respawn_round_generation, respawn_phase;
typedef void (*RespawnLog)(const char *, ...);

static unsigned respawn_extra_millis(const WCHAR *ini) {
  return 1000u*profile_uint_setting(ini,L"respawn",L"bot_extra_seconds",0,86400);
}

static bool respawn_holder(unsigned bot, Addr player, unsigned team) {
  return bot<RESPAWN_BOT_LIMIT && player && playing_team(team) && owned_bot(player,team)==(int)bot;
}

static void respawn_bind_life(unsigned bot, Addr player, Addr body, unsigned life) {
  BotRespawn *ticket=&bot_respawns[bot];
  *ticket=(BotRespawn){0};
  unsigned team=spot_int(player+0x1c34);
  Addr world=spot_ptr(spot_game+SERVER_WORLD);
  if (life && body && world && respawn_holder(bot,player,team) && spot_ptr(player+0x1d18)==body)
    *ticket=(BotRespawn){.player=player,.body=body,.world=world,.life=life,.team=team,
      .generation=spot_int(p1_mod+MOD_GENERATION),.stage=BOT_ALIVE};
}

/* The native frame has validated the soldier and its health module before
   reading HP. A positive sample also cancels a ticket for an in-place revive. */
static float respawn_health(Addr field, unsigned bot, Addr player, Addr body) {
  float hp=((float (*)(Addr))(p1_mod+0x40e50))(field);
  if (bot>=RESPAWN_BOT_LIMIT || !isfinite(hp)) return hp;
  AcquireSRWLockExclusive(&respawn_lock);
  BotRespawn *ticket=&bot_respawns[bot];
  bool same=ticket->body==body && ticket->player==player;
  if (hp>0) {
    if (!same || ticket->stage!=BOT_ALIVE)
      respawn_bind_life(bot,player,body,spot_int(p1_mod+0xebf410+4*bot));
  } else if (same && ticket->stage==BOT_ALIVE) {
    float verified;
    if (spot_read(field,&verified,sizeof(verified)) && isfinite(verified) && verified<=0 &&
        spot_ptr(player+0x1d18)==body) ticket->stage=BOT_DOWN;
  }
  ReleaseSRWLockExclusive(&respawn_lock);
  return hp;
}

/* Instant deaths may remove the body before its next bot input update. This
   stock notification follows an actual transition from positive to zero HP. */
static void respawn_kill(const char *fmt, int shooter, int victim, Addr body) {
  if ((unsigned)victim<RESPAWN_BOT_LIMIT && body) {
    AcquireSRWLockExclusive(&respawn_lock);
    BotRespawn *ticket=&bot_respawns[victim];
    if (ticket->stage==BOT_ALIVE && ticket->body==body &&
        spot_ptr(p1_mod+0xbb1c00+8*(unsigned)victim)==ticket->player) ticket->stage=BOT_DOWN;
    ReleaseSRWLockExclusive(&respawn_lock);
  }
  ((RespawnLog)(p1_mod+0xc57e0))(fmt,shooter,victim,(void *)body);
}

static void respawn_revive(const char *fmt, unsigned bot, unsigned life, Addr body, unsigned single,
                           unsigned transitioned, Addr state_rva, double hp) {
  if (transitioned && bot<RESPAWN_BOT_LIMIT) {
    AcquireSRWLockExclusive(&respawn_lock);
    BotRespawn *ticket=&bot_respawns[bot];
    if (ticket->body==body && ticket->life==life) ticket->stage=BOT_ALIVE;
    ReleaseSRWLockExclusive(&respawn_lock);
  }
  ((RespawnLog)(p1_mod+0xc57e0))(fmt,bot,life,(void *)body,single,transitioned,(unsigned long long)state_rva,hp);
}

/* The original tracker logs before it writes its new body pointer. The life
   number advances for each non-null body, including a reused address. */
static void respawn_body_change(const char *fmt, unsigned bot, Addr body, unsigned life, Addr vtable) {
  if (bot<RESPAWN_BOT_LIMIT) {
    AcquireSRWLockExclusive(&respawn_lock);
    BotRespawn *ticket=&bot_respawns[bot];
    Addr player=spot_ptr(p1_mod+0xbb1c00+8*bot);
    if (body) respawn_bind_life(bot,player,body,life);
    else if (life && ticket->stage!=BOT_UNTRACKED) {
      Addr previous=spot_ptr(p1_mod+0xebd440+8*bot);
      Addr health=previous && spot_ptr(previous)==spot_game+SOLDIER_VT ? spot_ptr(previous+0x210) : 0;
      float hp;
      bool sampled=health && spot_ptr(health)==spot_game+SOLDIER_HP_VT &&
                   spot_read(health+0x20,&hp,sizeof(hp)) && isfinite(hp);
      if (previous && ticket->body==previous && ticket->player==player && ticket->life==life &&
          (sampled ? hp<=0 : ticket->stage==BOT_DOWN)) ticket->stage=BOT_DETACHED;
      else *ticket=(BotRespawn){0};
    } else *ticket=(BotRespawn){0};
    ReleaseSRWLockExclusive(&respawn_lock);
  }
  ((RespawnLog)(p1_mod+0xc57e0))(fmt,bot,(void *)body,life,(unsigned long long)vtable);
}

static void respawn_created(const char *fmt, unsigned bot, unsigned slot, unsigned team, unsigned extent) {
  if (bot<RESPAWN_BOT_LIMIT) {
    AcquireSRWLockExclusive(&respawn_lock);
    bot_respawns[bot]=(BotRespawn){0};
    ReleaseSRWLockExclusive(&respawn_lock);
  }
  ((RespawnLog)(p1_mod+0xc57e0))(fmt,bot,slot,team,extent);
}

static void respawn_round_phase(const char *fmt, Addr entity, unsigned generation, unsigned phase,
                                unsigned warmup, unsigned flags, double remaining) {
  AcquireSRWLockExclusive(&respawn_lock);
  if (entity!=respawn_round || generation!=respawn_round_generation || phase!=respawn_phase) {
    memset(bot_respawns,0,sizeof(bot_respawns));
    respawn_round=entity;
    respawn_round_generation=generation;
    respawn_phase=phase;
  }
  ReleaseSRWLockExclusive(&respawn_lock);
  ((RespawnLog)(p1_mod+0xc57e0))(fmt,(void *)entity,generation,phase,warmup,flags,remaining);
}

static unsigned respawn_bot_extra(unsigned bot) {
  if (!bot_extra_ms || !pro_bot_current((int)bot)) return bot_extra_ms;
  unsigned pct=pro_bots_stress ? PRO_STRESS_RESPAWN_EXTRA_PCT : PRO_BOT_RESPAWN_EXTRA_PCT;
  return (unsigned)((uint64_t)bot_extra_ms*pct/100);
}

typedef BYTE (*BotSpawnPermission)(Addr,Addr);
static BYTE respawn_apply_delay(BYTE allowed,Addr player,unsigned bot) {
  if (!allowed || bot>=RESPAWN_BOT_LIMIT) return allowed;
  AcquireSRWLockExclusive(&respawn_lock);
  BotRespawn *ticket=&bot_respawns[bot];
  if (ticket->stage==BOT_DETACHED || ticket->stage==BOT_WAITING) {
    if (ticket->player!=player || ticket->world!=spot_ptr(spot_game+SERVER_WORLD) ||
        ticket->generation!=spot_int(p1_mod+MOD_GENERATION) ||
        ticket->life!=spot_int(p1_mod+0xebf410+4*bot) || !respawn_holder(bot,player,ticket->team) ||
        spot_ptr(player+0x1d18)) *ticket=(BotRespawn){0};
    else {
      ULONGLONG now=GetTickCount64();
      if (ticket->stage==BOT_DETACHED) { ticket->stage=BOT_WAITING; ticket->since=now; }
      if (now-ticket->since<respawn_bot_extra(bot)) allowed=0;
    }
  }
  ReleaseSRWLockExclusive(&respawn_lock);
  return allowed;
}

static BYTE respawn_permission(Addr controller, Addr player, BotSpawnPermission permission, unsigned bot) {
  return respawn_apply_delay(permission(controller,player),player,bot);
}

#include "respawn_observer.inc"
enum { RESPAWN_EXTRA=1, RESPAWN_OBSERVE=2, RESPAWN_KILL_HOOK=1, RESPAWN_REVIVE_HOOK=2, RESPAWN_PERMISSION_HOOK=7 };
R2_DECL(respawn_health); R2_DECL(respawn_permission); R2_DECL(respawn_message); R2_DECL(respawn_syringe);
static GameplayHook bot_respawn_hooks[] = {
  {0x13225b,5,1,"\xe8\xf0\xeb\xf0\xff",R2_VENEER(respawn_health),(Addr)respawn_health,{0x132260},{0}},
  [RESPAWN_KILL_HOOK]={0x6af0c,5,RESPAWN_EXTRA|RESPAWN_OBSERVE,"\xe8\xcf\xa8\x05\x00",R2_VENEER(p1_call),(Addr)respawn_kill,{0x6af11},{0}},
  [RESPAWN_REVIVE_HOOK]={0x134533,5,RESPAWN_EXTRA|RESPAWN_OBSERVE,"\xe8\xa8\x12\xf9\xff",R2_VENEER(p1_call),(Addr)respawn_revive,{0x134538},{0}},
  {0x135d48,5,1,"\xe8\x93\xfa\xf8\xff",R2_VENEER(p1_call),(Addr)respawn_body_change,{0x135d4d},{0}},
  {0x149c1a,5,1,"\xe8\xc1\xbb\xf7\xff",R2_VENEER(p1_call),(Addr)respawn_created,{0x149c1f},{0}},
  {0x46514,5,1,"\xe8\xc7\xf2\x07\x00",R2_VENEER(p1_call),(Addr)respawn_round_phase,{0x46519},{0}},
  {0x59b24,5,1,"\xe8\xb7\xbc\x06\x00",R2_VENEER(p1_call),(Addr)respawn_round_phase,{0x59b29},{0}},
  [RESPAWN_PERMISSION_HOOK]={0x136160,5,RESPAWN_EXTRA|RESPAWN_OBSERVE,"\x41\xff\xd0\x84\xc0",R2_VENEER(respawn_permission),(Addr)respawn_permission,{0x136165},{0}},
  {0x1368b3,5,RESPAWN_OBSERVE,"\xe8\x18\xa5\xf0\xff",R2_VENEER(respawn_message),(Addr)observer_dispatch,{0x1368b8},{0}},
  {0xa6413,9,RESPAWN_OBSERVE,"\x44\x0f\x28\x8c\x24\xa0\x00\x00\x00",R2_VENEER(respawn_syringe),(Addr)observer_syringe,{0xa641c},{0}}
};
#define BOT_RESPAWN_NHOOK (sizeof(bot_respawn_hooks)/sizeof(*bot_respawn_hooks))

static void respawn_callbacks(bool observe) {
  bot_respawn_hooks[RESPAWN_KILL_HOOK].fn=observe ? (Addr)observer_kill : (Addr)respawn_kill;
  bot_respawn_hooks[RESPAWN_REVIVE_HOOK].fn=observe ? (Addr)observer_revive : (Addr)respawn_revive;
  bot_respawn_hooks[RESPAWN_PERMISSION_HOOK].fn=observe ? (Addr)observer_permission : (Addr)respawn_permission;
}
