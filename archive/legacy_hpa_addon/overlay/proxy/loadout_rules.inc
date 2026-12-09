/* Rules are read once; only the native bot loadout builder uses them. */
#define LOADOUT_MAX_WEAPONS 256
#define LOADOUT_MAX_GADGETS 128
static unsigned banned_classes, loadout_mask, weapon_count, gadget_count;
enum { ENTENTE=1, CENTRAL=2, SHARED=3 };
static const struct { const char *id; unsigned side; } faction_families[]={
#include "faction_families.inc"
};
static unsigned class_weights[4]={25,25,25,25};
static unsigned faction_mode,team1_side,smoke_chance;
static bool weighted_classes,prefer_at,prefer_crate;
static _Thread_local bool plan_is_bot,plan_smoke,plan_pro;
static _Thread_local unsigned plan_side;
static char banned_weapons[LOADOUT_MAX_WEAPONS][64];
static char banned_gadgets[LOADOUT_MAX_GADGETS][64];
static WCHAR banned_text[LOADOUT_MAX_WEAPONS * 64];
static WCHAR gadget_text[LOADOUT_MAX_GADGETS * 64];
typedef struct { Addr player; unsigned team,generation,failed; uint64_t retry; } KitRetry;
static KitRetry kit_retries[256];

static bool parse_id_list(const WCHAR *text, char (*list)[64], unsigned max, unsigned *count) {
  *count=0;
  while (*text==' ' || *text=='\t') ++text;
  if (!*text) return true;
  for (;;) {
    unsigned len=0;
    if (*count==max) break;
    while ((*text>='A' && *text<='Z') || (*text>='a' && *text<='z') ||
           (*text>='0' && *text<='9') || *text=='_' || *text=='-') {
      if (len==63) goto invalid;
      list[*count][len++]=(char)*text++;
    }
    if (!len) break;
    list[(*count)++][len]=0;
    while (*text==' ' || *text=='\t') ++text;
    if (!*text) return true;
    if (*text++!=',') break;
    while (*text==' ' || *text=='\t') ++text;
  }
invalid:
  *count=0;
  return false;
}

static unsigned loadout_rules_config(void) {
  static const WCHAR *const keys[]={L"ban_assault",L"ban_medic",L"ban_support",L"ban_scout"};
  static const WCHAR *const weights[]={L"class_weight_assault",L"class_weight_medic",L"class_weight_support",L"class_weight_scout"};
  WCHAR mode[32],side[32];
  GetPrivateProfileStringW(L"rules",L"faction_weapons",L"off",mode,32,g_tweakpath);
  GetPrivateProfileStringW(L"rules",L"team1_faction",L"entente",side,32,g_tweakpath);
  mode[wcscspn(mode,L" \t;#")]=side[wcscspn(side,L" \t;#")]=0;
  faction_mode=!_wcsicmp(mode,L"strict") ? 2 : !_wcsicmp(mode,L"loose");
  team1_side=!_wcsicmp(side,L"central") ? CENTRAL : ENTENTE;
  prefer_at=profile_uint_setting(g_tweakpath,L"rules",L"prefer_antitank_gadgets",0,1)!=0;
  prefer_crate=GetPrivateProfileIntW(L"rules",L"prefer_ammo_crate",0,g_tweakpath)==1;
  smoke_chance=profile_uint_setting(g_tweakpath,L"rules",L"prefer_smoke_grenade",0,100);
  banned_classes=0;
  weighted_classes=false;
  unsigned legacy=0;
  for (unsigned i=0;i<4;i++) {
    class_weights[i]=profile_uint_setting(g_tweakpath,L"rules",weights[i],25,100);
    if (class_weights[i]!=class_weights[0]) weighted_classes=true;
    if (GetPrivateProfileIntW(L"rules",keys[i],0,g_tweakpath)==1) legacy|=1u<<i;
    if (!class_weights[i]) banned_classes|=1u<<i;
  }
  if (legacy!=15) banned_classes|=legacy; /* historical all-four legacy flags meant native selection */
  DWORD n=GetPrivateProfileStringW(L"rules",L"banned_weapons",L"",banned_text,
                                  LOADOUT_MAX_WEAPONS*64,g_tweakpath);
  weapon_count=0;
  if (n>=LOADOUT_MAX_WEAPONS*64-1 ||
      !parse_id_list(banned_text,banned_weapons,LOADOUT_MAX_WEAPONS,&weapon_count))
    plog("bot_loadout: invalid banned_weapons list; ignoring weapon rule");
  n=GetPrivateProfileStringW(L"rules",L"banned_gadgets",L"",gadget_text,
                             LOADOUT_MAX_GADGETS*64,g_tweakpath);
  gadget_count=0;
  if (n>=LOADOUT_MAX_GADGETS*64-1 ||
      !parse_id_list(gadget_text,banned_gadgets,LOADOUT_MAX_GADGETS,&gadget_count))
    plog("bot_loadout: invalid banned_gadgets list; ignoring gadget rule");
  if (weapon_count || gadget_count || banned_classes)
    plog("bot_loadout: classes=%u banned_weapons=%u banned_gadgets=%u",
         banned_classes,weapon_count,gadget_count);
  if (weighted_classes || faction_mode || prefer_at || smoke_chance)
    plog("bot_pool faction=%s team1=%s weights=%u/%u/%u/%u antitank=%u smoke_pct=%u",
         faction_mode==2 ? "strict" : faction_mode ? "loose" : "off",team1_side==ENTENTE ? "entente" : "central",
         class_weights[0],class_weights[1],class_weights[2],class_weights[3],(unsigned)prefer_at,smoke_chance);
  return (banned_classes || weighted_classes || prefer_at || prefer_crate || smoke_chance || faction_mode ? 1u:0u) |
         (weapon_count || faction_mode==2 ? 2u:0u) | (gadget_count?8u:0u);
}

/* The loadout builder only ever equips AI soldiers, but a human identity must
   never be rewritten. This runs once per loadout build inside the spawn burst,
   so it uses guarded memory reads only (ReadProcessMemory): local_identity()
   reaches into a native predicate, which is far too heavy for this path. */
static bool loadout_person_bot(Addr person) {
  Addr id=spot_ptr(person+0x38);
  return id>UINT64_C(0x4246314400000000) && (id>>8)==(UINT64_C(0x4246314400000000)>>8);
}

/* Match either the variant asset name (U_Mortar_HE) or its model folder (Mortar). */
static bool path_in_list(const char *path, const char (*list)[64], unsigned count) {
  const char *leaf=strrchr(path,'/');
  if (!leaf || leaf==path || !leaf[1]) return false;
  const char *model=leaf;
  while (model>path && model[-1]!='/') --model;
  size_t n=(size_t)(leaf-model);
  for (unsigned i=0;i<count;i++) {
    const char *id=list[i];
    if (!_stricmp(leaf+1,id) || (strlen(id)==n && !_strnicmp(model,id,n))) return true;
  }
  return false;
}

static unsigned weapon_side(const char *path) {
  const char *leaf=strrchr(path,'/');
  if (!leaf || _strnicmp(leaf+1,"U_",2)) return 0;
  leaf+=3;
  size_t len=strcspn(leaf,"_");
  unsigned low=0,high=sizeof(faction_families)/sizeof(*faction_families);
  while (low<high) {
    unsigned mid=(low+high)/2;
    const char *id=faction_families[mid].id;
    int cmp=_strnicmp(leaf,id,len);
    if (!cmp && !id[len]) return faction_families[mid].side;
    if (cmp>0) low=mid+1;
    else high=mid;
  }
  return 0;
}

static bool faction_denied(const char *path) {
  return faction_mode==2 && plan_side && !(weapon_side(path)&plan_side);
}

/* Pass -1 runs before native passes 0/1; a missing or banned preference never empties a slot. */
static bool prefer_slot(unsigned slot,unsigned cls) {
  return plan_is_bot && cls<4 && ((slot<2 && faction_mode==1 && plan_side) ||
         ((slot==2 || slot==5) && ((cls==2 && (prefer_crate || plan_pro)) || (cls==0 && (prefer_at || plan_pro)) || (cls==1 && plan_pro))) ||
         (slot==6 && plan_smoke));
}
static bool gadget_is_banned(const char *path);
static bool preferred_asset(const char *path,unsigned slot,unsigned cls) {
  if (slot<2) return (weapon_side(path)&plan_side)!=0;
  if (gadget_is_banned(path)) return false;
  if (slot==6) return strstr(path,"/Smoke/") || strstr(path,"U_SmokeGrenade");
  if (cls==2) return strstr(path,"AmmoCrate")!=NULL;
  if (cls==1) return strstr(path,"/MedicBag/") || strstr(path,"/Syringe/");
  static const char at[][64]={"U_BreechGun","U_ATGrenade","U_Dynamite","U_ATMine"};
  return path_in_list(path,at,4);
}

static bool weapon_is_banned(const char *path) {
  return path_in_list(path,banned_weapons,weapon_count);
}

static bool gadget_is_banned(const char *path) {
  return path_in_list(path,banned_gadgets,gadget_count);
}

/* Native candidate veto: TRUE rejects the candidate and the builder tries the
   next one. Slots 0/1 use the primary/sidearm list; every later slot carries
   grenades, gadgets, bandages or melee and uses the per-item gadget list. */
static bool bot_weapon_blocked(const char *path, unsigned slot, unsigned cls) {
  if (!plan_is_bot || cls>=4) return false;
  if (slot<2) return weapon_is_banned(path) || faction_denied(path);
  return gadget_is_banned(path);
}

static unsigned loadout_roll(unsigned seed) {
  seed^=seed>>16; seed*=0x7feb352d; seed^=seed>>15; seed*=0x846ca68b;
  return seed^(seed>>16);
}

static unsigned weighted_class(Addr rows,unsigned count,unsigned skip,unsigned roll) {
  unsigned weights[4]={0},total=0;
  for (unsigned i=0;i<4 && i<count && count<=32;i++)
    if (!(skip&(1u<<i)) && spot_ptr(rows+8*i)) total+=(weights[i]=class_weights[i]);
  if (!total) return UINT32_MAX;
  roll%=total;
  for (unsigned i=0;i<4;i++) {
    if (roll<weights[i]) return i;
    roll-=weights[i];
  }
  return UINT32_MAX;
}

static unsigned bot_infantry_class(Addr player,unsigned bot,Addr kits,unsigned preferred) {
  typedef unsigned (*PlanClass)(Addr,unsigned,Addr,unsigned);
  /* The class hook always runs once per loadout build, before the weapon slots,
     so this is the safe place to decide whether the soldier is an AI one. */
  plan_is_bot=loadout_person_bot(player);
  plan_pro=false;
  unsigned planned=((PlanClass)(repair_mod+0x7c710))(player,bot,kits,preferred);
  if (!plan_is_bot || planned>=4 || bot>=256) return planned;
  unsigned team=spot_int(player+0x1c34);
  plan_side=team==1 ? team1_side : team==2 ? 3-team1_side : 0;
  unsigned roll=loadout_roll(bot+257u*(*(unsigned *)(repair_mod+MOD_TICK))+
                             65537u*(*(unsigned *)(repair_mod+MOD_GENERATION)));
  plan_pro=pro_stress_bot((int)bot);
  unsigned smoke_pct=plan_pro && smoke_chance<PRO_STRESS_SMOKE_PCT ? PRO_STRESS_SMOKE_PCT : smoke_chance;
  plan_smoke=smoke_pct && loadout_roll(roll^0x5981u)%100<smoke_pct;
  unsigned skip=banned_classes;
  if (pro_bot_current((int)bot) && (skip | (1u<<3)) != 0xfu) skip |= 1u<<3;
  bool verify=weapon_count || faction_mode==2;
  if (verify) {
    KitRetry *s=kit_retries+bot;
    unsigned generation=spot_int(repair_mod+MOD_GENERATION);
    uint64_t now=*(const uint64_t *)(repair_mod+MOD_TICK);
    if (s->player!=player || s->team!=team || s->generation!=generation || (s->retry && now>=s->retry))
      *s=(KitRetry){.player=player,.team=team,.generation=generation};
    if (s->retry) return UINT32_MAX;
    skip|=s->failed;
  }
  if (!weighted_classes && !(skip & (1u<<planned))) return elite_choose(player,bot,kits,planned,skip);
  Addr rows=spot_ptr(kits+0x28);
  unsigned count=rows ? spot_int(rows-4) : 0;
  if (weighted_classes) {
    unsigned cls=weighted_class(rows,count,skip,roll);
    if (cls<4) return elite_choose(player,bot,kits,cls,skip);
  }
  /* Use only classes present for this faction. The native builder treats an
     out-of-range class as an unavailable loadout before indexing its table. */
  for (unsigned i=0;i<4 && count<=32;i++) {
    unsigned cls=((bot>>1)+i)&3;
    if (!(skip & (1u<<cls)) && cls<count && spot_ptr(rows+8*cls)) return elite_choose(player,bot,kits,cls,skip);
  }
  if (verify) kit_retries[bot].retry=*(const uint64_t *)(repair_mod+MOD_TICK)+150;
  return UINT32_MAX;
}

/* A stock "slot unavailable" leaves the previous/default weapon on the server.
   Read back the committed weapons before allowing the native spawn to proceed. */
static bool allowed_equipped_weapon(Addr row, unsigned slot) {
  Addr asset;
  if (!spot_read(row+8,&asset,sizeof(asset))) return false;
  if (!asset) return slot==1;
  Addr name=spot_ptr(asset+0x10);
  char path[192];
  for (size_t pos=0;pos<sizeof(path);) {
    size_t block=4096-((name+pos)&4095);
    if (block>sizeof(path)-pos) block=sizeof(path)-pos;
    if (!spot_read(name+pos,path+pos,block)) return false;
    if (memchr(path+pos,0,block)) return !weapon_is_banned(path) && !faction_denied(path);
    pos+=block;
  }
  return false;
}

static BYTE verify_infantry_weapons(Addr rows,Addr end,unsigned bot,unsigned cls) {
  if (!plan_is_bot || cls>=4 || bot>=256) return 1;
  bool valid=rows && end>=rows && end-rows>=0x60 && allowed_equipped_weapon(rows,0);
  if (valid && end-rows>=2*0x60) valid=allowed_equipped_weapon(rows+0x60,1);
  if (valid) kit_retries[bot].failed=0;
  else kit_retries[bot].failed|=1u<<cls;
  return valid;
}
