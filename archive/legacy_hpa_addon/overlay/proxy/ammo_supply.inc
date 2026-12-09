/* BF1BOT classifies AmmoCrate, AmmoBag and AmmoPouch as kind 3. Its stock
   classifier reads the chosen bot/slot asset from this same table at a8f90. */
enum { CRATE_BOTS=254, CRATE_PLAYERS=255, CRATE_TASK_TICKS=480,
       CRATE_NEARBY_TICKS=900, CRATE_RETRY_TICKS=3600,
       SUPPLY_SAME_SPOT_TICKS=450, SUPPLY_RECIPIENT_TICKS=300 };
typedef struct { Addr asset; unsigned generation; bool crate; } SupplyGadget;
typedef struct {
  Addr player, body, task;
  unsigned generation, supplier;
  uint64_t tick;
  SpotVec position;
  int reserve;
  bool delivered;
} CrateRecipient;
typedef struct {
  SpotVec position;
  uint64_t tick;
  unsigned generation;
  bool valid;
} CrateDrop;

static SupplyGadget supply_gadgets[CRATE_BOTS][2];
static CrateRecipient crate_recipients[CRATE_PLAYERS];
static CrateDrop crate_drops[CRATE_BOTS];
static CrateDrop supply_bot_drops[CRATE_BOTS][2];
static CrateDrop supply_target_drops[CRATE_PLAYERS][2];
static SRWLOCK crate_supply_lock=SRWLOCK_INIT;

static bool supply_crate_equipped(unsigned bot,unsigned slot,unsigned generation) {
  if (bot>=CRATE_BOTS || (slot!=2 && slot!=5)) return false;
  Addr asset=__atomic_load_n((Addr *)(p1_mod+0xeb5540+8*(16*bot+slot)),__ATOMIC_RELAXED);
  if (!asset) return false;
  SupplyGadget *entry=&supply_gadgets[bot][slot==5];
  AcquireSRWLockShared(&crate_supply_lock);
  SupplyGadget cached=*entry;
  ReleaseSRWLockShared(&crate_supply_lock);
  if (cached.asset==asset && cached.generation==generation) return cached.crate;
  char path[192];
  if (!elite_read_name(asset,path,sizeof(path))) return false;
  bool crate=is_ammo_crate(path);
  AcquireSRWLockExclusive(&crate_supply_lock);
  *entry=(SupplyGadget){asset,generation,crate};
  ReleaseSRWLockExclusive(&crate_supply_lock);
  return crate;
}

static bool near_supply_crate(SpotVec a,SpotVec b) {
  float dx=a.x-b.x,dy=a.y-b.y,dz=a.z-b.z;
  return dx*dx+dy*dy+dz*dz<=16.0f;
}

/* Called with the supply lock held. A delivery is local to this position.
   A new life, changed reserve or a teammate elsewhere can create fresh demand.
   The upper retry limit also covers boxes that were destroyed or missed. */
static bool crate_already_served(unsigned bot,unsigned slot,Addr player,Addr body,int reserve,
                                 SpotVec position,uint64_t now,unsigned generation) {
  const CrateDrop *drop=&crate_drops[bot];
  if (drop->valid && drop->generation==generation && now>=drop->tick &&
      now-drop->tick<CRATE_NEARBY_TICKS && near_supply_crate(drop->position,position)) return true;
  if (slot>=CRATE_PLAYERS) return false;
  const CrateRecipient *r=&crate_recipients[slot];
  if (r->player!=player || r->body!=body || r->generation!=generation || now<r->tick) return false;
  uint64_t elapsed=now-r->tick;
  if (r->delivered)
    return near_supply_crate(r->position,position) &&
           (elapsed<CRATE_NEARBY_TICKS || (elapsed<CRATE_RETRY_TICKS && reserve>=r->reserve));
  if (r->task && elapsed<=CRATE_TASK_TICKS &&
      __atomic_load_n((uint64_t *)(r->task+0x30),__ATOMIC_RELAXED)==r->tick &&
      __atomic_load_n((Addr *)(r->task+8),__ATOMIC_RELAXED)==player &&
      __atomic_load_n((Addr *)(r->task+0x10),__ATOMIC_RELAXED)==body &&
      __atomic_load_n((unsigned *)(r->task+0x18),__ATOMIC_RELAXED)==3 &&
      __atomic_load_n((unsigned *)(r->task+0x20),__ATOMIC_RELAXED)<3) return true;
  /* A failed approach gives this supplier time to choose a different ally.
     Another soldier carrying a crate can still take over immediately. */
  return bot==r->supplier && elapsed<CRATE_NEARBY_TICKS &&
         reserve>=r->reserve && near_supply_crate(r->position,position);
}

static bool reserve_supply_crate(Addr task,unsigned bot) {
  unsigned generation=__atomic_load_n((unsigned *)(p1_mod+MOD_GENERATION),__ATOMIC_RELAXED);
  if (!supply_crate_equipped(bot,spot_int(task+0x1c),generation)) return true;
  Addr player=spot_ptr(task+8),body=spot_ptr(task+0x10);
  unsigned slot=spot_int(player+0x1d08);
  if (!player || !body || slot>=CRATE_PLAYERS) return true;
  uint64_t tick=*(const uint64_t *)(task+0x30);
  int reserve=*(const int *)(task+0xbc);
  SpotVec position;
  memcpy(&position,(const void *)(task+0xac),sizeof(position));
  AcquireSRWLockExclusive(&crate_supply_lock);
  bool available=!crate_already_served(bot,slot,player,body,reserve,position,tick,generation);
  if (available)
    crate_recipients[slot]=(CrateRecipient){.player=player,.body=body,.task=task,.generation=generation,
        .supplier=bot,.tick=tick,.reserve=reserve,.position=position};
  ReleaseSRWLockExclusive(&crate_supply_lock);
  if (!available) {
    *(const char **)(task+0x428)="crate_already_assigned";
    *(unsigned *)(task+0x20)=3; /* normal task cleanup, before equip/fire */
  }
  return available;
}

/* The native discharge flag also fires when a charge moves from reserve to
   the loaded slot. Only a net loss can release the crate task. An unchanged
   -1 sentinel cancels from the comparison; transitions to unreadable do not. */
static bool supply_drop_throttled(unsigned bot, unsigned recipient, unsigned kind,
                                  SpotVec target_pos, uint64_t now, unsigned generation) {
  if (kind!=2 && kind!=3) return false;
  unsigned k=kind-2;
  AcquireSRWLockShared(&crate_supply_lock);
  bool blocked=false;
  if (bot<CRATE_BOTS) {
    const CrateDrop *bd=&supply_bot_drops[bot][k];
    if (bd->valid && bd->generation==generation && now>=bd->tick &&
        now-bd->tick<SUPPLY_SAME_SPOT_TICKS && near_supply_crate(bd->position,target_pos))
      blocked=true;
  }
  if (!blocked && recipient<CRATE_PLAYERS) {
    const CrateDrop *td=&supply_target_drops[recipient][k];
    if (td->valid && td->generation==generation && now>=td->tick &&
        now-td->tick<SUPPLY_RECIPIENT_TICKS && near_supply_crate(td->position,target_pos))
      blocked=true;
  }
  ReleaseSRWLockShared(&crate_supply_lock);
  return blocked;
}

static void supply_record_drop(unsigned bot, unsigned recipient, unsigned kind,
                               SpotVec pos, uint64_t now, unsigned generation) {
  if ((kind!=2 && kind!=3) || !isfinite(pos.x) || !isfinite(pos.y) || !isfinite(pos.z)) return;
  unsigned k=kind-2;
  AcquireSRWLockExclusive(&crate_supply_lock);
  if (bot<CRATE_BOTS) supply_bot_drops[bot][k]=(CrateDrop){pos,now,generation,true};
  if (recipient<CRATE_PLAYERS) supply_target_drops[recipient][k]=(CrateDrop){pos,now,generation,true};
  ReleaseSRWLockExclusive(&crate_supply_lock);
}

static void supply_crate_discharged(Addr task,unsigned bot,const SpotVec *from,const int *charges) {
  const int *initial=(const int *)(task+0xc0);
  for (unsigned i=0;i<2;i++)
    if ((initial[i]<0 || charges[i]<0) && (initial[i]!=-1 || charges[i]!=-1)) return;
  if ((int64_t)charges[0]+charges[1]>=(int64_t)initial[0]+initial[1]) return;
  unsigned generation=__atomic_load_n((unsigned *)(p1_mod+MOD_GENERATION),__ATOMIC_RELAXED);
  uint64_t now=__atomic_load_n((uint64_t *)(p1_mod+MOD_TICK),__ATOMIC_RELAXED);
  unsigned kind=spot_int(task+0x18);
  Addr player=spot_ptr(task+8),body=spot_ptr(task+0x10);
  unsigned slot=player ? spot_int(player+0x1d08) : CRATE_PLAYERS;
  if (from && (kind==2 || kind==3))
    supply_record_drop(bot,slot,kind,*from,now,generation);
  if (!supply_crate_equipped(bot,spot_int(task+0x1c),generation)) return;
  if (from && isfinite(from->x) && isfinite(from->y) && isfinite(from->z)) {
    AcquireSRWLockExclusive(&crate_supply_lock);
    crate_drops[bot]=(CrateDrop){*from,now,generation,true};
    if (player && body && slot<CRATE_PLAYERS)
      crate_recipients[slot]=(CrateRecipient){.player=player,.body=body,.generation=generation,.tick=now,
          .position=*from,.reserve=*(const int *)(task+0xbc),.delivered=true};
    ReleaseSRWLockExclusive(&crate_supply_lock);
  }
  if (!*(const char **)(task+0x428)) *(const char **)(task+0x428)="crate_discharged";
  *(unsigned *)(task+0x20)=3;
}
