/* Rank the owned bot slots once per round. Reuse that ranking while the
   native roster fills or changes size, and across individual bot respawns. */
enum {
  PRO_BOT_SLOTS=254, PRO_BOT_PERCENT=15, PRO_BOT_DAMAGE_PCT=125,
  PRO_BOT_INCOMING_PCT=80, PRO_BOT_AIM_PCT=65,
  PRO_BOT_REACTION_PCT=50, PRO_BOT_RESPAWN_EXTRA_PCT=50,
  PRO_BOT_NATIVE_REACTION_PCT=10,
  PRO_BOT_TURN_TAU_PCT=45, PRO_BOT_TURN_RATE_PCT=200,
  PRO_BOT_BURST_DIST_PCT=45, PRO_BOT_SEMI_BONUS_PCT=60,
  PRO_BOT_ADS_BONUS_PCT=150,
  PRO_BOT_HEAD_BIAS_CM=22, PRO_BOT_FIRE_CONE_PCT=160,
  PRO_STRESS_DAMAGE_PCT=200, PRO_STRESS_INCOMING_PCT=50, PRO_STRESS_AIM_PCT=5,
  PRO_STRESS_REACTION_PCT=15, PRO_STRESS_RESPAWN_EXTRA_PCT=0,
  PRO_STRESS_TURN_TAU_PCT=20, PRO_STRESS_TURN_RATE_PCT=350,
  PRO_STRESS_BURST_DIST_PCT=0, PRO_STRESS_SEMI_BONUS_PCT=150,
  PRO_STRESS_ADS_BONUS_PCT=400,
  PRO_STRESS_HEAD_BIAS_CM=30, PRO_STRESS_FIRE_CONE_PCT=220,
  PRO_STRESS_SPOT_COOLDOWN_PCT=25, PRO_STRESS_MORTAR_SPREAD_PCT=20,
  PRO_STRESS_SMOKE_PCT=60, PRO_STRESS_COOLDOWN_PCT=25
};
static bool pro_bots_enabled, pro_bots_stress;
static _Thread_local bool pro_grenade_active;
static SRWLOCK pro_bots_lock=SRWLOCK_INIT;
static struct {
  Addr world;
  unsigned generation, count, owned;
  BYTE order[PRO_BOT_SLOTS];
  bool selected[PRO_BOT_SLOTS], aim_reported[PRO_BOT_SLOTS];
} pro_bots;

static void pro_bot_order(BYTE order[PRO_BOT_SLOTS], uint32_t seed) {
  for (unsigned i=0;i<PRO_BOT_SLOTS;++i) order[i]=(BYTE)i;
  for (unsigned n=PRO_BOT_SLOTS;n>1;--n) {
    seed^=seed<<13;
    seed^=seed>>17;
    seed^=seed<<5;
    unsigned j=seed%n;
    BYTE last=order[n-1];
    order[n-1]=order[j];
    order[j]=last;
  }
}

static void pro_bot_update(Addr world, unsigned generation, unsigned count, unsigned owned) {
  if (!world || count>PRO_BOT_SLOTS || owned>PRO_BOT_SLOTS) return;
  AcquireSRWLockExclusive(&pro_bots_lock);
  bool new_round=world!=pro_bots.world || generation!=pro_bots.generation;
  if (!new_round && count==pro_bots.count && owned>=pro_bots.owned) {
    pro_bots.owned=owned;
    ReleaseSRWLockExclusive(&pro_bots_lock);
    return;
  }
  if (new_round) {
    LARGE_INTEGER clock={0};
    QueryPerformanceCounter(&clock);
    uint32_t seed=(uint32_t)clock.QuadPart ^ (uint32_t)(clock.QuadPart>>32) ^
                  (uint32_t)world ^ generation ^ GetCurrentProcessId();
    pro_bot_order(pro_bots.order,seed ? seed : 1);
    pro_bots.world=world;
    pro_bots.generation=generation;
    memset(pro_bots.selected,0,sizeof pro_bots.selected);
    memset(pro_bots.aim_reported,0,sizeof pro_bots.aim_reported);
  }
  pro_bots.count=count;
  pro_bots.owned=owned;
  /* Existing bots already published their names. Only reassign vacant slots. */
  memset(pro_bots.selected+owned,0,sizeof pro_bots.selected-owned*sizeof pro_bots.selected[0]);
  memset(pro_bots.aim_reported+owned,0,sizeof pro_bots.aim_reported-owned*sizeof pro_bots.aim_reported[0]);
  unsigned quota=(count*PRO_BOT_PERCENT+50)/100;
  unsigned selected=0;
  for (unsigned slot=0;slot<owned;++slot) selected+=pro_bots.selected[slot];
  for (unsigned i=0;i<PRO_BOT_SLOTS && selected<quota;++i) {
    unsigned slot=pro_bots.order[i];
    if (slot<owned || slot>=count) continue;
    pro_bots.selected[slot]=true;
    ++selected;
  }
  char slots[4*((PRO_BOT_SLOTS*PRO_BOT_PERCENT+50)/100)+1]="";
  size_t used=0;
  for (unsigned slot=0;slot<PRO_BOT_SLOTS;++slot) {
    if (pro_bots.selected[slot])
      used+=(size_t)snprintf(slots+used,sizeof slots-used,"%s%u",used ? "," : "",slot);
  }
  ReleaseSRWLockExclusive(&pro_bots_lock);
  if (count) plog("pro_bots generation=%u roster=%u selected=%u slots=%s damage_pct=%u",
                  generation,count,selected,selected ? slots : "-",
                  pro_bots_stress ? PRO_STRESS_DAMAGE_PCT : PRO_BOT_DAMAGE_PCT);
}

static bool pro_bot_selected(int bot, Addr world, unsigned generation) {
  if ((unsigned)bot>=PRO_BOT_SLOTS || !world) return false;
  AcquireSRWLockShared(&pro_bots_lock);
  bool selected=world==pro_bots.world && generation==pro_bots.generation && pro_bots.selected[bot];
  ReleaseSRWLockShared(&pro_bots_lock);
  return selected;
}

static bool pro_bot_current(int bot) {
  return pro_bots_enabled && spot_game && p1_mod && (unsigned)bot<PRO_BOT_SLOTS &&
    pro_bot_selected(bot,spot_ptr(spot_game+SERVER_WORLD),spot_int(p1_mod+MOD_GENERATION));
}

static bool pro_stress_bot(int bot) { return pro_bots_stress && pro_bot_current(bot); }

static unsigned pro_spot_cooldown(unsigned bot,unsigned base) {
  return pro_stress_bot((int)bot) ? base*PRO_STRESS_SPOT_COOLDOWN_PCT/100 : base;
}

static bool pro_bot_first_aim(unsigned bot) {
  AcquireSRWLockExclusive(&pro_bots_lock);
  bool first=pro_bots.selected[bot] && !pro_bots.aim_reported[bot];
  if (first) pro_bots.aim_reported[bot]=true;
  ReleaseSRWLockExclusive(&pro_bots_lock);
  return first;
}

