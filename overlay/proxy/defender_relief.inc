enum {
  RELIEF_GOALS=64, RELIEF_LIMIT=16, RELIEF_RESERVE=4, RELIEF_NEEDS_WRITE=-2,
  OPS_ATK_PRIMARY_PCT=70, OPS_ATK_DEFEND_OWNED_PCT=15
};

typedef struct {
  SpotVec center;
  ULONGLONG pressure_since, quiet_since, threat_since;
  unsigned enemies, nearby;
  bool valid;
} ReliefGoal;

typedef struct {
  Addr player, body;
  unsigned team;
  SpotVec pos;
  bool alive;
  BYTE next;
} ReliefSoldier;

typedef struct {
  Addr body;
  unsigned bot, life, destination;
  int home;
  bool leaving, incoming;
} ReliefOrder;

static SRWLOCK relief_lock=SRWLOCK_INIT;
typedef struct { unsigned bot,dest; int home,gap; ULONGLONG ms; bool lend; } ReliefEvent;
static ReliefEvent relief_events[128];
static unsigned relief_pending,relief_dropped;

/* The decision already holds relief_lock. Only the watchdog opens a log file. */
static void relief_record(ReliefOrder *order,bool lend,int gap) {
  if (relief_pending==128) { ++relief_dropped; return; }
  relief_events[relief_pending++]=(ReliefEvent){order->bot,order->destination,order->home,gap,GetTickCount64(),lend};
}
static void relief_flush(void) {
  ReliefEvent events[128];
  AcquireSRWLockExclusive(&relief_lock);
  unsigned n=relief_pending,dropped=relief_dropped;
  memcpy(events,relief_events,n*sizeof(*events));
  relief_pending=relief_dropped=0;
  ReleaseSRWLockExclusive(&relief_lock);
  for (unsigned i=0;i<n;i++) {
    ReliefEvent e=events[i];
    plog("defender_relief bot=%u action=%s home=%d target=%u gap=%d at_ms=%llu",
         e.bot,e.lend?"lend":"release",e.home,e.dest,e.gap,e.ms);
  }
  if (dropped) plog("defender_relief dropped_events=%u",dropped);
}
static struct {
  Addr world;
  unsigned generation, sector, count;
  ULONGLONG next_sample;
  uint64_t pressured;
  ReliefGoal goals[RELIEF_GOALS];
  ReliefSoldier soldiers[255];
  BYTE row_heads[256];
  ReliefOrder orders[RELIEF_LIMIT];
} relief;

/* The hook and these aligned counters share the loaded BF1BOT module's
   lifetime. World, player and objective data still use the guarded readers. */
static unsigned relief_counter(unsigned rva) {
  return __atomic_load_n((const unsigned *)(repair_mod+rva),__ATOMIC_RELAXED);
}

static void relief_release(ReliefOrder *loan) {
  relief_record(loan,false,0);
  *loan=(ReliefOrder){0};
}

static bool relief_near(const ReliefGoal *goal, SpotVec position) {
  return distance_xz2(goal->center,position)<85.0f*85.0f;
}

/* Bucket links are row index + 1. The native snapshot can contain both an old
   body and its replacement, or duplicate rows for the same player. */
static unsigned relief_bucket(Addr player, Addr body) {
  return (unsigned)(((player^(body>>4))*UINT64_C(11400714819323198485))>>56);
}

static const ReliefSoldier *relief_find(Addr player, Addr body) {
  unsigned link=relief.row_heads[relief_bucket(player,body)];
  while (link) {
    const ReliefSoldier *s=relief.soldiers+link-1;
    if (s->player==player && s->body==body) return s;
    link=s->next;
  }
  return NULL;
}

static void relief_sample(Addr world, unsigned team, ULONGLONG now) {
  Addr mod=repair_mod;
  unsigned generation=relief_counter(MOD_GENERATION), sector=spot_int(world+0x70);
  if (relief.world!=world || relief.generation!=generation || relief.sector!=sector) {
    for (unsigned i=0;i<RELIEF_LIMIT;++i)
      if (relief.orders[i].body) relief_release(relief.orders+i);
    memset(&relief,0,sizeof relief);
    relief.world=world;
    relief.generation=generation;
    relief.sector=sector;
  }
  if (now<relief.next_sample) return;
  relief.next_sample=now+500;
  static BYTE rows[255][64];
  unsigned count=spot_int(mod+MOD_SOLDIER_COUNT), goals=spot_int(mod+0x7f3898);
  uint64_t allowed=spot_ptr(mod+0x3153d8+team*8);
  if (!allowed) allowed=spot_ptr(mod+0x3153d0);
  bool fresh=goals<=RELIEF_GOALS && count<=255 && count &&
             sector==spot_int(mod+0x8f58dc) &&
             spot_read(mod+MOD_SOLDIER_ROWS,rows,count*sizeof rows[0]);
  relief.count=fresh ? count : 0;
  memset(relief.row_heads,0,sizeof relief.row_heads);
  for (unsigned n=relief.count;n;--n) {
    unsigned i=n-1;
    ReliefSoldier *s=relief.soldiers+i;
    memcpy(&s->player,rows[i],sizeof s->player);
    memcpy(&s->body,rows[i]+8,sizeof s->body);
    memcpy(&s->pos,rows[i]+0x10,sizeof s->pos);
    memcpy(&s->team,rows[i]+0x1c,sizeof s->team);
    s->alive=rows[i][0x20]!=0;
    if (s->alive && s->team==team) {
      unsigned bucket=relief_bucket(s->player,s->body);
      s->next=relief.row_heads[bucket];
      relief.row_heads[bucket]=(BYTE)n;
    }
  }
  relief.pressured=0;
  for (unsigned i=0;i<RELIEF_GOALS;++i) {
    ReliefGoal *g=relief.goals+i;
    Addr row=mod+0x3145a0+56*i;
    Addr objective=fresh && i<goals && (allowed>>i&1) ? spot_ptr(row) : 0;
    unsigned flags=0, enemies=0;
    if (objective) {
      BYTE status=0;
      if (spot_read(objective+0x2fc,&status,1)) flags=status;
      enemies=spot_int(mod+0x8f0750+4*(3*i+team));
    }
    if (!objective || (flags&0x12)!=0x12 || spot_int(objective+0x180)!=team ||
        enemies>255 || !spot_read(row+8,&g->center,sizeof g->center) ||
        !isfinite(g->center.x) || !isfinite(g->center.z)) {
      *g=(ReliefGoal){0};
      continue;
    }
    g->valid=true;
    g->enemies=enemies;
    if (enemies) {
      relief.pressured|=UINT64_C(1)<<i;
      if (!g->pressure_since) g->pressure_since=now;
      g->quiet_since=0;
    } else {
      if (!g->quiet_since) g->quiet_since=now;
      g->pressure_since=0;
    }
    g->nearby=0;
    for (unsigned j=0;j<relief.count;++j) {
      const ReliefSoldier *s=relief.soldiers+j;
      if (s->alive && s->team==team && relief_near(g,s->pos)) ++g->nearby;
    }
    if (enemies>=2 || enemies>g->nearby) {
      if (!g->threat_since) g->threat_since=now;
    } else g->threat_since=0;
  }
  for (unsigned i=0;i<RELIEF_LIMIT;++i) {
    ReliefOrder *loan=relief.orders+i;
    if (!loan->body) continue;
    if ((loan->home>=0 && !relief.goals[loan->home].valid) || !relief.goals[loan->destination].valid) {
      relief_release(loan);
      continue;
    }
    Addr owner=spot_ptr(mod+0xbb1c00+8*loan->bot);
    if (spot_ptr(owner+0x1d18)!=loan->body || spot_int(owner+0x1c34)!=team ||
        relief_counter(0xebf410+4*loan->bot)!=loan->life) {
      relief_release(loan);
      continue;
    }
    const ReliefSoldier *s=relief_find(owner,loan->body);
    if (s) {
      loan->leaving=loan->home>=0 && relief_near(relief.goals+loan->home,s->pos);
      loan->incoming=!relief_near(relief.goals+loan->destination,s->pos);
    } else relief_release(loan);
  }
}

/* A transfer is a loan, not a new permanent assignment. Keep the source
   garrison and hand control back to the stock goal when pressure reverses. */
static int relief_choose(int home, unsigned bot, unsigned life, Addr body,
                         const SpotVec *position, ULONGLONG now, bool commit) {
  const ReliefGoal *source=home>=0 ? relief.goals+home : NULL;
  ReliefOrder *empty=NULL;
  unsigned leaving=0, incoming[RELIEF_GOALS]={0};
  for (unsigned i=0;i<RELIEF_LIMIT;++i) {
    ReliefOrder *loan=relief.orders+i;
    if (!loan->body) { if (!empty) empty=loan; continue; }
    if (loan->bot==bot) {
      ReliefGoal *dest=relief.goals+loan->destination;
      if (position && loan->life==life && loan->body==body && loan->home==home && dest->valid &&
          (!source || (source->valid && !(source->threat_since && now-source->threat_since>=2000))) &&
          !(dest->quiet_since && now-dest->quiet_since>=5000)) return (int)loan->destination;
      if (!commit) return RELIEF_NEEDS_WRITE;
      relief_release(loan);
      return home;
    }
    if (loan->home==home && loan->leaving) ++leaving;
    if (loan->incoming) ++incoming[loan->destination];
  }
  if (!empty || !position) return home;
  bool at_home=source && relief_near(source,*position);
  if (source) {
    unsigned reserve=RELIEF_RESERVE+3*source->enemies;
    if (!source->valid ||
        (source->enemies ? source->enemies>1 || source->nearby<reserve+leaving :
         !source->quiet_since || now-source->quiet_since<1000) ||
        (at_home && source->nearby<=reserve+leaving)) return home;
  }
  bool pro=pro_stress_bot((int)bot);
  int best=home, best_gap=0;
  bool best_near=false;
  /* Preserve the native per-bot tie order, including the wrap past goal 63. */
  unsigned start=(37*bot)%RELIEF_GOALS;
  uint64_t candidates=(relief.pressured>>start)|(relief.pressured<<((64-start)%64));
  while (candidates) {
    unsigned i=(start+(unsigned)__builtin_ctzll(candidates))%RELIEF_GOALS;
    candidates&=candidates-1;
    const ReliefGoal *dest=relief.goals+i;
    if ((int)i==home || !dest->valid || !dest->pressure_since || now-dest->pressure_since<(pro ? 250u : 1000u)) continue;
    bool at_dest=relief_near(dest,*position);
    if (!at_dest && source && distance_xz2(source->center,dest->center)>500.0f*500.0f) continue;
    int gap=(int)dest->enemies-(int)(dest->nearby+incoming[i]);
    if (pro && incoming[i]<2) gap+=2;
    // Keep defenders already holding a pressured point, even if another point has a larger gap.
    if ((at_dest && !best_near) || (at_dest==best_near && gap>best_gap)) {
      best=(int)i;
      best_gap=gap;
      best_near=at_dest;
    }
  }
  if (best!=home) {
    if (!commit) return RELIEF_NEEDS_WRITE;
    *empty=(ReliefOrder){.body=body,.bot=bot,.life=life,.destination=(unsigned)best,
                         .home=home,.leaving=at_home,.incoming=!best_near};
    relief_record(empty,true,best_gap);
  }
  return best;
}

static bool relief_resolve(int native_goal, int home, unsigned bot, Addr player,
                           Addr body, ULONGLONG now, bool commit, int *result) {
  if ((unsigned)home>=RELIEF_GOALS || !relief.goals[home].valid) home=-1;
  const ReliefSoldier *s=relief_find(player,body);
  int chosen=relief_choose(home,bot,relief_counter(0xebf410+4*bot),body,s ? &s->pos : NULL,now,commit);
  if (chosen==RELIEF_NEEDS_WRITE) return false;
  *result=chosen==home ? native_goal : chosen;
  return true;
}

static unsigned attacker_ops_bucket(unsigned bot, unsigned sector, unsigned generation) {
  uint32_t x=bot ^ (sector*0x9e3779b1u) ^ (generation*0x85ebca6bu);
  x=(x^(x>>16))*0x45d9f3bu;
  x=(x^(x>>16))*0x45d9f3bu;
  x^=x>>16;
  return x%100u;
}

static int attacker_ops_goal(int native_goal, unsigned bot, Addr world) {
  Addr mod=repair_mod;
  unsigned sector=spot_int(world+0x70);
  if (sector!=spot_int(mod+0x8f58dc)) return native_goal;
  unsigned total=spot_int(mod+0x7f3898);
  if (!total || total>RELIEF_GOALS) return native_goal;
  uint64_t allowed=spot_ptr(mod+0x3153d8+8);
  if (!allowed) allowed=spot_ptr(mod+0x3153d0);
  if (!allowed) return native_goal;
  unsigned owned[RELIEF_GOALS], unowned[RELIEF_GOALS];
  unsigned owned_n=0, unowned_n=0;
  uint64_t bits=allowed;
  while (bits) {
    unsigned i=(unsigned)__builtin_ctzll(bits);
    bits&=bits-1;
    if (i>=total) break;
    Addr objective=spot_ptr(mod+0x3145a0+56*i);
    BYTE status=0;
    if (!objective || !spot_read(objective+0x2fc,&status,1) || (status&0x12)!=0x12) continue;
    if (spot_int(objective+0x180)==1) owned[owned_n++]=i;
    else unowned[unowned_n++]=i;
  }
  if (!unowned_n) return native_goal;
  unsigned generation=relief_counter(MOD_GENERATION);
  unsigned pct=attacker_ops_bucket(bot,sector,generation);
  if (!owned_n) {
    if (unowned_n==1) return (int)unowned[0];
    unsigned primary=(sector+generation)%unowned_n;
    if (pct<OPS_ATK_PRIMARY_PCT) return (int)unowned[primary];
    unsigned other=(pct-OPS_ATK_PRIMARY_PCT)%(unowned_n-1);
    if (other>=primary) ++other;
    return (int)unowned[other];
  }
  if (pct<OPS_ATK_DEFEND_OWNED_PCT) return (int)owned[pct%owned_n];
  if (unowned_n==1) return (int)unowned[0];
  unsigned primary=(sector+generation)%unowned_n;
  unsigned sub_pct=((pct-OPS_ATK_DEFEND_OWNED_PCT)*100u)/(100u-OPS_ATK_DEFEND_OWNED_PCT);
  if (sub_pct<OPS_ATK_PRIMARY_PCT) return (int)unowned[primary];
  unsigned other=(sub_pct-OPS_ATK_PRIMARY_PCT)%(unowned_n-1);
  if (other>=primary) ++other;
  return (int)unowned[other];
}

static int defender_relief_goal(Addr player) {
  int goal=((int (*)(Addr))(repair_mod+0x9b480))(player);
  if (!repair_breakthrough()) return goal;
  Addr world=spot_ptr(repair_mod+0xbadbe8), body=spot_ptr(player+0x1d18);
  if (!world || !body) return goal;
  int atk_bot=owned_bot(player,1);
  if (atk_bot>=0) return attacker_ops_goal(goal,(unsigned)atk_bot,world);
  int bot=owned_bot(player,2);
  if (bot<0) return goal;
  int home=goal<0 ? (int)spot_int(repair_mod+0x330018+0x15a8*bot) : goal;
  int result=goal;
  AcquireSRWLockShared(&relief_lock);
  ULONGLONG now=GetTickCount64();
  bool resolved=relief.world==world && now<relief.next_sample &&
                relief.generation==relief_counter(MOD_GENERATION) && relief.sector==spot_int(world+0x70) &&
                relief_resolve(goal,home,(unsigned)bot,player,body,now,false,&result);
  ReleaseSRWLockShared(&relief_lock);
  if (resolved) return result;

  /* A concurrent loan may have filled the last vacancy while upgrading. */
  AcquireSRWLockExclusive(&relief_lock);
  now=GetTickCount64();
  relief_sample(world,2,now);
  relief_resolve(goal,home,(unsigned)bot,player,body,now,true,&result);
  ReleaseSRWLockExclusive(&relief_lock);
  return result;
}
