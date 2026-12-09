/* Called on the offline server's roster tick and the stock deployment / team paths. */
enum { P1_SEAT=1, P1_DEPLOY=2, P1_TEAM=4, P1_CLAIMS=8, P1_METRICS=16, P1_PRO_BOTS=32 };
static unsigned p1_features, deploy_grace_ms, team_match_limit;

/* The stock readers at 413e0 and 40dd0 range-check each address and use the
   mod's exception handler on unreadable memory. A valid read stays in-process. */
static Addr p1_read_ptr(Addr address) {
  return ((Addr (*)(Addr))(p1_mod+0x413e0))(address);
}
static unsigned p1_read_u32(Addr address) {
  return ((unsigned (*)(Addr))(p1_mod+0x40dd0))(address);
}

static bool playing_team(unsigned team) { return team==1 || team==2; }
static Addr local_player_id(Addr player) {
  if (!player) return 0;
  Addr id=p1_read_ptr(player+0x38);
  if (!id || (id>>8)==(UINT64_C(0x4246314400000000)>>8)) return 0;
  Addr local=__atomic_load_n((Addr *)(p1_mod+MOD_LOCAL_ID),__ATOMIC_RELAXED);
  if ((local && id!=local) || p1_read_ptr(player)!=spot_game+PLAYER_VT) return 0;
  if (!local && !((CrewPredicate)(p1_mod+0xde380))(player)) return 0;
  return id;
}
static bool local_identity(Addr player) { return local_player_id(player)!=0; }

/* The caller passes the server's slot array. Revalidate the cached slot on every use. */
static Addr roster_local(Addr roster, unsigned count, ULONGLONG now, Addr *identity) {
  static unsigned slot;
  static ULONGLONG next_scan;
  if (!roster || !count || count>255) return 0;
  Addr p=slot<count ? p1_read_ptr(roster+slot*sizeof(Addr)) : 0;
  Addr id=local_player_id(p);
  if (id && spot_int(p+0x1d08)==slot) { *identity=id; return p; }
  if (now<next_scan) return 0;
  next_scan=now+250;
  Addr players[255];
  if (!spot_read(roster,players,count*sizeof(Addr))) return 0;
  for (unsigned i=0;i<count;++i) {
    id=local_player_id(players[i]);
    if (id && spot_int(players[i]+0x1d08)==i) {
      slot=i;
      *identity=id;
      return players[i];
    }
  }
  return 0;
}

/* A bot's identity encodes its one-based index into the mod's owned roster. */
static int owned_bot(Addr p, unsigned team) {
  if (!p || p==UINTPTR_MAX || spot_ptr(p)!=spot_game+PLAYER_VT || spot_int(p+0x1c34)!=team) return -1;
  Addr id=spot_ptr(p+0x38);
  unsigned index=(unsigned)(id&255)-1;
  unsigned count=spot_int(p1_mod+0xbadc18);
  if ((id&~(Addr)255)!=UINT64_C(0x4246314400000000) || count>254 || index>=count ||
      spot_ptr(p1_mod+0xbb1c00+8*index)!=p) return -1;
  return (int)index;
}

typedef SHORT (WINAPI *KeyStateFn)(int);
typedef HWND (WINAPI *ForegroundFn)(void);
typedef DWORD (WINAPI *WindowProcessFn)(HWND,LPDWORD);
static KeyStateFn key_state;
static ForegroundFn foreground;
static WindowProcessFn window_process;
static void configure_seat_input(void) {
  HMODULE ui=GetModuleHandleW(L"user32.dll");
  if (!ui) return;
  key_state=(KeyStateFn)GetProcAddress(ui,"GetAsyncKeyState");
  foreground=(ForegroundFn)GetProcAddress(ui,"GetForegroundWindow");
  window_process=(WindowProcessFn)GetProcAddress(ui,"GetWindowThreadProcessId");
}

static bool seat_input_focused(void) {
  DWORD pid=0;
  if (!key_state) configure_seat_input();
  if (foreground && window_process && key_state) window_process(foreground(),&pid);
  return pid==GetCurrentProcessId();
}

/* Ignore held keys across focus, level and vehicle changes. F1 wins simultaneous presses. */
static unsigned seat_keys(Addr *active_vehicle) {
  static Addr previous_vehicle;
  static unsigned held;
  Addr vehicle=*active_vehicle;
  if (!vehicle || !seat_input_focused() || (key_state(VK_MENU)&0x8000) ||
      (key_state(VK_CONTROL)&0x8000) || (key_state(VK_SHIFT)&0x8000)) vehicle=0;
  *active_vehicle=vehicle;
  unsigned down=0;
  if (vehicle)
    for (int i=0;i<8;++i) if (key_state(VK_F1+i)&0x8000) down|=1u<<i;
  unsigned pressed=vehicle && vehicle==previous_vehicle ? down&~held : 0;
  held=down;
  previous_vehicle=vehicle;
  return pressed;
}

typedef struct {
  Addr player, vehicle, seats, bot;
  unsigned from, to,team;
  ULONGLONG expires, retry_at;
} SeatRequest;
static SeatRequest seat_request;
static SeatRequest mounted_yield;
static SRWLOCK mounted_yield_lock=SRWLOCK_INIT;
static Addr mounted_yield_bot;

static void clear_seat_request(void) {
  seat_request=(SeatRequest){0};
  __atomic_store_n(&mounted_yield_bot,0,__ATOMIC_RELEASE);
}

/* The first request comes from the roster tick. A full hull has no spare
   passenger seat. Retry only in this gunner's own native exit-input pass,
   and only while the same two occupants still hold their original seats. */
static BYTE mounted_player_yield(unsigned index,Addr bot,Addr vehicle,unsigned seat) {
  if (__atomic_load_n(&mounted_yield_bot,__ATOMIC_ACQUIRE)!=bot ||
      !TryAcquireSRWLockExclusive(&mounted_yield_lock)) return 0;
  SeatRequest *r=&mounted_yield;
  ULONGLONG now=GetTickCount64();
  bool request=__atomic_load_n(&mounted_yield_bot,__ATOMIC_RELAXED)==bot && r->bot==bot &&
    r->vehicle==vehicle && r->to==seat && now>=r->retry_at && now<r->expires;
  if (request) {
    CrewSnapshot v={.seats=p1_read_ptr(vehicle+0x1c0)};
    request=v.seats && v.seats==r->seats && owned_bot(bot,r->team)==(int)index &&
      local_identity(r->player) && p1_read_u32(r->player+0x1c34)==r->team &&
      p1_read_ptr(r->player+0x1d38)==vehicle && p1_read_u32(r->player+0x1d30)==r->from &&
      p1_read_ptr(bot+0x1d38)==vehicle && p1_read_u32(bot+0x1d30)==seat &&
      seat_occupant(&v,r->from)==r->player && seat_occupant(&v,seat)==bot;
    if (request) r->retry_at=now+350;
  }
  ReleaseSRWLockExclusive(&mounted_yield_lock);
  return request;
}

static void player_seat(Addr player, Addr vehicle, unsigned keys, ULONGLONG now) {
  SeatRequest *r=&seat_request;
  if (r->vehicle && (r->vehicle!=vehicle || r->player!=player || now>=r->expires)) clear_seat_request();
  if (!vehicle || (!keys && !r->vehicle)) return;
  /* The vehicle reader writes 0x160 bytes, including fields after CrewSnapshot. */
  union { CrewSnapshot crew; BYTE native[0x160]; } snapshot={0};
  CrewSnapshot *v=&snapshot.crew;
  unsigned team=spot_int(player+0x1c34), from=spot_int(player+0x1d30);
  if (!playing_team(team) || !seat_engine_ready() ||
      !((BYTE (*)(Addr,void *))(p1_mod+MOD_VEHICLE))(vehicle,&snapshot) ||
      v->entity!=vehicle || !v->seats || v->count>64 || from>=v->count ||
      seat_occupant(v,from)!=player || (r->vehicle && (r->seats!=v->seats || r->team!=team))) {
    clear_seat_request(); return;
  }
  if (keys) {
    clear_seat_request();
    unsigned to=(unsigned)__builtin_ctz(keys);
    if (to>=v->count || to==from) return;
    Addr bot=seat_occupant(v,to);
    int index=owned_bot(bot,team);
    if (index<0 || spot_ptr(bot+0x1d38)!=vehicle || spot_int(bot+0x1d30)!=to) return;
    *r=(SeatRequest){.player=player,.vehicle=vehicle,.seats=v->seats,.bot=bot,.from=from,.to=to,
                     .team=team,.expires=now+1200};
    /* An accepted seat move can take another tick to show up in both seats. */
    NativeSeatEnter enter=(NativeSeatEnter)(spot_game+0xd461d0);
    bool moved=false;
    for (unsigned i=1;i<v->count;++i) if (i!=to && seat_occupant(v,i)==0) {
      moved=enter(bot,vehicle,i)!=0 || seat_occupant(v,i)==bot;
      break;
    }
    if (seat_occupant(v,to)==bot) {
      AcquireSRWLockExclusive(&mounted_yield_lock);
      mounted_yield=*r;
      mounted_yield.retry_at=now+350;
      __atomic_store_n(&mounted_yield_bot,bot,__ATOMIC_RELEASE);
      ReleaseSRWLockExclusive(&mounted_yield_lock);
      if (!moved) ((void (*)(unsigned,unsigned))(p1_mod+0xa5820))((unsigned)index,0x5bdca916);
    }
  }
  if (r->to>=v->count) { clear_seat_request(); return; }
  Addr occupant=seat_occupant(v,r->to);
  if (from==r->from && occupant==r->bot) return;
  if (from==r->from && !occupant) {
    if (now<r->retry_at) return;
    r->retry_at=now+150;
    NativeSeatEnter enter=(NativeSeatEnter)(spot_game+0xd461d0);
    enter(player,vehicle,r->to);
    if (seat_occupant(v,r->to)==player && spot_ptr(player+0x1d38)==vehicle && spot_int(player+0x1d30)==r->to)
      plog("p1_seat from=%u to=%u confirmed=1",from,r->to);
    else return;
  }
  clear_seat_request();
}

#include "fixed_takeover.inc"

typedef struct { Addr point; ULONGLONG since; bool available, reported; } DeployPoint;
static DeployPoint deploy_points[64];
static unsigned deploy_team;
static Addr deploy_world;
static unsigned deploy_generation;
static ULONGLONG next_census;
static bool point_grace(DeployPoint *s, Addr point, bool available, ULONGLONG now) {
  if (s->point!=point || s->available!=available)
    *s=(DeployPoint){.point=point,.since=now,.available=available};
  return available && now-s->since<deploy_grace_ms;
}

enum { DEPLOY_ROWS=0xa00770, DEPLOY_STRIDE=0x310, DEPLOY_COUNT=0x901788 };
static DeployPoint *deploy_point(Addr point) {
  DeployPoint *empty=NULL;
  for (unsigned i=0;i<64;++i) {
    if (deploy_points[i].point==point) return &deploy_points[i];
    if (!empty && !deploy_points[i].point) empty=&deploy_points[i];
  }
  return empty;
}
static bool point_available(Addr point, BYTE enabled) {
  Addr handle, reservation;
  return enabled && spot_read(point+0x328,&handle,sizeof(handle)) &&
         (!handle || (spot_read(handle,&reservation,sizeof(reservation)) && !reservation));
}
static void observe_deploy(Addr world, unsigned generation, unsigned team, ULONGLONG now) {
  if (world!=deploy_world || generation!=deploy_generation || team!=deploy_team) {
    memset(deploy_points,0,sizeof(deploy_points));
    deploy_world=world; deploy_generation=generation; deploy_team=team; next_census=0;
  }
  if (!team || now<next_census) return;
  next_census=now+100;
  unsigned count=spot_int(p1_mod+DEPLOY_COUNT);
  if (count>64 || spot_int(p1_mod+0xa0cb70)!=generation) return;
  Addr current[64]={0};
  for (unsigned i=0;i<count;++i) {
    Addr row=p1_mod+DEPLOY_ROWS+i*DEPLOY_STRIDE, point=spot_ptr(row);
    if (point && spot_int(row+8)==team) current[i]=point;
  }
  for (unsigned i=0;i<64;++i) if (deploy_points[i].point) {
    unsigned j=0;
    while (j<count && current[j]!=deploy_points[i].point) ++j;
    if (j==count) deploy_points[i]=(DeployPoint){0};
  }
  for (unsigned i=0;i<count;++i) if (current[i]) {
    BYTE enabled=0;
    DeployPoint *s=deploy_point(current[i]);
    if (s && spot_read(current[i]+0x2bc,&enabled,1))
      point_grace(s,current[i],point_available(current[i],enabled),now);
  }
}

/* Both planners call the same native enabled-byte reader before testing reservations. */
static BYTE player_deploy_enabled(Addr address, Addr row) {
  BYTE enabled=((BYTE (*)(Addr))(p1_mod+0x40c50))(address);
  Addr index=(row-(p1_mod+DEPLOY_ROWS))/DEPLOY_STRIDE;
  if (!deploy_team || index>=64 || spot_int(row+8)!=deploy_team ||
      spot_int(p1_mod+0x7edff8)!=2 || deploy_generation!=spot_int(p1_mod+MOD_GENERATION)) return enabled;
  Addr point=address-0x2bc;
  bool available=point_available(point,enabled);
  DeployPoint *state=deploy_point(point);
  if (!state) return enabled;
  ULONGLONG now=GetTickCount64();
  bool protect=point_grace(state,point,available,now);
  if (protect && !state->reported) {
    state->reported=true;
    plog("p1_deploy window_ms=%u team=%u point=%p",deploy_grace_ms,deploy_team,(void *)point);
  }
  return protect ? 0 : enabled;
}

/* A successful AI reservation can be released between two census samples. */
static BYTE player_reserved(Addr point, Addr player, BYTE (*reserve)(Addr,Addr), const char *model) {
  DeployPoint *s=deploy_team ? deploy_point(point) : NULL;
  if (s && s->point==point && spot_int(p1_mod+0x7edff8)==2 &&
      spot_int(player+0x1c34)==deploy_team) {
    /* A plan may have been made before the point became unavailable. Verify its
       current window before the native reservation changes hands. */
    static const char *const models[]={"heavytank","landship","assaulttruck","lighttank",
                                      "scoutplane","2seater","bomber","heavybomber"};
    BYTE enabled=0;
    if (spot_read(point+0x2bc,&enabled,1) && point_available(point,enabled) &&
        point_grace(s,point,true,GetTickCount64())) {
      for (unsigned i=0;i<sizeof(models)/sizeof(*models);++i)
        if (!strncmp(model,models[i],48)) return 0;
    }
  }
  BYTE ok=reserve(point,player);
  if (ok && s && s->point==point) s->available=false;
  return ok;
}

typedef BYTE (*NativeTeam)(Addr,Addr,unsigned,BYTE,BYTE);
typedef struct { Addr identity, world; unsigned generation, team; } TeamChoice;
static TeamChoice choice;
static SRWLOCK choice_lock=SRWLOCK_INIT;

static void remember_team(TeamChoice value) {
  AcquireSRWLockExclusive(&choice_lock);
  choice=value;
  ReleaseSRWLockExclusive(&choice_lock);
}

enum { TEAM_REQUEST_TYPE=0x94f923a5u, TEAM_CATEGORY=0xc67d277bu, TEAM_TIMEOUT_MS=5000 };
typedef struct {
  Addr dispatch, connection, player;
  unsigned category, type, wanted, before, squad, padding;
} TeamButton;
typedef struct {
  Addr server, client, server_owner, client_owner, world;
  unsigned generation, padding;
} TeamEndpoints;
typedef struct {
  Addr roster, world;
  unsigned count, generation, seats, epoch, teams[3];
} TeamCensus;
typedef struct {
  Addr player, identity, world, tail, partner;
  unsigned generation, epoch, from, to, tail_index, tail_slot, tail_from, partner_index;
  unsigned team_size_before, refused, previous_squad;
  ULONGLONG expires, next_try;
  bool wire, swapped, shrinking, reconciled;
} TeamRequest;
static TeamCensus team_census;
static TeamRequest team_pending;
static TeamChoice restore_failed;
static SRWLOCK team_lock=SRWLOCK_INIT;
/* The server may deliver another message synchronously while a setter sends
   its notifications. No entry point waits on a lock held by an engine call. */
static volatile LONG team_epoch;
/* This lock only protects short copies. A button delivered during an engine
   callback can be acknowledged without ever waiting on that callback. */
typedef struct { TeamChoice choice; Addr player; unsigned epoch; bool cancel,wire; } TeamClick;
static SRWLOCK team_input_lock=SRWLOCK_INIT;
static TeamCensus published_census;
static TeamClick accepted_click, waiting_click;
static bool team_work_pending;
typedef struct {
  char map[96];
  Addr bound_world;
  unsigned generation, bound_generation, epoch;
  ULONGLONG observed;
  bool participant;
} TeamView;
static TeamView team_view;
static struct { TeamChoice visit; unsigned epoch; ULONGLONG since; bool done; } initial_join;

/* This is the existing "js %.*s" log site. Its Sparta notification carries
   spectator status even before the level has finished loading on the server. */
static void team_ui_event(const char *format,int limit,const char *message) {
  static const char prefix[]="event [\"sparta.activated\",";
  if (message && limit>=(int)sizeof(prefix)-1 && !strncmp(message,prefix,sizeof(prefix)-1)) {
    char event[1024];
    size_t length=strnlen(message,(unsigned)limit<sizeof(event) ? (unsigned)limit : sizeof(event));
    TeamView view={.generation=spot_int(p1_mod+MOD_GENERATION),.epoch=team_epoch,.observed=GetTickCount64()};
    if (length<sizeof(event) && length<(unsigned)limit) {
      memcpy(event,message,length+1);
      char *path=strstr(event,"\"levelName\":\""), *end;
      if (path && strstr(event,"\"isMultiplayer\":true") && strstr(event,"\"isSpectator\":false") &&
          (end=strchr(path+=13,'"'))!=NULL) {
        *end=0;
        const char *name=strrchr(path,'/');
        if (name && strstr(path,"/MP/") && name[1] && strlen(name+1)<sizeof(view.map)) {
          strcpy(view.map,name+1); view.participant=true;
        }
      }
    }
    AcquireSRWLockExclusive(&team_input_lock);
    team_view=view;
    ReleaseSRWLockExclusive(&team_input_lock);
  }
  ((void (*)(const char *,...))(p1_mod+0xc57e0))(format,limit,message);
}

static bool participant_view(Addr world,unsigned generation,ULONGLONG now) {
  char map[sizeof(team_view.map)]={0};
  if (!spot_read(p1_mod+0xbadc20,map,sizeof(map)) || !memchr(map,0,sizeof(map))) return false;
  AcquireSRWLockExclusive(&team_input_lock);
  TeamView *v=&team_view;
  bool current=v->participant && v->epoch==(unsigned)team_epoch && !strcmp(v->map,map) &&
      (v->bound_world ? (v->bound_world==world && v->bound_generation==generation) :
       ((generation==v->generation || generation==v->generation+1) && now-v->observed<=120000));
  if (current) { v->bound_world=world; v->bound_generation=generation; }
  ReleaseSRWLockExclusive(&team_input_lock);
  return current;
}

static void publish_team_state(void) {
  AcquireSRWLockExclusive(&team_input_lock);
  published_census=team_census;
  accepted_click=(TeamClick){.player=team_pending.player,.epoch=team_pending.epoch,.wire=team_pending.wire,
      .choice={team_pending.identity,team_pending.world,team_pending.generation,team_pending.to}};
  __atomic_store_n(&team_work_pending,accepted_click.player || waiting_click.player,__ATOMIC_RELEASE);
  ReleaseSRWLockExclusive(&team_input_lock);
}

static bool buffer_team_click(Addr player,unsigned to,bool cancel) {
  TeamClick click={.player=player,.epoch=team_epoch,.cancel=cancel,
      .choice={spot_ptr(player+0x38),spot_ptr(spot_game+SERVER_WORLD),spot_int(p1_mod+MOD_GENERATION),to}};
  AcquireSRWLockExclusive(&team_input_lock);
  bool duplicate=accepted_click.player==player && accepted_click.epoch==click.epoch &&
      accepted_click.choice.world==click.choice.world && accepted_click.choice.generation==click.choice.generation &&
      accepted_click.choice.identity==click.choice.identity && accepted_click.choice.team==to;
  bool can_queue=playing_team(to) && published_census.world==click.choice.world &&
      published_census.generation==click.choice.generation && published_census.epoch==click.epoch &&
      published_census.roster && !*(BYTE *)(p1_mod+0x7ee01e);
  if (cancel || (duplicate && !accepted_click.wire) || (!duplicate && can_queue)) waiting_click=click;
  else if (duplicate) waiting_click=(TeamClick){0};
  __atomic_store_n(&team_work_pending,accepted_click.player || waiting_click.player,__ATOMIC_RELEASE);
  ReleaseSRWLockExclusive(&team_input_lock);
  return duplicate || can_queue;
}

/* Follow 11171f..11177c: a retained corpse may still occupy the soldier
   field. An unrecognised health object cannot establish that it is dead. */
static bool team_undeployed(Addr p) {
  Addr soldier,vehicle,controlled;
  if (!spot_read(p+0x1d38,&vehicle,sizeof(vehicle)) || vehicle ||
      !spot_read(p+0x1d18,&soldier,sizeof(soldier)) ||
      !spot_read(p+0x1d58,&controlled,sizeof(controlled)) || (controlled && controlled!=soldier)) return false;
  if (!soldier) return true;
  Addr health=spot_ptr(soldier+0x210);
  float hp;
  return spot_ptr(soldier)==spot_game+SOLDIER_VT && spot_ptr(health)==spot_game+SOLDIER_HP_VT &&
         spot_read(health+0x20,&hp,sizeof(hp)) && isfinite(hp) && hp<=0;
}

static bool team_player_ready(Addr p,bool manual) {
  BYTE ready[3];
  return local_identity(p) && team_undeployed(p) && (manual ||
         (spot_read(p+0x1dc0,ready,sizeof(ready)) && ready[0] && ready[1] && ready[2]));
}

/* 9f8f0 only succeeds for the offline server/client pair with one connection.
   Resolve its current endpoint for every response, including deferred ones. */
static bool team_endpoint(Addr player, Addr world, unsigned generation, TeamEndpoints *link) {
  if (!((BYTE (*)(TeamEndpoints *))(p1_mod+0x9f8f0))(link) || !link->server_owner ||
      link->generation!=generation || link->world!=world) return false;
  return ((Addr (*)(Addr,unsigned))(spot_game+0x640cb80))(link->server_owner+0x10,0)==player;
}

static bool team_roster_slot(Addr p, unsigned *slot) {
  *slot=spot_int(p+0x1d08);
  return team_census.roster && *slot<team_census.count &&
         spot_ptr(team_census.roster+sizeof(Addr)*(*slot))==p;
}

static bool assign_team_bot(Addr p, unsigned index, unsigned from, unsigned to) {
  if (owned_bot(p,from)!=(int)index || spot_int(p1_mod+0xbb23f0+4*index)!=from) return false;
  ((void (*)(Addr,unsigned))(spot_game+0x6365390))(p,to);
  if (spot_int(p+0x1c34)!=to) return false;
  *(unsigned *)(p1_mod+0xbb23f0+4*index)=to;
  return true;
}

/* Native shrink can remove only owned-1. If it belongs to the other side,
   first exchange two bots' actual teams using the stock reconciler's setter.
   No bot pointer, encoded identity, player slot or per-bot index moves. */
static bool prepare_team_tail(TeamRequest *r, unsigned owned) {
  unsigned index=owned-1, slot;
  Addr bots[254];
  if (!spot_read(p1_mod+0xbb1c00,bots,owned*sizeof(Addr))) return false;
  Addr tail=bots[index];
  unsigned from=spot_int(tail+0x1c34);
  if (!playing_team(from) || owned_bot(tail,from)!=(int)index || !team_roster_slot(tail,&slot) ||
      spot_int(p1_mod+0xbb23f0+4*index)!=from) return false;
  if (from!=r->to) {
    unsigned partner=owned, best=3;
    for (unsigned i=0;i<index && best;++i) {
      unsigned other_slot;
      Addr p=bots[i];
      if (owned_bot(p,r->to)!=(int)i || spot_int(p1_mod+0xbb23f0+4*i)!=r->to ||
          !team_roster_slot(p,&other_slot)) continue;
      unsigned rank=spot_ptr(p+0x1d38) ? 2 : (spot_ptr(p+0x1d18) || spot_ptr(p+0x1d58));
      if (rank<best) { partner=i; best=rank; }
    }
    if (partner==owned || !assign_team_bot(bots[partner],partner,r->to,from)) return false;
    if (!assign_team_bot(tail,index,from,r->to)) {
      assign_team_bot(bots[partner],partner,from,r->to);
      return false;
    }
    r->partner=bots[partner]; r->partner_index=partner; r->swapped=true;
  }
  r->tail=tail; r->tail_from=from; r->tail_index=index; r->tail_slot=slot;
  r->team_size_before=team_census.teams[r->to];
  r->refused=0;
  r->shrinking=true;
  return true;
}

/* stock 14965f..1496f4 clears the actual server slot and all per-index state,
   and decrements owned, only after the game has detached and removed the bot. */
static bool team_tail_gone(const TeamRequest *r, unsigned owned) {
  if (!r->shrinking || owned!=r->tail_index || !team_census.roster ||
      r->tail_slot>=team_census.count) return false;
  Addr entry, slot;
  return spot_read(p1_mod+0xbb1c00+8*r->tail_index,&entry,sizeof(entry)) && !entry &&
         spot_int(p1_mod+0xbb23f0+4*r->tail_index)==0 &&
         spot_read(team_census.roster+8*r->tail_slot,&slot,sizeof(slot)) && slot!=r->tail;
}

/* Settle a temporary transfer the rollback could not undo. Dropping it with the
   request would leave the server roster and the mod's per-bot team index out of
   step until the level unloads, so keep it and retry on later roster passes. */
typedef struct {
  Addr tail, partner;
  unsigned tail_index, partner_index, tail_from, to, attempts;
  ULONGLONG expires;
  bool tail_done, partner_done, active;
} TeamUnwind;
static TeamUnwind team_unwind;

static void sync_bot_index(Addr bot, unsigned index) {
  if (!bot || index >= 255 || !p1_mod || !spot_game) return;
  if (spot_ptr(bot) != spot_game + PLAYER_VT) return;
  unsigned actual = spot_int(bot + 0x1c34);
  if (playing_team(actual)) *(unsigned *)(p1_mod + 0xbb23f0 + 4 * index) = actual;
}

/* TRUE when nothing is left to undo: the bot is back, despawned, or was moved
   somewhere we can record. FALSE asks a later roster pass to retry. */
static bool restore_bot_team(Addr bot, unsigned index, unsigned from, unsigned to) {
  if (!bot || index >= 255 || !spot_game) return true;
  if (spot_ptr(bot) != spot_game + PLAYER_VT) return true;
  unsigned actual = spot_int(bot + 0x1c34);
  if (actual == to) { sync_bot_index(bot, index); return true; }
  if (actual != from) { sync_bot_index(bot, index); return true; }
  if (assign_team_bot(bot, index, from, to)) return true;
  if (spot_int(bot + 0x1c34) == to) { sync_bot_index(bot, index); return true; }
  return false;
}

static void settle_unwind(ULONGLONG now) {
  if (!team_unwind.active) return;
  if (!team_unwind.tail_done)
    team_unwind.tail_done = restore_bot_team(team_unwind.tail, team_unwind.tail_index,
                                             team_unwind.to, team_unwind.tail_from);
  if (!team_unwind.partner_done)
    team_unwind.partner_done = restore_bot_team(team_unwind.partner, team_unwind.partner_index,
                                                team_unwind.tail_from, team_unwind.to);
  ++team_unwind.attempts;
  if (team_unwind.tail_done && team_unwind.partner_done) {
    plog("p1_team rollback_done attempts=%u", team_unwind.attempts);
    team_unwind.active = false;
  } else if (now >= team_unwind.expires) {
    /* Give up on the transfer but never on the bookkeeping it left behind. */
    sync_bot_index(team_unwind.tail, team_unwind.tail_index);
    sync_bot_index(team_unwind.partner, team_unwind.partner_index);
    plog("p1_team rollback_abandoned attempts=%u tail_done=%u partner_done=%u",
         team_unwind.attempts, (unsigned)team_unwind.tail_done, (unsigned)team_unwind.partner_done);
    team_unwind.active = false;
  }
}

static void team_unwind_tick(ULONGLONG now) {
  if (!__atomic_load_n((int *)&team_unwind.active, __ATOMIC_RELAXED)) return;
  if (!TryAcquireSRWLockExclusive(&team_lock)) return;
  settle_unwind(now);
  ReleaseSRWLockExclusive(&team_lock);
}

/* Hand the two temporary transfers to the retry record. team_lock is held, so
   the first attempt happens here and later roster passes take over. */
static void start_unwind(const TeamRequest *r, bool tail) {
  if (!r->swapped) return;
  settle_unwind(GetTickCount64());
  if (team_unwind.active) {
    /* Another swap is still stuck: keep its record and settle this one inline. */
    if (tail) restore_bot_team(r->tail, r->tail_index, r->to, r->tail_from);
    restore_bot_team(r->partner, r->partner_index, r->tail_from, r->to);
    plog("p1_team rollback_busy tail=%u", (unsigned)(tail && r->tail));
    return;
  }
  team_unwind = (TeamUnwind){
    .tail = tail ? r->tail : 0, .tail_index = r->tail_index, .tail_from = r->tail_from,
    .partner = r->partner, .partner_index = r->partner_index, .to = r->to,
    .expires = GetTickCount64() + 4 * TEAM_TIMEOUT_MS, .active = true};
  team_unwind.tail_done = !tail ||
      restore_bot_team(r->tail, r->tail_index, r->to, r->tail_from);
  team_unwind.partner_done =
      restore_bot_team(r->partner, r->partner_index, r->tail_from, r->to);
  if (team_unwind.tail_done && team_unwind.partner_done) { team_unwind.active = false; return; }
  plog("p1_team rollback_deferred tail_done=%u partner_done=%u",
       (unsigned)team_unwind.tail_done, (unsigned)team_unwind.partner_done);
}

static void restore_request_squad(TeamRequest *r);

static void finish_team_request(TeamRequest *r, bool success, bool same_map) {
  bool removed=r->shrinking && same_map && team_tail_gone(r,spot_int(p1_mod+0xbadc18));
  if (!success && same_map && r->previous_squad) restore_request_squad(r);
  if ((!success || !removed) && same_map && r->swapped) {
    /* If the tail was already removed, the builder fills the now smaller
       side after release. Undo the surviving partner's temporary transfer.
       Each restore is verified; one the setter refuses is retried by the
       roster passes instead of being forgotten with the request. */
    start_unwind(r,!removed);
  }
  TeamChoice desired={r->identity,r->world,r->generation,r->to};
  if (same_map && local_identity(r->player) && spot_ptr(r->player+0x38)==r->identity) {
    if (r->wire) {
      TeamEndpoints link={0};
      if (team_endpoint(r->player,r->world,r->generation,&link))
        ((void (*)(Addr,int,unsigned))(p1_mod+0x12b260))(link.server_owner+0x10,
            success ? -1 : 4,spot_int(r->player+0x1c34));
      if (success) remember_team(spot_int(p1_mod+0x7edff8)==2 ? desired : (TeamChoice){0});
    } else if (!success) restore_failed=desired;
  }
  plog("p1_team admission=%s to=%u physical_remove=%u mode=%u from=%u team1=%u team2=%u seats=%u",
       success ? "accepted" : "released",r->to,removed,
       __atomic_load_n((unsigned *)(p1_mod+0x7edff8),__ATOMIC_RELAXED),r->from,
       team_census.teams[1],team_census.teams[2],team_census.seats);
  *r=(TeamRequest){0};
  publish_team_state();
}

static bool queue_team_locked(Addr player, unsigned to, bool wire) {
  Addr world=spot_ptr(spot_game+SERVER_WORLD), id=spot_ptr(player+0x38);
  unsigned generation=spot_int(p1_mod+MOD_GENERATION), from=spot_int(player+0x1c34), slot;
  TeamRequest *r=&team_pending;
  bool accepted=false;
  if (r->player && wire && r->player==player && r->world==world &&
      r->generation==generation && r->to!=to) {
    r->wire=false; /* the newer button owns the UI reply */
    finish_team_request(r,false,true);
  }
  if (r->player) {
    accepted=r->player==player && r->identity==id && r->world==world &&
             r->generation==generation && r->epoch==(unsigned)team_epoch && r->to==to;
    if (accepted && wire && !r->wire) { r->wire=true; publish_team_state(); }
  } else if (world && !*(BYTE *)(p1_mod+0x7ee01e) && from!=to && (from==0 || playing_team(from)) &&
             team_census.world==world && team_census.generation==generation &&
             (wire || (!from) || (team_census.seats && team_census.teams[to]>=team_census.seats &&
                                  spot_int(p1_mod+0xbadc18)>0)) && team_roster_slot(player,&slot) &&
             (wire || restore_failed.identity!=id || restore_failed.world!=world ||
              restore_failed.generation!=generation || restore_failed.team!=to)) {
    *r=(TeamRequest){.player=player,.identity=id,.world=world,.generation=generation,.epoch=team_epoch,
                     .from=from,.to=to,.wire=wire,.expires=GetTickCount64()+TEAM_TIMEOUT_MS};
    accepted=true;
    publish_team_state();
  }
  return accepted;
}

static bool queue_team_request(Addr player, unsigned to, bool wire) {
  if (!playing_team(to) || !team_player_ready(player,wire)) return false;
  if (!TryAcquireSRWLockExclusive(&team_lock)) return wire && buffer_team_click(player,to,false);
  bool accepted=queue_team_locked(player,to,wire);
  ReleaseSRWLockExclusive(&team_lock);
  return accepted;
}

static unsigned player_bot_limit(unsigned wanted,unsigned room,unsigned capacity,const unsigned teams[3]) {
  if (room>capacity) return 0;
  unsigned limit=team_match_limit;
  if (!limit) limit=wanted<=64 ? 64 : (wanted+1)&~1u;
  if (limit>capacity) limit=capacity;
  unsigned owned=__atomic_load_n((unsigned *)(p1_mod+0xbadc18),__ATOMIC_RELAXED);
  unsigned members=teams[1]+teams[2];
  unsigned playing_humans=members>owned ? members-owned : 0;
  unsigned usable=limit>playing_humans ? limit-playing_humans : 0;
  if (wanted>usable) wanted=usable;
  if (wanted>room) wanted=room;
  if (!TryAcquireSRWLockExclusive(&team_lock)) return owned<=254 ? owned : wanted;
  unsigned seats=(limit+1)/2;
  if (team_census.seats!=seats || memcmp(team_census.teams,teams,sizeof(team_census.teams))) {
    team_census.seats=seats;
    memcpy(team_census.teams,teams,sizeof(team_census.teams));
    publish_team_state();
  }
  TeamRequest *r=&team_pending;
  if (r->player && owned<=254 && r->world==team_census.world && r->epoch==(unsigned)team_epoch &&
      r->world==spot_ptr(spot_game+SERVER_WORLD) && r->generation==spot_int(p1_mod+MOD_GENERATION) &&
      r->generation==team_census.generation && GetTickCount64()<r->expires) {
    if (!r->shrinking && owned && teams[r->to] &&
        (teams[r->to]>=team_census.seats || (r->wire && r->refused>=2)) &&
        !*(BYTE *)(p1_mod+0x7ee01e) &&
        *(uint64_t *)(p1_mod+MOD_TICK)%30==0 && team_player_ready(r->player,r->wire))
      prepare_team_tail(r,owned);
    /* Never reduce below the selected tail index for this admission. When
       !setbot is lowered, the native target takes effect again after release. */
    wanted=r->shrinking ? r->tail_index : owned;
  }
  ReleaseSRWLockExclusive(&team_lock);
  return wanted;
}

static unsigned bot_roster_limit(unsigned wanted,unsigned room,unsigned capacity,const unsigned teams[3]) {
  unsigned target=(p1_features&P1_TEAM) ? player_bot_limit(wanted,room,capacity,teams) :
                                         (wanted<room ? wanted : room);
  if (p1_features&P1_PRO_BOTS)
    pro_bot_update(spot_ptr(spot_game+SERVER_WORLD),spot_int(p1_mod+MOD_GENERATION),
                   target>PRO_BOT_SLOTS ? PRO_BOT_SLOTS : target,
                   spot_int(p1_mod+0xbadc18));
  return target;
}

static BYTE player_change_team(Addr service, Addr player, unsigned to, BYTE flag, BYTE notify) {
  return ((NativeTeam)(spot_game+0x7a79df0))(service,player,to,flag,notify);
}

/* f2e50 reads the current squad from the player extension. Preserve an
   unreadable extension as unknown; treating it as squad zero could leave a
   player registered in their old team's squad. */
static unsigned player_squad(Addr player) {
  unsigned offset=spot_int(spot_game+0x3482988);
  return offset>=0x1de0 && offset<=0x3fff ? spot_int(player+offset+0x34) : UINT32_MAX;
}

static void set_player_squad(Addr player,unsigned squad) {
  ((BYTE (*)(Addr,Addr,unsigned,unsigned))(spot_game+0x7a798c0))(spot_game+0x3a09840,player,squad,0);
}

/* Use a fresh count only on the exceptional path, after confirmed stock
   removal. The normal roster hook publishes its count before that removal. */
static bool target_seat_open(const TeamRequest *r) {
  Addr slots[255];
  unsigned count=team_census.count,members=0;
  if (!count || count>255 || !spot_read(team_census.roster,slots,count*sizeof(*slots))) return false;
  for (unsigned i=0;i<count;i++) if (slots[i]) {
    unsigned team=spot_int(slots[i]+0x1c34);
    if (team>2) return false;
    if (team==r->to) ++members;
  }
  return members<r->team_size_before && members<team_census.seats;
}

static bool current_team_player(const TeamRequest *r) {
  unsigned slot;
  return r->epoch==(unsigned)team_epoch && r->world==p1_read_ptr(spot_game+SERVER_WORLD) &&
      r->generation==p1_read_u32(p1_mod+MOD_GENERATION) && local_player_id(r->player)==r->identity &&
      team_roster_slot(r->player,&slot) && team_undeployed(r->player);
}

static void restore_request_squad(TeamRequest *r) {
  if (r->previous_squad && current_team_player(r) && spot_int(r->player+0x1c34)==r->from &&
      player_squad(r->player)==0) {
    set_player_squad(r->player,r->previous_squad);
    if (player_squad(r->player)==r->previous_squad) r->previous_squad=0;
  }
}

static bool superseded_team_click(const TeamRequest *r) {
  AcquireSRWLockShared(&team_input_lock);
  bool changed=waiting_click.player==r->player && waiting_click.epoch==r->epoch &&
      waiting_click.choice.world==r->world && waiting_click.choice.generation==r->generation &&
      (waiting_click.cancel || waiting_click.choice.team!=r->to);
  ReleaseSRWLockShared(&team_input_lock);
  return changed;
}

/* The ordinary service can keep rejecting an Operations switch even after
   native cleanup removed the target bot. Leave the old squad through the
   human button's service, then use the server's player team setter (12c625).
   The outer tick verifies the result on the following roster pass. */
static void reconcile_team(TeamRequest *r) {
  TeamEndpoints link={0};
  if (!r->wire) {
    AcquireSRWLockShared(&choice_lock);
    bool restoring=choice.identity==r->identity && choice.team==r->to &&
        (choice.world!=r->world || choice.generation!=r->generation);
    ReleaseSRWLockShared(&choice_lock);
    if (!restoring) return;
  }
  if (!current_team_player(r) || superseded_team_click(r) || !team_endpoint(r->player,r->world,r->generation,&link) ||
      !target_seat_open(r) || spot_int(r->player+0x1c34)!=r->from) return;
  unsigned squad=player_squad(r->player);
  if (squad>32) return;
  r->reconciled=true;
  r->previous_squad=squad;
  if (squad) set_player_squad(r->player,0);
  if (!current_team_player(r) || spot_int(r->player+0x1c34)!=r->from || player_squad(r->player)!=0) return;
  if (squad && !superseded_team_click(r)) {
    player_change_team(spot_game+0x3a09840,r->player,r->to,1,1);
    if (!current_team_player(r) || spot_int(r->player+0x1c34)!=r->from || player_squad(r->player)!=0) return;
  }
  if (!superseded_team_click(r) && (!squad || target_seat_open(r)))
    ((void (*)(Addr,unsigned))(spot_game+0x6365390))(r->player,r->to);
  if (squad) restore_request_squad(r);
}

/* Native cleanup failures set 7ee01e and stop the normal roster path entirely.
   Its disabled branch still runs this diagnostic once per second. Release the
   admission and deliver its real failure before forwarding the diagnostic. */
static void team_disabled_tick(Addr context,Addr manager) {
  if (TryAcquireSRWLockExclusive(&team_lock)) {
    if (team_pending.player)
      finish_team_request(&team_pending,false,team_pending.world==spot_ptr(spot_game+SERVER_WORLD) &&
                          team_pending.generation==spot_int(p1_mod+MOD_GENERATION));
    ReleaseSRWLockExclusive(&team_lock);
  }
  /* The normal roster path is suspended in this state, so retry a deferred
     restore from the diagnostic tick that still runs once per second. */
  team_unwind_tick(GetTickCount64());
  ((void (*)(Addr,Addr))(p1_mod+0x14db10))(context,manager);
}

static void team_request_tick(Addr player,Addr world,unsigned generation,ULONGLONG now) {
  if (!TryAcquireSRWLockExclusive(&team_lock)) return;
  TeamRequest *r=&team_pending;
  AcquireSRWLockExclusive(&team_input_lock);
  TeamClick click=waiting_click;
  waiting_click=(TeamClick){0};
  __atomic_store_n(&team_work_pending,accepted_click.player!=0,__ATOMIC_RELEASE);
  ReleaseSRWLockExclusive(&team_input_lock);
  if (click.player && click.player==player && click.choice.world==world &&
      click.choice.generation==generation && click.epoch==(unsigned)team_epoch &&
      spot_ptr(player+0x38)==click.choice.identity) {
    if (click.cancel) {
      if (r->player==player) { r->wire=false; finish_team_request(r,false,true); }
    } else {
      if ((!team_player_ready(player,true) || !queue_team_locked(player,click.choice.team,true)) && !r->player) {
        /* The queued button found a vacancy by the time the server could
           process it. Retry and reply through the same verified endpoint. */
        *r=(TeamRequest){.player=player,.identity=click.choice.identity,.world=world,
          .generation=generation,.epoch=click.epoch,.from=spot_int(player+0x1c34),.to=click.choice.team,
          .wire=true,.expires=now+TEAM_TIMEOUT_MS};
        publish_team_state();
      }
    }
  }
  if (r->player) {
    bool same_map=world && r->world==world && r->generation==generation;
    if (r->epoch!=(unsigned)team_epoch) { r->wire=false; player=0; }
    bool current=same_map && player==r->player && spot_ptr(player+0x38)==r->identity;
    unsigned actual=current ? spot_int(player+0x1c34) : UINT32_MAX;
    unsigned owned=spot_int(p1_mod+0xbadc18);
    if (!current || actual==r->to || actual!=r->from || now>=r->expires || !team_player_ready(player,r->wire)) {
      finish_team_request(r,current && actual==r->to,same_map);
    } else if ((team_tail_gone(r,owned) ||
               (!r->shrinking && (!team_census.seats || team_census.teams[r->to]<team_census.seats))) &&
               now>=r->next_try) {
      r->next_try=now+200;
      player_change_team(spot_game+0x3a09840,player,r->to,1,1);
      if (spot_int(player+0x1c34)==r->to) finish_team_request(r,true,true);
      else if (++r->refused>=2 && !r->reconciled && team_tail_gone(r,owned)) reconcile_team(r);
    }
  }
  ReleaseSRWLockExclusive(&team_lock);
}

/* Only accepted local requests return 2. The dispatch veneer consumes that
   value so neither stock handler sends a premature team-full response. */
static BYTE player_team_capture(Addr dispatcher, Addr raw, BYTE *out) {
  BYTE captured=((BYTE (*)(Addr,Addr,BYTE *))(p1_mod+0x784a0))(dispatcher,raw,out);
  /* Other captured controls already have a validated type. The stock parser
     can omit a team-zero player, so also examine the raw type when necessary. */
  unsigned type;
  if (captured) memcpy(&type,out+offsetof(TeamButton,type),sizeof(type));
  else type=p1_read_u32(raw+12);
  if (type!=TEAM_REQUEST_TYPE || p1_read_ptr(raw)!=spot_game+0x2b44948 ||
      p1_read_u32(raw+8)!=TEAM_CATEGORY || (captured && p1_read_u32(raw+12)!=type)) return captured;
  Addr world=spot_ptr(spot_game+SERVER_WORLD);
  unsigned generation=spot_int(p1_mod+MOD_GENERATION);
  TeamEndpoints link={0};
  if (!((BYTE (*)(TeamEndpoints *))(p1_mod+0x9f8f0))(&link) || !world || link.world!=world ||
      link.generation!=generation || spot_ptr(link.server+0x10)!=dispatcher ||
      !link.server_owner || spot_ptr(raw+0x30)!=link.server_owner+0x10) return captured;
  Addr player=((Addr (*)(Addr,unsigned))(spot_game+0x640cb80))(link.server_owner+0x10,0);
  unsigned from=spot_int(player+0x1c34), wanted=spot_int(raw+0x48);
  if (!captured && (from!=0 || *(BYTE *)(p1_mod+0x7f1078))) return captured;
  if (captured) {
    TeamButton button; memcpy(&button,out,sizeof(button));
    if (button.player!=player || button.type!=TEAM_REQUEST_TYPE || button.before!=from) return captured;
  }
  if (!wanted && playing_team(from)) wanted=3-from;
  if (!wanted && !from) {
    AcquireSRWLockShared(&team_input_lock);
    wanted=published_census.teams[1]<=published_census.teams[2] ? 1 : 2;
    ReleaseSRWLockShared(&team_input_lock);
  }
  if (wanted==from) {
    if (!TryAcquireSRWLockExclusive(&team_lock)) {
      buffer_team_click(player,wanted,true);
      return captured;
    }
    if (team_pending.player==player && team_pending.world==world && team_pending.generation==generation) {
      team_pending.wire=false;
      finish_team_request(&team_pending,false,true);
    }
    ReleaseSRWLockExclusive(&team_lock);
    return captured;
  }
  return queue_team_request(player,wanted,true) ? 2 : captured;
}
/* The mod captures the pre-button team before calling the game handler. This
   callback also sees buttons the game handled before the mod's fallback ran. */
static void player_team_button(const BYTE *request) {
  ((void (*)(const BYTE *))(p1_mod+0x111630))(request);
  unsigned type, wanted, before;
  Addr player;
  memcpy(&player,request+0x10,sizeof(player));
  memcpy(&type,request+0x1c,4); memcpy(&wanted,request+0x20,4); memcpy(&before,request+0x24,4);
  if (type!=0x94f923a5 || !playing_team(before) || !local_identity(player)) return;
  if (!wanted) wanted=3-before;
  if (!playing_team(wanted)) return;
  unsigned actual=spot_int(player+0x1c34), mode=spot_int(p1_mod+0x7edff8);
  if (actual!=wanted) {
    plog("p1_team native_unconfirmed mode=%u from=%u to=%u actual=%u",mode,before,wanted,actual);
  } else {
    if (mode!=2) {
      remember_team((TeamChoice){0});
      return;
    }
    remember_team((TeamChoice){spot_ptr(player+0x38),spot_ptr(spot_game+SERVER_WORLD),
                               spot_int(p1_mod+MOD_GENERATION),wanted});
    plog("p1_team selected=%u",wanted);
  }
}

static void player_leave(const char *message) {
  InterlockedIncrement(&team_epoch);
  if (TryAcquireSRWLockExclusive(&team_lock)) {
    if (team_pending.player) {
      team_pending.wire=false;
      finish_team_request(&team_pending,false,team_pending.world==spot_ptr(spot_game+SERVER_WORLD) &&
                          team_pending.generation==spot_int(p1_mod+MOD_GENERATION));
    }
    restore_failed=(TeamChoice){0};
    team_census=(TeamCensus){0};
    /* The roster these transfers referred to is gone with the level. */
    team_unwind=(TeamUnwind){0};
    ReleaseSRWLockExclusive(&team_lock);
  }
  remember_team((TeamChoice){0});
  ((void (*)(const char *,...))(p1_mod+0xc57e0))(message);
}

static void restore_team(Addr player, Addr world, unsigned generation, unsigned mode, ULONGLONG now) {
  static ULONGLONG next_try;
  AcquireSRWLockShared(&choice_lock);
  TeamChoice saved=choice;
  ReleaseSRWLockShared(&choice_lock);
  if (!saved.team || mode!=2 || !player || !world ||
      (saved.world==world && saved.generation==generation) ||
      saved.identity!=spot_ptr(player+0x38)) return;
  AcquireSRWLockShared(&team_input_lock);
  bool manual=(accepted_click.player==player && accepted_click.choice.world==world) ||
              (waiting_click.player==player && waiting_click.choice.world==world);
  ReleaseSRWLockShared(&team_input_lock);
  if (manual) return;
  unsigned team=spot_int(player+0x1c34);
  BYTE ready[3];
  if ((team && !playing_team(team)) || !spot_read(player+0x1dc0,ready,sizeof(ready)) ||
      !ready[0] || !ready[1] || !ready[2]) return;
  if (team!=saved.team) {
    if (now<next_try || spot_ptr(player+0x1d18) || spot_ptr(player+0x1d38) ||
        spot_ptr(player+0x1d58)) return;
    next_try=now+1000;
    if (queue_team_request(player,saved.team,false)) return;
    player_change_team(spot_game+0x3a09840,player,saved.team,1,1);
    if (spot_int(player+0x1c34)!=saved.team) return;
    plog("p1_team restored=%u generation=%u",saved.team,generation);
    return;
  }
  /* A ready player can temporarily retain the old team before Operations
     assigns its opening sides. Confirm the map only on a live deployment. */
  if (!spot_soldier_alive(spot_ptr(player+0x1d18))) return;
  AcquireSRWLockExclusive(&choice_lock);
  if (choice.identity==saved.identity && choice.team==saved.team &&
      choice.world==saved.world && choice.generation==saved.generation) {
    choice.world=world; choice.generation=generation;
  }
  ReleaseSRWLockExclusive(&choice_lock);
}

static void first_team(Addr player,Addr identity,Addr world,unsigned generation,ULONGLONG now) {
  if (!player || !world) return;
  if (initial_join.visit.identity!=identity || initial_join.visit.world!=world ||
      initial_join.visit.generation!=generation || initial_join.epoch!=(unsigned)team_epoch) {
    initial_join.visit=(TeamChoice){identity,world,generation,0};
    initial_join.epoch=team_epoch; initial_join.since=now; initial_join.done=false;
  }
  if (initial_join.done) return;
  unsigned from=spot_int(player+0x1c34);
  if (playing_team(from)) { initial_join.done=true; return; }
  if (from || !team_player_ready(player,false)) { initial_join.since=now; return; }
  if (now-initial_join.since<1500 || !participant_view(world,generation,now)) return;
  AcquireSRWLockShared(&choice_lock);
  bool restoring=choice.identity==identity && choice.team && spot_int(p1_mod+0x7edff8)==2;
  ReleaseSRWLockShared(&choice_lock);
  if (restoring || !TryAcquireSRWLockExclusive(&team_lock)) return;
  if (!team_pending.player && team_census.seats) {
    TeamEndpoints link={0};
    if (team_endpoint(player,world,generation,&link)) {
      unsigned to=team_census.teams[1]<=team_census.teams[2] ? 1 : 2;
      initial_join.done=queue_team_locked(player,to,false);
    }
  }
  ReleaseSRWLockExclusive(&team_lock);
}

static void player_roster_tick(Addr manager, Addr roster, unsigned count) {
  record_tick_latency(*(const uint64_t *)(p1_mod+MOD_TICK),*(const unsigned *)(p1_mod+MOD_GENERATION),
                      spot_enter(),tick_hz.QuadPart);
  ((void (*)(Addr,Addr,unsigned))(p1_mod+0x12e5f0))(manager,roster,count);
  if ((p1_features&~P1_PRO_BOTS)==P1_METRICS || !spot_game ||
      __atomic_load_n((Addr *)(p1_mod+0xeca360),__ATOMIC_RELAXED)!=spot_game) return;
  Addr world=p1_read_ptr(spot_game+SERVER_WORLD);
  unsigned generation=__atomic_load_n((unsigned *)(p1_mod+MOD_GENERATION),__ATOMIC_RELAXED);
  ULONGLONG now=GetTickCount64();
  observe_vehicle_claims(now);
  if (p1_features==P1_CLAIMS) return;
  Addr identity=0;
  Addr player=world ? roster_local(roster,count,now,&identity) : 0;
  unsigned mode=__atomic_load_n((unsigned *)(p1_mod+0x7edff8),__ATOMIC_RELAXED);
  if ((p1_features&P1_TEAM) && TryAcquireSRWLockExclusive(&team_lock)) {
    bool changed=team_census.world!=world || team_census.generation!=generation ||
                 team_census.epoch!=(unsigned)team_epoch;
    if (changed) team_census=(TeamCensus){0};
    team_census.roster=roster; team_census.count=count;
    team_census.world=world; team_census.generation=generation; team_census.epoch=team_epoch;
    if (changed) publish_team_state();
    ReleaseSRWLockExclusive(&team_lock);
    if (__atomic_load_n(&team_work_pending,__ATOMIC_ACQUIRE)) team_request_tick(player,world,generation,now);
    team_unwind_tick(now);
    restore_team(player,world,generation,mode,now);
    first_team(player,identity,world,generation,now);
  }
  if (p1_features&P1_DEPLOY) {
    unsigned team=mode==2 && player ? spot_int(player+0x1c34) : 0;
    observe_deploy(world,generation,playing_team(team) ? team : 0,now);
  }
  if (p1_features&P1_SEAT) {
    Addr body=player ? p1_read_ptr(player+0x1d18) : 0;
    Addr attached=player ? p1_read_ptr(player+0x1d38) : 0;
    Addr vehicle=attached!=body ? attached : 0;
    fixed_takeover_input(player,body,vehicle,world,generation,now);
    unsigned keys=seat_keys(&vehicle);
    player_seat(player,vehicle,keys,now);
  }
}
