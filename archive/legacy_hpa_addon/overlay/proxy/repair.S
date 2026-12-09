/* RIP-local veneers copied into the proxy's RX page. All sites enter with aligned RSP. */
.intel_syntax noprefix
.text
.macro begin name
.global r2_\name, r2_\name\()_end, r2_\name\()_slots
r2_\name:
.endm
.macro slots name, count
r2_\name\()_slots:
.rept \count
    .quad 0
.endr
r2_\name\()_end:
.endm
.macro save
    push rax
    push rcx
    push rdx
    push r8
    push r9
    push r10
    push r11
    sub rsp, 0x88
    movaps [rsp+0x20],xmm0
    movaps [rsp+0x30],xmm1
    movaps [rsp+0x40],xmm2
    movaps [rsp+0x50],xmm3
    movaps [rsp+0x60],xmm4
    movaps [rsp+0x70],xmm5
.endm
.macro restore
    movaps xmm0,[rsp+0x20]
    movaps xmm1,[rsp+0x30]
    movaps xmm2,[rsp+0x40]
    movaps xmm3,[rsp+0x50]
    movaps xmm4,[rsp+0x60]
    movaps xmm5,[rsp+0x70]
    add rsp,0x88
    pop r11
    pop r10
    pop r9
    pop r8
    pop rdx
    pop rcx
    pop rax
.endm

/* Only eligible, living allies reach this stock radius/score comparison.
   ECX is scratch after the stock eligibility test. EAX still holds reserve ammo. */
begin supply_candidate
    /* Discard out-of-range allies before looking up their identity. The stock
       MOVSS loaded a scalar radius into XMM1 and its old ECX is dead here. */
    movd ecx,xmm1
    addss xmm1,xmm1
    comiss xmm1,xmm7
    movd xmm1,ecx
    jb 2f
    save
    sub rsp,0x30
    mov [rsp+0x20],r13d           /* current server roster slot */
    mov rcx,rsi
    mov edx,eax
    mov r8,rdi
    mov r9,rbp
    call [rip+r2_supply_candidate_slots]
    add rsp,0x30
    mov [rsp+0xb0],eax
    restore
    test ecx,ecx
    js 2f
    jz 1f
    addss xmm1,xmm1
    cmp ecx,2                     /* Pro range bonus only, keep native scoring */
    je 1f
    subss xmm0,[rip+.Lsupply_bias]
1:  comiss xmm1,xmm7
    jb 2f
    jmp [rip+r2_supply_candidate_slots+8]
2:  jmp [rip+r2_supply_candidate_slots+16]
.Lsupply_bias: .float 128
slots supply_candidate,3

/* Replaces CALL 0x139230 in infantry combat aiming; passes R14 (combat state) as 5th arg. */
begin pro_aim_turn
    sub rsp,0x30
    mov [rsp+0x20],r14
    call [rip+r2_pro_aim_turn_slots]
    add rsp,0x30
    jmp [rip+r2_pro_aim_turn_slots+8]
slots pro_aim_turn,2

/* Replaces MOVSS XMM7,[RAX]; MINSS XMM7,XMM6 (8 bytes). Preserves EFLAGS for JE at 0xbaa05. */
begin pro_fire_cone
    movss xmm7,[rax]
    minss xmm7,xmm6
    pushfq
    lea rsp,[rsp-8]
    save
    mov rcx,r14
    movaps xmm1,xmm7
    call [rip+r2_pro_fire_cone_slots]
    movaps xmm7,xmm0
    restore
    lea rsp,[rsp+8]
    popfq
    jmp [rip+r2_pro_fire_cone_slots+8]
slots pro_fire_cone,2

/* Native writes XMM5 to the logged threshold, then compares contact age
   against XMM5. Replace the low lane while preserving the original flags. */
begin pro_native_reaction
    pushfq
    lea rsp,[rsp-8]
    save
    mov rcx,rbx
    movaps xmm1,xmm5
    call [rip+r2_pro_native_reaction_slots]
    movss [rsp+0x70],xmm0
    restore
    lea rsp,[rsp+8]
    popfq
    movss [rbx+0x3c],xmm5
    jmp [rip+r2_pro_native_reaction_slots+8]
slots pro_native_reaction,2

/* Apply the native ADD after the call so its arithmetic flags survive. */
begin pro_grenade_cooldown
    lea rsp,[rsp-0x10]
    save
    call [rip+r2_pro_grenade_cooldown_slots]
    mov [rsp+0xc0],rax
    restore
    add rax,[rsp]
    lea rsp,[rsp+0x10]
    jmp [rip+r2_pro_grenade_cooldown_slots+8]
slots pro_grenade_cooldown,2

/* Ordinary bots still execute the configured dense-contact gate. */
begin pro_grenade_contact
    save
    call [rip+r2_pro_grenade_contact_slots]
    test eax,eax
    jz 2f
    restore
    comiss xmm1,[rip+.Lpro_grenade_contact]
    jb 1f
    jmp [rip+r2_pro_grenade_contact_slots+16]
1:  jmp [rip+r2_pro_grenade_contact_slots+24]
2:  restore
    jmp [rip+r2_pro_grenade_contact_slots+8]
.Lpro_grenade_contact: .float 0.05
slots pro_grenade_contact,4

/* Replaces MOV ECX,imm32. Preserve flags and the other native registers. */
begin pro_support_cooldown
    pushfq
    lea rsp,[rsp-8]
    save
    mov ecx,[rbp+0x28]
    call [rip+r2_pro_support_cooldown_slots]
    mov [rsp+0xb0],rax
    restore
    lea rsp,[rsp+8]
    popfq
    jmp [rip+r2_pro_support_cooldown_slots+8]
slots pro_support_cooldown,2

/* Native fixed_weapon input aggregation uses DIL as the permitted-fire bit.
   Gate only kind 1 with the native airborne target bit, before inputs are merged. */
begin aa_pause
    test dil,dil
    jz 1f
    cmp dword ptr [rbp-0x6c],1
    jne 1f
    cmp byte ptr [rbp-0x7f],0
    je 1f
    push rcx
    mov eax,[rbp-0x68]
    imul eax,eax,7
    mov rcx,[rip+r2_aa_pause_slots+8]
    add eax,[rcx]
    and eax,31
    mov rcx,[rip+r2_aa_pause_slots]
    cmp eax,[rcx]
    pop rcx
    jae 1f
    xor dil,dil
1:  mov rax,[rip+r2_aa_pause_slots+16]
    mov rax,[rax]
    jmp [rip+r2_aa_pause_slots+24]
slots aa_pause,4

/* The normal field-gun, AA and MG matches have already returned. RBP still
   points at the complete model, before the stock balloon substring scan. */
begin bl9_kind
    test rbp,rbp
    jz 2f
    mov rcx,rbp
    call [rip+r2_bl9_kind_slots]
    test al,al
    jz 1f
    mov eax,2
    jmp [rip+r2_bl9_kind_slots+16]
1:  jmp [rip+r2_bl9_kind_slots+8]
2:  xor eax,eax
    jmp [rip+r2_bl9_kind_slots+16]
slots bl9_kind,3

/* GBR_BL9's enabled AimingConstraintEntityData covers 45..85 degrees in
   pitch and +/-95 in yaw. All five callers of this stock solver share this
   block. Its weapon copy already has the live seat's pitch/speed keys. The
   native solver bounds pitch, then the caller checks yaw against XMM6. */
begin bl9_limits
    cmp edi,1
    je 1f
    cmp edi,2
    jne 2f
    lea rcx,[r14+0x80]
    call [rip+r2_bl9_limits_slots]
    test al,al
    jz 2f
    mov dword ptr [rsp+0x11c],0x3f490fdb
    mov dword ptr [rsp+0x120],0x3fbde44e
    movss xmm6,[rip+.Lbl9_yaw_limit]
    jmp [rip+r2_bl9_limits_slots+24]
1:  jmp [rip+r2_bl9_limits_slots+8]
2:  jmp [rip+r2_bl9_limits_slots+16]
.Lbl9_yaw_limit: .long 0x3fd43b67
slots bl9_limits,4

/* Directly after native seat aim publication. The frame has the world-space
   aim vector, solved pitch, fixed gun snapshot and owning bot index. */
begin bl9_input
    mov rcx,r13
    mov edx,[rbp-0x68]
    lea r8,[rbp+0x40]
    movss xmm3,[rbp-0x34]
    call [rip+r2_bl9_input_slots]
    mov byte ptr [rbp-0x7e],1
    jmp [rip+r2_bl9_input_slots+8]
slots bl9_input,2

/* Only the stock soldier/health-vtable branch reaches this site. The input
   selector uses its original aligned local; the stock call and HP reads stay. */
begin soldier_damage
    save
    mov rcx,r12
    lea rdx,[rsp+0x250]  /* entry RSP+0x190 after save's 0xc0 bytes */
    lea r8,[rsp+0xc0]    /* wrapper's own shooter, victim and resolved player/body */
    call [rip+r2_soldier_damage_slots]
    mov [rsp+0xa0],rax   /* restored as the native third argument R8 */
    restore
    mov rax,[rip+r2_soldier_damage_slots+8]
    mov rax,[rax]
    jmp [rip+r2_soldier_damage_slots+16]
slots soldier_damage,3

/* The stock mortar tick has just observed a magazine decrease and logged it.
   RBP points to its weapon snapshot, with the deployed model at RBP+0x340. */
begin mortar_assets
    save
    mov ecx,r13d
    mov rdx,rbx
    mov r8,rbp
    lea r9,[rbp+0x340]
    call [rip+r2_mortar_assets_slots]
    restore
    mov ecx,[rbp+0x24]
    mov rax,[rbp+0x10]
    jmp [rip+r2_mortar_assets_slots+8]
slots mortar_assets,2

/* XMM9 holds target X/Y and XMM11 holds Z. Keep the source target untouched.
   The three stock aim iterations and their obstruction checks consume this copy. */
begin mortar_scatter
    save
    mov ecx,r13d
    mov edx,[rbx+0x64]
    call [rip+r2_mortar_scatter_slots]
    movd xmm0,eax
    addss xmm9,xmm0
    shr rax,32
    movd xmm0,eax
    addss xmm11,xmm0
    restore
    movsd [rbp-0x70],xmm9
    jmp [rip+r2_mortar_scatter_slots+8]
slots mortar_scatter,2

begin fixed_weight
    push rax
    mov rax,[rip+r2_fixed_weight_slots]
    movss xmm11,[rax]
    pop rax
    jmp [rip+r2_fixed_weight_slots+8]
slots fixed_weight,2

begin fixed_interest
    save
    mov ecx,eax
    mov edx,[rbp-0x7c]
    mov r8d,[rbp-0x74]
    cmp ecx,1
    cmove r8d,[rbp-0x78]
    mov r9d,[rsp+0x134]
    call [rip+r2_fixed_interest_slots]
    mov [rsp+0xb8],rax
    restore
    test al,al
    jz 1f
    jmp [rip+r2_fixed_interest_slots+8]
1:  jmp [rip+r2_fixed_interest_slots+16]
slots fixed_interest,3

begin supply_begin
    save
    mov rcx,r14
    mov edx,esi
    call [rip+r2_supply_begin_slots]
    restore
    call [rip+r2_supply_begin_slots+8]
    jmp [rip+r2_supply_begin_slots+16]
slots supply_begin,3

begin supply_discharge
    mov [r14+0xc8],dil
    cmp dword ptr [r14+0x18],3
    jne 1f
    save
    mov rcx,r14
    mov edx,esi
    mov r8,r13
    lea r9,[rbp-0x58]              /* live gadget magazine and reserve */
    call [rip+r2_supply_discharge_slots]
    restore
1:  jmp [rip+r2_supply_discharge_slots+8]
slots supply_discharge,2

begin promote
    cmp dword ptr [rsp+0x54],2
    jne 1f
    save
    mov ecx,r14d
    lea rdx,[rbp-0x80]
    mov r8,r13
    call [rip+r2_promote_slots]
    mov [rsp+0xb8],rax      /* displaced MOVZX also replaced RAX */
    restore
    cmp al,2
    je 3f
    test al,al
    jnz 2f
1:  mov bl,1
    movzx eax,bl
    jmp [rip+r2_promote_slots+8]
2:  xor bl,bl
    xor eax,eax
    jmp [rip+r2_promote_slots+8]
3:  jmp [rip+r2_promote_slots+16]
slots promote,3

begin wait_crew
    save
    lea rcx,[rbp-0x10]
    mov edx,[rsp+0xc0+0x54]
    call [rip+r2_wait_crew_slots]
    test al,al
    jnz 1f
    restore
    mov rdx,[rip+r2_wait_crew_slots+8]
    mov edx,[rdx]
    jmp [rip+r2_wait_crew_slots+16]
1:  restore
    jmp [rip+r2_wait_crew_slots+24]
slots wait_crew,4

/* A positive native eligibility result is an actual passenger entrance.
   Use the same successful-foot-task cleanup after confirming occupancy. */
begin board_crew
    test esi,esi
    jz 1f
    js 2f
    cmp r14d,2
    jne 2f
    save
    mov ecx,r15d
    lea rdx,[rbp-0x10]
    mov r8,[rbp-0x70]
    mov r9d,esi
    call [rip+r2_board_crew_slots]
    test al,al
    jz 3f
    restore
    xor esi,esi
    jmp [rip+r2_board_crew_slots+24]
3:  restore
2:  jmp [rip+r2_board_crew_slots+16]
1:  jmp [rip+r2_board_crew_slots+8]
slots board_crew,4

begin takeover
    save
    movzx ecx,dil
    mov edx,r14d
    call [rip+r2_takeover_slots]
    restore
    call [rip+r2_takeover_slots+8]
    jmp [rip+r2_takeover_slots+16]
slots takeover,3

begin unstick
    save
    mov rcx,rsi
    mov edx,[rbp-0x74]
    movaps xmm2,xmm15
    movaps xmm3,xmm10
    /* The native driver saves its current CrewSnapshot argument at [rbp-0x50]. */
    sub rsp,0x30
    mov rax,[rbp-0x50]
    mov [rsp+0x20],rax
    call [rip+r2_unstick_slots]
    add rsp,0x30
    movd xmm15,eax
    shr rax,32
    movd xmm10,eax
    restore
    /* Always skip the paranoid 0x9600e swept-hull probe (FUN_1800d8d50) that wipes routes
       and causes forward-reverse oscillation on fences/craters/bushes; go straight to 0x960e5. */
    jmp [rip+r2_unstick_slots+16]
slots unstick,3

/* RBP points to the three probe angles, R14 to the native driver record. */
begin escape_angles
    mov dword ptr [rbp+8],0x3f800000
    test r12b,r12b
    jnz 2f
    push rax
    mov rax,[rip+r2_escape_angles_slots+16]
    cmp [rsp+0x120],rax       /* return to the ordinary driver's escape call */
    jne 1f
    /* The driver at 95788 vetoes forward escape while forward traffic is
       blocking. Search the stock reverse candidates once, then its last
       short reverse probe. A failed probe still follows the stock branches. */
    cmp word ptr [r14+0xd4d],0x0101
    jne 4f
    lea rax,[rbp-0x1c]       /* first full-distance direction, original RSP+34h */
    cmp r13,rax
    jne 5f
    mov bl,1
4:
    mov eax,[r14+0xd64]
    sub eax,3
    jb 1f
    mov dword ptr [rbp+8],0
    test al,2
    jnz 3f
    mov dword ptr [rbp],0x3f0ccccd
    mov dword ptr [rbp+4],0x3f800000
    jmp 1f
3:  mov dword ptr [rbp],0x3f800000
    /* Angle 2 is already 0.55 radians. The native loop tries both signs. */
1:  pop rax
2:  jmp [rip+r2_escape_angles_slots+8]
5:  lea rbx,[rbp-0x17]       /* last short-distance direction, original RSP+39h */
    mov r15b,1               /* current short probe direction: reverse */
    pop rax
    jmp [rip+r2_escape_angles_slots+24]
slots escape_angles,4

/* Both probe call sites already marshal the range, direction and angle for
   d8d50. Supply the world heading as argument 6 only for ordinary drivers. */
begin escape_probe
    test r12b,r12b
    jnz 1f
    mov rax,[rip+r2_escape_probe_slots+24]
    cmp [rsp+0x118],rax
    jne 1f
    movaps xmm0,xmm13
    addss xmm0,[rsp+0x20]
    movss [rsp+0x28],xmm0
    call [rip+r2_escape_probe_slots]
    jmp [rip+r2_escape_probe_slots+8]
1:  call [rip+r2_escape_probe_slots+16]
    jmp [rip+r2_escape_probe_slots+8]
slots escape_probe,4

/* All translational probes have already failed. The turn-only fallback would
   issue full forward throttle even with a confirmed physical wall ahead. */
begin escape_last_turn
    cmp byte ptr [rsi+0xc95],0
    jne 1f
    cmp dword ptr [rsi+0xdf8],1
    jne 1f
    xor eax,eax
    jmp [rip+r2_escape_last_turn_slots+8]
1:  call [rip+r2_escape_last_turn_slots+16]
    jmp [rip+r2_escape_last_turn_slots+8]
slots escape_last_turn,3

begin route_reply
    save
    mov rcx,rsi
    mov edx,r15d
    mov r8,r14
    mov r9d,edi
    call [rip+r2_route_reply_slots]
    restore
    cmp edi,-2
    jne 1f
    jmp [rip+r2_route_reply_slots+8]
1:  jmp [rip+r2_route_reply_slots+16]
slots route_reply,3

/* Reproduce the native fallback from last advance to start tick. Most frames
   take the short path; only an expired clock needs the latest route outcome. */
.macro route_age name,record,limit
begin \name
    mov rdx,[\record+0xd80]
    test rdx,rdx
    jnz 1f
    mov rdx,[\record+0xd78]
1:
.ifc \name,driver_age
    mov rax,r9                 /* this driver's native decision tick */
.else
    mov rax,[rip+r2_\name\()_slots+16]
    mov rax,[rax]
.endif
    sub rax,rdx
    cmp rax,\limit
    jbe 2f
    save
    mov rcx,\record
    lea r8,[rax+rdx]           /* same tick used for the expiration check */
    mov r9d,\limit
    call [rip+r2_\name\()_slots]
    mov [rsp+0xa8],rax       /* saved RDX */
    restore
2:  jmp [rip+r2_\name\()_slots+8]
slots \name,3
.endm
route_age crew_age,rcx,900
route_age driver_age,rsi,1800

begin spawn
    save
    lea rcx,[rbp+0x430]
    lea rdx,[rbp+0x30]
    mov r8d,r9d
    mov r9d,esi
    call [rip+r2_spawn_slots]
    mov esi,eax
    restore
    test esi,esi
    js 1f
    jmp [rip+r2_spawn_slots+8]
1:  jmp [rip+r2_spawn_slots+16]
slots spawn,3

/* Team 2's eligible area. Stock already computed both crowding penalties.
   A confirmed foot landing can be some distance from the area's center. */
begin defender_distance
    cmp dword ptr [r15+0x7edff8],2
    jne 1f
    cmp byte ptr [r15+rbp*8+0x85c311],0
    je 1f
    save
    lea rcx,[r15+rbp*8+0x85c304]
    mov rdx,[rsp+0x220]       /* native third argument: current front */
    movaps xmm2,xmm7           /* eligible center distance */
    call [rip+r2_defender_distance_slots]
    movaps xmm7,xmm0
    restore
    addss xmm1,xmm7
    addss xmm1,xmm0
    comiss xmm10,xmm1
    jbe 2f
    mov rbx,r14
    movaps xmm10,xmm1
    mov [rsp+0x30],rbx
    jmp [rip+r2_defender_distance_slots+16] /* publish the distance just ranked */
1:  addss xmm1,xmm7
    addss xmm1,xmm0
    jmp [rip+r2_defender_distance_slots+8]
2:  jmp [rip+r2_defender_distance_slots+24]
slots defender_distance,4

begin repush
    mov r8,rsi
    mov r9d,[rbp-0x50]
    call [rip+r2_repush_slots]
    jmp [rip+r2_repush_slots+8]
slots repush,2

/* The native recovery loop checks the ground, the segment and the team's
   combat area after choosing a heading. ECX counts directions attempted at
   this physical location. Each eight repeat the same angles. */
begin foot_recovery_radius
    save
    sub rsp,0x40
    mov ecx,r12d
    mov rdx,r14
    movss xmm2,[rbx+r15+0x3314dc]
    mov r9d,[rsp+0xf0]
    movzx eax,byte ptr [rsp+0x160]
    mov [rsp+0x20],eax
    lea rax,[rsp+0x38]
    mov [rsp+0x28],rax
    call [rip+r2_foot_recovery_radius_slots]
    movaps xmm7,xmm0
    movss xmm14,[rsp+0x38]
    add rsp,0x40
    restore
    jmp [rip+r2_foot_recovery_radius_slots+8]
slots foot_recovery_radius,2

/* Write the validated step's matched duration and record same-side wall memory. */
begin foot_recovery_time
    save
    mov ecx,r12d
    call [rip+r2_foot_recovery_time_slots]
    movss [rbx+r15+0x3314e4],xmm0
    restore
    jmp [rip+r2_foot_recovery_time_slots+8]
slots foot_recovery_time,2

/* A cached return point has just failed the stock team-area test, or its
   retry deadline already passed with repeated path failures. The stock code
   now blacklists that point. Let this bot search under the normal budget. */
begin foot_return_retry
    mov rax,[rip+r2_foot_return_retry_slots+8]
    mov rax,[rax]                     /* original simulation tick */
    mov [rbx+0xb0],rax
    jmp [rip+r2_foot_return_retry_slots+16]
slots foot_return_retry,3

/* Optional first pass; the native legality checks and fallback passes 0/1 stay intact. */
begin crate_pass
    save
    mov ecx,r12d
    mov edx,[rsp+0xc0+0x7c]
    call [rip+r2_crate_pass_slots]
    test al,al
    jnz 2f
    restore
    xor r14d,r14d
    jmp 1f
2:  restore
    mov r14d,-1
1:  mov [rsp+0x4c],r14d
    jmp [rip+r2_crate_pass_slots+8]
slots crate_pass,2

begin crate_filter
    cmp r14d,-1
    je 3f
    test r14d,r14d
    jne 1f
    test al,al
    jnz 1f
2:  jmp [rip+r2_crate_filter_slots+16]
3:  save
    lea rcx,[rbp+0x540]
    mov edx,r12d
    mov r8d,[rsp+0xc0+0x7c]
    call [rip+r2_crate_filter_slots]
    test al,al
    jz 4f
    restore
1:  jmp [rip+r2_crate_filter_slots+8]
4:  restore
    jmp 2b
slots crate_filter,3

/* Weapon candidates for AI infantry loadouts. Slot 0/1 are the primary and
   the sidearm; the remaining slots carry grenades, gadgets and melee. A veto
   branches to the same next-candidate path as a stock veto. The C side decides
   per slot, so the stock branch layout is preserved when no rule applies. */
begin weapon_filter
    save
    lea rcx,[rbp+0x540]                 /* asset path */
    mov edx,r12d                        /* weapon slot */
    mov r8d,[rsp+0xc0+0x7c]             /* chosen infantry class */
    call [rip+r2_weapon_filter_slots]
    test al,al
    jnz 3f
    restore
    cmp r12d,2
    je 1f
    jmp [rip+r2_weapon_filter_slots+16]
3:  restore
    jmp [rip+r2_weapon_filter_slots+24]
1:  jmp [rip+r2_weapon_filter_slots+8]
slots weapon_filter,4

begin weapon_verify
    save
    mov rcx,rsi
    mov rdx,rbx
    mov r8d,[rsp+0xc0+0x40]
    mov r9d,[rsp+0xc0+0x7c]
    call [rip+r2_weapon_verify_slots]
    mov r14b,al
    restore
    jmp [rip+r2_weapon_verify_slots+8]
slots weapon_verify,2

/* At f68d0, EAX holds the EBX choice count before the native <=256 check.
   The previously submitted kit is still in the current native message. */
begin player_menu_count
    test r12d,r12d
    jnz 1f
    cmp dword ptr [rsp+0x7c],2
    jne 1f
    cmp eax,5
    jb 1f
    save
    mov rcx,[rsp+0xc0+0x60]
    mov edx,[rsp+0xc0+0x40]
    mov r8,[rbp+0x648]
    mov r9d,eax
    call [rip+r2_player_menu_count_slots]
    mov [rsp+0xb8],rax
    restore
1:  xor ecx,ecx
    cmp eax,0x100
    jmp [rip+r2_player_menu_count_slots+8]
slots player_menu_count,2

/* RAX is the actual server primary at f7147. Keep the native non-null and
   blocked checks. A support bot cannot retain one of the added player items. */
begin player_menu_equipped
    test rax,rax
    jz 2f
    cmp dword ptr [rsp+0x7c],2
    jne 1f
    save
    mov rcx,[rsp+0xc0+0x60]
    mov edx,[rsp+0xc0+0x40]
    mov r8,[rbp+0x648]
    mov r9,rax
    call [rip+r2_player_menu_equipped_slots]
    test al,al
    jz 3f
    restore
1:  jmp [rip+r2_player_menu_equipped_slots+8]
3:  restore
2:  jmp [rip+r2_player_menu_equipped_slots+16]
slots player_menu_equipped,3

/* Original mounted AI exit decision. A confirmed human request goes to the
   existing exit-key emitter, past only the autonomous cooldown comparison. */
begin player_yield
    save
    mov ecx,r14d
    mov rdx,r13
    mov r8,rsi
    mov r9d,edi
    call [rip+r2_player_yield_slots]
    mov [rsp+0xb8],rax          /* RAX is overwritten on both native paths */
    restore
    test al,al
    jnz 1f
    test bl,bl
    jz 3f
    mov rax,[rip+r2_player_yield_slots+8]
    jmp 2f
1:  mov bl,1
    mov rax,[rip+r2_player_yield_slots+8]
    add rax,7                 /* 85aef: after CMP [last exit], JB */
2:  mov rcx,[rip+r2_player_yield_slots+24]
    mov rcx,[rcx]
    jmp rax
3:  jmp [rip+r2_player_yield_slots+16]
slots player_yield,4

begin p1_call
    call [rip+r2_p1_call_slots]
    jmp [rip+r2_p1_call_slots+8]
slots p1_call,2

/* The statistics handler saves R14 and reserves 0x20 bytes. At its original
   message-ID read the caller's return address is at rsp+0x28. */
begin respawn_message
    mov rdx,rdi
    mov r8,[rsp+0x28]
    call [rip+r2_respawn_message_slots]
    jmp [rip+r2_respawn_message_slots+8]
slots respawn_message,2

begin respawn_syringe
    save
    mov rcx,[rdi+8]
    mov rdx,r14
    call [rip+r2_respawn_syringe_slots]
    restore
    movaps xmm9,[rsp+0xa0]
    jmp [rip+r2_respawn_syringe_slots+8]
slots respawn_syringe,2

/* Both sites replace an original call in the offline bot's own update. */
begin respawn_health
    mov edx,esi
    mov r8,r12
    mov r9,r15
    call [rip+r2_respawn_health_slots]
    jmp [rip+r2_respawn_health_slots+8]
slots respawn_health,2

begin respawn_permission
    mov r9d,edi
    call [rip+r2_respawn_permission_slots]
    test al,al
    jmp [rip+r2_respawn_permission_slots+8]
slots respawn_permission,2

begin path_step
    mov r9,[rdi+0x1570]
    call [rip+r2_path_step_slots]
    jmp [rip+r2_path_step_slots+8]
slots path_step,2

/* Replaces CALL 0x110e0 at 0xe6c96. Forwards all 8 args + bot (r15d) to bot_path_start. */
begin bot_hunt_path
    sub rsp,0x50
    mov eax,[rsp+0x70]
    mov [rsp+0x20],eax
    mov eax,[rsp+0x78]
    mov [rsp+0x28],eax
    mov eax,[rsp+0x80]
    mov [rsp+0x30],eax
    mov eax,[rsp+0x88]
    mov [rsp+0x38],eax
    mov [rsp+0x40],r15d
    call [rip+r2_bot_hunt_path_slots]
    add rsp,0x50
    jmp [rip+r2_bot_hunt_path_slots+8]
slots bot_hunt_path,2

.macro deployment name, row
begin \name
    mov rdx,\row
    call [rip+r2_\name\()_slots]
    jmp [rip+r2_\name\()_slots+8]
slots \name,2
.endm
deployment p1_tank,rbx
deployment p1_plane,r14

/* These are BF1BOT's own candidate loops. A skipped point/option continues
   the stock search; the bot can still choose an infantry class or passenger. */
begin claim_tank
    mov r9,rbx
    call [rip+r2_claim_tank_slots]
    jmp [rip+r2_claim_tank_slots+8]
slots claim_tank,2

.macro claim_option name,row,key,bot
begin \name
    save
    mov rcx,\row
    mov rdx,\key
    .ifc \bot,stack
      mov r8d,[rsp+0xc0+0x34] /* unshifted bot index in the aircraft loop */
    .else
      mov r8d,\bot
    .endif
    call [rip+r2_\name\()_slots]
    test al,al
    jz 1f
    restore
    .ifc \name,claim_marine
      mov ebp,[rsp+0x30]
      mov rax,[rip+r2_\name\()_slots+24] /* stock bot deployment plans */
    .else
      mov r9,[rsp+0x48]
    .endif
    jmp [rip+r2_\name\()_slots+8]
1:  restore
    jmp [rip+r2_\name\()_slots+16]
    .ifc \name,claim_marine
      slots \name,4
    .else
      slots \name,3
    .endif
.endm
claim_option claim_horse,rbx,r15,r12d
claim_option claim_plane,r14,rbx,stack
claim_option claim_marine,r14,rsi,r13d

/* The behemoth and large naval planners have the same snapshot, seat and
   roster-index locations. Island transport stores them in a smaller frame. */
.macro claim_occupant name,snapshot,seat,bot
begin \name
    lea rdx,[rsp+\snapshot]
    mov r8d,\seat
    mov r9d,\bot
    call [rip+r2_\name\()_slots]
    jmp [rip+r2_\name\()_slots+8]
slots \name,2
.endm
claim_occupant claim_crew,0x50,edi,r12d
claim_occupant claim_boat,0x30,ebx,edi

begin claim_seat_correction
    mov rcx,r15
    call [rip+r2_claim_seat_correction_slots]
    jmp [rip+r2_claim_seat_correction_slots+8]
slots claim_seat_correction,2

begin claim_coastal_entry
    mov r8d,r14d
    call [rip+r2_claim_coastal_entry_slots]
    jmp [rip+r2_claim_coastal_entry_slots+8]
slots claim_coastal_entry,2

begin p1_reserved
    lea r9,[rdi+0x38]
    call [rip+r2_p1_reserved_slots]
    test al,al
    jmp [rip+r2_p1_reserved_slots+8]
slots p1_reserved,2

/* Stock wanted count, remaining bot slots and player manager capacity. */
begin p1_room
    save
    mov edx,ecx
    mov ecx,r12d
    mov r8d,r13d
    lea r9,[rbp-0x40]      /* native roster census indexed by team */
    call [rip+r2_p1_room_slots]
    mov r12d,eax
    restore
    jmp [rip+r2_p1_room_slots+8]
slots p1_room,2

/* Stock capture returns a boolean. A local admission that will answer later
   returns 2. Clear both copies to skip this original dispatch and fallback. */
begin p1_dispatch
    cmp bl,2
    je 1f
    mov rdx,r14
    mov rcx,r15
    jmp [rip+r2_p1_dispatch_slots+8]
1:  xor ebx,ebx
    mov byte ptr [rsp+0x20],bl
    jmp [rip+r2_p1_dispatch_slots+16]
slots p1_dispatch,3
