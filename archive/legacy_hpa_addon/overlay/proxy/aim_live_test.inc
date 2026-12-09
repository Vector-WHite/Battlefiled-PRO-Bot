/* Optional single-slot probe. Text fields: slot, yaw delta (degrees),
   pitch delta (degrees), ready (-1 keeps it, 0 or 1 overrides it). */
typedef struct {
  int slot, ready;
  float yaw_deg, pitch_deg;
} AimLiveCommand;

enum { AIM_LIVE_OFF, AIM_LIVE_INVALID, AIM_LIVE_ACTIVE };
static bool sight_live_enabled;
static SRWLOCK aim_live_lock=SRWLOCK_INIT;
static ULONGLONG aim_live_poll_at;
static AimLiveCommand aim_live_command;
static int aim_live_status=AIM_LIVE_OFF, aim_live_slot=-1;
static bool aim_live_reported;

static int read_aim_live_command(AimLiveCommand *command) {
  FILE *file=_wfopen(g_aim_live_path,L"rb");
  if (!file) return AIM_LIVE_OFF;
  char text[128];
  size_t size=fread(text,1,sizeof(text)-1,file);
  bool complete=feof(file) && !ferror(file);
  fclose(file);
  if (!complete || memchr(text,0,size)) return AIM_LIVE_INVALID;
  text[size]=0;
  const char *value=text+strspn(text," \t\r\n");
  if (!*value || (!strncmp(value,"off",3) && !value[3+strspn(value+3," \t\r\n")]))
    return AIM_LIVE_OFF;
  char extra;
  if (sscanf(value,"%3d %f %f %2d %c",&command->slot,&command->yaw_deg,&command->pitch_deg,&command->ready,&extra)!=4 ||
      command->slot < -1 || command->slot > 255 || command->ready < -1 || command->ready > 1 ||
      !isfinite(command->yaw_deg) || !isfinite(command->pitch_deg) ||
      fabsf(command->yaw_deg)>45 || fabsf(command->pitch_deg)>45) return AIM_LIVE_INVALID;
  return AIM_LIVE_ACTIVE;
}

static void sight_apply_live(SightAim *aim, Addr state, bool has_target, ULONGLONG now) {
  if (!TryAcquireSRWLockExclusive(&aim_live_lock)) return;
  if (now>=aim_live_poll_at) {
    aim_live_poll_at=now+250;
    AimLiveCommand next={0};
    int status=read_aim_live_command(&next);
    if (status!=aim_live_status || (status==AIM_LIVE_ACTIVE &&
        (next.slot!=aim_live_command.slot || next.ready!=aim_live_command.ready ||
         next.yaw_deg!=aim_live_command.yaw_deg || next.pitch_deg!=aim_live_command.pitch_deg))) {
      if (status!=AIM_LIVE_ACTIVE || aim_live_status!=AIM_LIVE_ACTIVE || next.slot!=aim_live_command.slot)
        aim_live_slot=next.slot;
      aim_live_status=status;
      aim_live_command=next;
      aim_live_reported=false;
      if (status==AIM_LIVE_ACTIVE)
        plog("aim_live accepted slot=%d yaw_deg=%.2f pitch_deg=%.2f ready=%d",
             next.slot,next.yaw_deg,next.pitch_deg,next.ready);
      else plog("aim_live %s",status==AIM_LIVE_OFF ? "off" : "invalid; overrides cleared");
    }
  }
  unsigned bot;
  Addr soldier;
  if (aim_live_status==AIM_LIVE_ACTIVE && has_target && sight_bot_slot(state,&bot,&soldier) &&
      (aim_live_slot==(int)bot || (aim_live_slot<0 && aim->ready))) {
    aim_live_slot=(int)bot;
    SightAim before=*aim;
    const float degrees_to_radians=0.017453292519943295f;
    aim->yaw+=aim_live_command.yaw_deg*degrees_to_radians;
    aim->pitch+=aim_live_command.pitch_deg*degrees_to_radians;
    if (aim_live_command.ready>=0) aim->ready=(BYTE)aim_live_command.ready;
    if (!aim_live_reported) {
      aim_live_reported=true;
      plog("aim_live applied bot=%u yaw_rad=%.4f->%.4f pitch_rad=%.4f->%.4f ready=%u->%u",
           bot,before.yaw,aim->yaw,before.pitch,aim->pitch,(unsigned)before.ready,(unsigned)aim->ready);
    }
  }
  ReleaseSRWLockExclusive(&aim_live_lock);
}
