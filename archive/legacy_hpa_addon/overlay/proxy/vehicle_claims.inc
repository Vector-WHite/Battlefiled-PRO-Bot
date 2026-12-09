/* Offline AI driver claims. The upstream deploy planners share points between
   several models. A vacancy keeps its rank across bots, models and retries.
   Observing an occupied/disabled resource ends that opportunity. */
enum ClaimKind {
  CLAIM_UNKNOWN, CLAIM_HEAVY, CLAIM_LANDSHIP, CLAIM_LIGHT, CLAIM_ASSAULT_TANK,
  CLAIM_ARTILLERY_TRUCK, CLAIM_ASSAULT_TRUCK, CLAIM_ARMORED_CAR, CLAIM_MOTORCYCLE,
  CLAIM_GROUND_TRANSPORT, CLAIM_FIGHTER, CLAIM_ATTACK_PLANE, CLAIM_BOMBER, CLAIM_HEAVY_BOMBER,
  CLAIM_TORPEDO_BOAT, CLAIM_LANDING_CRAFT, CLAIM_DESTROYER, CLAIM_COASTAL_AIRSHIP,
  CLAIM_BEHEMOTH, CLAIM_HORSE, CLAIM_MG, CLAIM_AA, CLAIM_GUN, CLAIM_KINDS
};
enum ClaimPool { ARMOR_POOL, TRANSPORT_POOL, AIR_POOL, BOAT_POOL, BEHEMOTH_POOL, HORSE_POOL, FIXED_POOL, CLAIM_POOLS };
static const struct { const WCHAR *key; const char *deploy; unsigned pool, initial; } claim_types[CLAIM_KINDS]={
  [CLAIM_HEAVY]         ={L"heavy_tank",      "heavytank",    ARMOR_POOL,50},
  [CLAIM_LANDSHIP]      ={L"landship",        "landship",     ARMOR_POOL,50},
  [CLAIM_LIGHT]         ={L"light_tank",      "lighttank",    ARMOR_POOL,50},
  [CLAIM_ASSAULT_TANK]  ={L"assault_tank",    "assaulttank",  ARMOR_POOL,50},
  [CLAIM_ARTILLERY_TRUCK]={L"artillery_truck","armoredtruck", ARMOR_POOL,100},
  [CLAIM_ASSAULT_TRUCK] ={L"assault_truck",   "assaulttruck", ARMOR_POOL,100},
  [CLAIM_ARMORED_CAR]   ={L"armored_car",     "armoredcar",   TRANSPORT_POOL,100},
  [CLAIM_MOTORCYCLE]    ={L"motorcycle",      "motorcycle",   TRANSPORT_POOL,100},
  [CLAIM_GROUND_TRANSPORT]={L"ground_transport",NULL,         TRANSPORT_POOL,100},
  [CLAIM_FIGHTER]       ={L"fighter",         "scoutplane",   AIR_POOL,100},
  [CLAIM_ATTACK_PLANE]  ={L"attack_plane",    "2seater",      AIR_POOL,100},
  [CLAIM_BOMBER]        ={L"bomber",          "bomber",       AIR_POOL,100},
  [CLAIM_HEAVY_BOMBER]  ={L"heavy_bomber",    "heavybomber",  AIR_POOL,100},
  [CLAIM_TORPEDO_BOAT]  ={L"torpedo_boat",    "torpedoboat",  BOAT_POOL,100},
  [CLAIM_LANDING_CRAFT] ={L"landing_craft",   "landingcraft", BOAT_POOL,100},
  [CLAIM_DESTROYER]     ={L"destroyer",       "destroyer",    BOAT_POOL,100},
  [CLAIM_COASTAL_AIRSHIP]={L"coastal_airship","airship",      AIR_POOL,100},
  [CLAIM_BEHEMOTH]      ={L"behemoth",        NULL,           BEHEMOTH_POOL,100},
  [CLAIM_HORSE]         ={L"horse",           "horse",        HORSE_POOL,100},
  [CLAIM_MG]            ={L"stationary_mg",   NULL,           FIXED_POOL,100},
  [CLAIM_AA]            ={L"stationary_aa",   NULL,           FIXED_POOL,100},
  [CLAIM_GUN]           ={L"stationary_gun",  NULL,           FIXED_POOL,100}
};
static unsigned claim_percent[CLAIM_KINDS];
static bool claim_active;

static unsigned claim_setting(const WCHAR *key,unsigned fallback) {
  return profile_uint_setting(g_tweakpath,L"vehicle_claims",key,fallback,100);
}

static bool claim_config(void) {
  bool any=false;
  for (unsigned i=1;i<CLAIM_KINDS;++i) {
    claim_percent[i]=claim_setting(claim_types[i].key,claim_types[i].initial);
    if (claim_percent[i]<100) any=true;
  }
  return any;
}

static enum ClaimKind claim_deploy_kind(const char *name) {
  if (!name) return CLAIM_UNKNOWN;
  for (unsigned i=1;i<CLAIM_KINDS;++i)
    if (claim_types[i].deploy && !strncmp(name,claim_types[i].deploy,48)) return (enum ClaimKind)i;
  return CLAIM_UNKNOWN;
}

/* BF1BOT's vehicle classification and mapping tables contain these blueprint
   families. Test the actual vehicle path, so equipment and wrecks cannot match.
   Keep coastal Astra-Torres separate from the Zeppelin behemoth. */
static enum ClaimKind claim_hull_kind(const char *model) {
  char lower[sizeof(((CrewSnapshot *)0)->model)];
  size_t n=strnlen(model,sizeof(lower));
  if (!n || n==sizeof(lower)) return CLAIM_UNKNOWN;
  for (size_t i=0;i<=n;++i) lower[i]=(model[i]>='A' && model[i]<='Z') ? (char)(model[i]+'a'-'A') : model[i];
  const char *path=strstr(lower,"gameplay/vehicles/");
  if (!path || (path!=lower && path[-1]!='/') || strstr(path,"wreck") || strstr(path,"/unlocks/"))
    return CLAIM_UNKNOWN;
  static const struct { const char *part; enum ClaimKind kind; } hulls[]={
    {"ger_a7v",CLAIM_HEAVY},{"gbr_markv",CLAIM_LANDSHIP},{"ft17",CLAIM_LIGHT},{"ft-17",CLAIM_LIGHT},
    {"chamond",CLAIM_ASSAULT_TANK},{"schneider",CLAIM_ASSAULT_TANK},
    {"putilov",CLAIM_ASSAULT_TRUCK},{"piercearrow",CLAIM_ARTILLERY_TRUCK},{"armoredtruck",CLAIM_ARTILLERY_TRUCK},
    {"artillerytruck",CLAIM_ARTILLERY_TRUCK},
    {"harleydavidson",CLAIM_MOTORCYCLE},{"harleydavidsson",CLAIM_MOTORCYCLE},
    {"nsu_1914",CLAIM_MOTORCYCLE},{"motorcycle",CLAIM_MOTORCYCLE},
    {"rollsroyce",CLAIM_ARMORED_CAR},{"rolls_royce",CLAIM_ARMORED_CAR},{"romfell",CLAIM_ARMORED_CAR},
    {"ehrhardt",CLAIM_ARMORED_CAR},{"fiat_terni",CLAIM_ARMORED_CAR},{"armoredcar",CLAIM_ARMORED_CAR},
    {"armouredcar",CLAIM_ARMORED_CAR},{"benz_mgcarrier",CLAIM_GROUND_TRANSPORT},{"dodgescoutcar",CLAIM_GROUND_TRANSPORT},
    {"mercedes_37_95",CLAIM_GROUND_TRANSPORT},{"halftrack",CLAIM_GROUND_TRANSPORT},{"half_track",CLAIM_GROUND_TRANSPORT},
    {"truck",CLAIM_GROUND_TRANSPORT},{"ilyamuromets",CLAIM_HEAVY_BOMBER},{"gothagiv",CLAIM_BOMBER},
    {"airco_dh10",CLAIM_BOMBER},{"hansa_brandenburg_gi",CLAIM_BOMBER},{"caproni",CLAIM_BOMBER},
    {"bristol_f2b",CLAIM_ATTACK_PLANE},
    {"halberstadt",CLAIM_ATTACK_PLANE},{"salmson",CLAIM_ATTACK_PLANE},{"rumpler",CLAIM_ATTACK_PLANE},
    {"sopwithcamel",CLAIM_FIGHTER},{"fokkerdr1",CLAIM_FIGHTER},{"spad_",CLAIM_FIGHTER},{"albatros_diii",CLAIM_FIGHTER},
    {"/ita_mas/",CLAIM_TORPEDO_BOAT},{"torpedoboat",CLAIM_TORPEDO_BOAT},
    {"/gbr_y_lighter/",CLAIM_LANDING_CRAFT},{"landingcraft",CLAIM_LANDING_CRAFT},
    {"hms_lance",CLAIM_DESTROYER},{"destroyer",CLAIM_DESTROYER},{"astratorres",CLAIM_COASTAL_AIRSHIP},
    {"coastalairship",CLAIM_COASTAL_AIRSHIP},{"zeppelin",CLAIM_BEHEMOTH},{"armoredtrain",CLAIM_BEHEMOTH},
    {"armouredtrain",CLAIM_BEHEMOTH},{"ironduke",CLAIM_BEHEMOTH},{"char2c",CLAIM_BEHEMOTH},
    {"char_2c",CLAIM_BEHEMOTH},{"airship",CLAIM_BEHEMOTH},{"/horse/",CLAIM_HORSE}
  };
  for (unsigned i=0;i<sizeof(hulls)/sizeof(*hulls);++i) if (strstr(path,hulls[i].part)) return hulls[i].kind;
  if (is_bl9(model)) return CLAIM_GUN;
  unsigned fixed=((unsigned (*)(const char *))(repair_mod+MOD_FIXED_KIND))(model);
  return fixed==1 ? CLAIM_AA : fixed==2 ? CLAIM_GUN : fixed==3 ? CLAIM_MG : CLAIM_UNKNOWN;
}

/* One hundred successive opportunities use each rank exactly once. Adjacent
   resources at 50% alternate near the start, including a reserved first one.
   Share a point's rank between all its armor/air options, even across bot deaths. */
enum { CLAIM_CAPACITY=1024 };
typedef struct { Addr entity, seats; unsigned team, pool, rank; bool watch; } ClaimResource;
static struct {
  Addr world;
  unsigned generation, next[3][CLAIM_POOLS][2],cursor,used;
  ULONGLONG next_observe;
  ClaimResource rows[CLAIM_CAPACITY];
} claim_round;
static SRWLOCK claim_lock=SRWLOCK_INIT;

static unsigned claim_rank(Addr world,unsigned generation,unsigned team,unsigned pool,Addr entity,Addr seats) {
  Addr hash=(entity>>4)^(entity>>17)^(seats>>6)^(seats>>23)^team;
  unsigned rank=100-(unsigned)(hash%100);
  AcquireSRWLockExclusive(&claim_lock);
  if (world!=claim_round.world || generation!=claim_round.generation) {
    memset(&claim_round,0,sizeof(claim_round));
    claim_round.world=world;
    claim_round.generation=generation;
  }
  for (unsigned i=0;i<CLAIM_CAPACITY;++i) {
    ClaimResource *r=&claim_round.rows[(hash+i)&(CLAIM_CAPACITY-1)];
    if (!r->entity) {
      *r=(ClaimResource){.entity=entity,.seats=seats,.team=team,.pool=pool};
      ++claim_round.used;
    }
    if (r->entity!=entity || r->seats!=seats || r->team!=team || r->pool!=pool) continue;
    if (!r->rank) {
      unsigned *next=&claim_round.next[team][pool][seats!=0];
      r->rank=100-(*next*61)%100;
      *next=(*next+1)%100;
    }
    r->watch=true;
    rank=r->rank;
    break;
  }
  /* If this very long round filled the table, a new entity's hash stays stable.
     Eviction would let another bot reroll the same reserved driver's seat. */
  ReleaseSRWLockExclusive(&claim_lock);
  return rank;
}

/* Check only previously ranked vacancies and only a few at a time. Read the
   live seat object / deployment reservation, including human acquisitions.
   A failed read stops polling a stale pointer; it cannot reroll a vacancy. */
static void observe_vehicle_claims(ULONGLONG now) {
  if (!claim_active) return;
  ClaimResource samples[16];
  unsigned slots[16],n=0;
  AcquireSRWLockExclusive(&claim_lock);
  if (!claim_round.used || now<claim_round.next_observe) {
    ReleaseSRWLockExclusive(&claim_lock);
    return;
  }
  claim_round.next_observe=now+200;
  Addr world=claim_round.world;
  unsigned generation=claim_round.generation;
  for (unsigned i=0;i<CLAIM_CAPACITY && n<16;++i) {
    unsigned slot=claim_round.cursor++&(CLAIM_CAPACITY-1);
    if (claim_round.rows[slot].watch) {
      slots[n]=slot;
      samples[n++]=claim_round.rows[slot];
    }
  }
  ReleaseSRWLockExclusive(&claim_lock);
  if (!n || generation!=spot_int(repair_mod+MOD_GENERATION) || world!=spot_ptr(repair_mod+0xbadbe8)) return;
  for (unsigned i=0;i<n;++i) {
    const ClaimResource *s=&samples[i];
    Addr field=0,occupant=0;
    bool known, used=false;
    if (s->seats) {
      known=spot_read(s->entity+0x1c0,&field,sizeof(field));
      if (known && field==s->seats) {
        Addr seat=spot_ptr(field);
        known=seat && spot_read(seat+0xa8,&occupant,sizeof(occupant));
      }
      used=known && (field!=s->seats || occupant);
    } else {
      BYTE enabled;
      known=spot_read(s->entity+0x2bc,&enabled,1);
      if (known && enabled) {
        known=spot_read(s->entity+0x328,&field,sizeof(field)) &&
              (!field || spot_read(field,&occupant,sizeof(occupant)));
      }
      used=known && (!enabled || occupant);
    }
    if (known && !used) continue;
    AcquireSRWLockExclusive(&claim_lock);
    ClaimResource *r=&claim_round.rows[slots[i]];
    if (claim_round.world==world && claim_round.generation==generation &&
        r->entity==s->entity && r->seats==s->seats && r->rank==s->rank) {
      r->watch=false;
      if (used) r->rank=0;
    }
    ReleaseSRWLockExclusive(&claim_lock);
  }
}

static bool claim_allowed(enum ClaimKind kind,unsigned team,Addr entity,Addr seats) {
  if (kind==CLAIM_UNKNOWN || claim_percent[kind]==100 || !entity || !playing_team(team)) return true;
  if (!claim_percent[kind]) return false;
  Addr world=spot_ptr(repair_mod+0xbadbe8);
  unsigned generation=__atomic_load_n((unsigned *)(repair_mod+MOD_GENERATION),__ATOMIC_RELAXED);
  return claim_rank(world,generation,team,claim_types[kind].pool,entity,seats)<=claim_percent[kind];
}

/* Only BF1BOT's one-based identities in its current 0..254 roster may lose an
   entrance. This check also applies when a cached seat request outlives a bot. */
static unsigned claim_bot_team(Addr player,unsigned bot) {
  if (!player || bot>=255) return 0;
  unsigned count=spot_int(repair_mod+0xbadc18);
  if (bot>=count || count>255 || spot_ptr(repair_mod+0xbb1c00+8*bot)!=player ||
      spot_ptr(player+0x38)!=(UINT64_C(0x4246314400000000)+bot+1)) return 0;
  return spot_int(player+0x1c34);
}

/* A deployment row is a native point, its team and up to sixteen 48-byte
   mapping keys. All callers are within the stock, bot-only candidate loops. */
typedef struct { Addr point; unsigned team,count; char keys[16][48]; } ClaimDeployRow;
_Static_assert(sizeof(ClaimDeployRow)==0x310,"vehicle deployment census row");
static bool claim_point(const ClaimDeployRow *row,const char *model,unsigned bot) {
  enum ClaimKind kind=claim_deploy_kind(model);
  if (!row || kind==CLAIM_UNKNOWN || claim_percent[kind]==100 || bot>=255) return true;
  unsigned team=claim_bot_team(spot_ptr(repair_mod+0xbb1c00+8*bot),bot);
  return team!=row->team || claim_allowed(kind,team,row->point,0);
}

static const char *claim_tank_choice(const char *const *keys,unsigned count,unsigned bot,const ClaimDeployRow *row) {
  typedef const char *(*ChooseTank)(const char *const *,unsigned,unsigned);
  ChooseTank choose=(ChooseTank)(repair_mod+0x7bb80);
  const char *selected=choose(keys,count,bot);
  if (!selected || count>16) return selected;
  if (pro_stress_bot((int)bot)) {
    for (unsigned i=0;i<count;++i) {
      enum ClaimKind candidate=claim_deploy_kind(keys[i]);
      if ((candidate==CLAIM_HEAVY || candidate==CLAIM_LANDSHIP) && claim_point(row,keys[i],bot))
        return keys[i];
    }
  }
  if (claim_point(row,selected,bot)) return selected;
  /* The upstream armored selector gives heavy tanks and landships equal
     priority. Its truck fallback only runs on points lacking both. A reserved
     tank point must not suddenly become a bot truck spawn. */
  enum ClaimKind kind=claim_deploy_kind(selected);
  if (kind!=CLAIM_HEAVY && kind!=CLAIM_LANDSHIP) return NULL;
  enum ClaimKind alternate=(kind==CLAIM_HEAVY) ? CLAIM_LANDSHIP : CLAIM_HEAVY;
  for (unsigned i=0;i<count;++i)
    if (claim_deploy_kind(keys[i])==alternate && claim_point(row,keys[i],bot)) return keys[i];
  return NULL;
}

static bool claim_driver_allowed(Addr player,Addr entity) {
  if (!claim_active || !player || !entity) return true;
  Addr id=spot_ptr(player+0x38);
  if ((id>>8)!=(UINT64_C(0x4246314400000000)>>8)) return true;
  unsigned team=claim_bot_team(player,(unsigned)(id&255)-1);
  if (!playing_team(team)) return true;
  Addr seats=spot_ptr(entity+0x1c0), data=spot_ptr(entity+0x30);
  char model[sizeof(((CrewSnapshot *)0)->model)];
  if (!seats || !read_game_string(spot_ptr(data+0x1d8),model,sizeof(model))) return true;
  return claim_allowed(claim_hull_kind(model),team,entity,seats);
}

/* Read the actual occupant first. Only a vacant driver seat can appear taken
   to a bot; the same planner can continue looking for a passenger seat. */
static Addr claim_planned_occupant(Addr address,const CrewSnapshot *v,unsigned seat,unsigned bot) {
  Addr occupant=((CrewRead)(repair_mod+0x413e0))(address);
  if (occupant || seat || bot>=255 || !v->seats) return occupant;
  unsigned team=claim_bot_team(spot_ptr(repair_mod+0xbb1c00+8*bot),bot);
  if (!playing_team(team) || (v->team && v->team!=team)) return occupant;
  return claim_allowed(claim_hull_kind(v->model),team,v->entity,v->seats) ? 0 : UINTPTR_MAX;
}

static BYTE claim_enter(Addr player,Addr entity,unsigned seat) {
  if (!seat && !claim_driver_allowed(player,entity)) return 0;
  Addr game=__atomic_load_n((Addr *)(repair_mod+0xeca360),__ATOMIC_RELAXED);
  return ((NativeSeatEnter)(game+0xd461d0))(player,entity,seat);
}
