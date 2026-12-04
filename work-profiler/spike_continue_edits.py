# B2 direct-route SPIKE: start in a save with no menu and no input, by the calls the game's own menus make.
# Grounding (static, then probe 1 on aka): the SAMUS FILES profile button (F_8B69F14) calls
# CGameManager::LoadProfile F_8DFC8CC(mgr, &CString("profileN"), 0, 0); the file menu's CONTINUE (F_8AFF6EC, run from
# the menu screen's update F_8AFFBB0) calls LoadGame "savedata" F_8E03CEC(mgr, 0). Lua's debug start menu
# (gui/scripts/msemenu_start.lc, msemenu_mainmenu.lc) does the same pair: Game.LoadProfile(sProfile, true), then
# Game.LoadGame("savedata"). mgr = [[GOT 0x9CBF088]]; the save manager [[GOT 0x9CC0F28]] is busy while its +73 byte is
# set (Game.IsSaveDataBusy, F_907E200 -> F_9208760). The MAINMENU game mode (current mode at mgr+1176, name CString
# at +8) holds the slot table read at boot: slot i at mode + (4i+1)*0x50, used flag at +0xB0 (F_8B69F14, F_8AFF6EC).
# Hook: the GUI's base per-frame update F_91DDFE4 (runs on the game's main thread for every display object, from the
# first title frames on). With SWR_CONTINUE_SLOT=0..2 in the environment (the runtime sets it), once the MAINMENU mode
# is current, the slot is in use and saves are idle: LoadProfile; once that profile is current and saves are idle
# again: LoadGame "savedata". Once per process.
HELPER = r'''/* SWR continue (spike): start in a save with no menu and no input (see the patch notes). */
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*,char*,unsigned long);
void F_8083704(CPU* RESTRICT c, u64 e); void F_8083CD4(CPU* RESTRICT c, u64 e);
void F_8DFC8CC(CPU* RESTRICT c, u64 e); void F_8E03CEC(CPU* RESTRICT c, u64 e);
void F_8B3A704(CPU* RESTRICT c, u64 e);
extern int dprintf(int, const char*, ...); extern int clock_gettime(int, void*);
int swr_cont_title;   /* set when the video manager preloads the title videos (F_8EF878C, at boot) */
static int swr_cont_need_state = 1;   /* wait for CMainMenu's title state (1); SWR_CONTINUE_STATE overrides (spike knob) */
static int swr_cont_state, swr_cont_slot = -1; static unsigned swr_cont_n; static u64 swr_cont_hash, swr_cont_t0;
static u64 swr_cont_menu;
static u64 swr_cont_ns(void){ struct { long s, ns; } t_; clock_gettime(1, &t_); return (u64)t_.s*1000000000ull + (u64)t_.ns; }
/* call guest function fn with x0..x3, from inside another function's body: every register is saved and put back */
static int swr_cont_call(CPU* c, GuestFn f, u64 fn, u64 a0, u64 a1, u64 a2, u64 a3, u64* ret){
  u64 sx[32]; V128 sv[32]; u32 n = c->n, z = c->z, cf = c->cf, vf = c->vf; int ok;
  __builtin_memcpy(sx, c->x, sizeof sx); __builtin_memcpy(sv, c->v, sizeof sv);
  c->x[0] = a0; c->x[1] = a1; c->x[2] = a2; c->x[3] = a3; c->x[30] = 0x91DDFE4; f(c, fn);
  ok = c->pc == 0x91DDFE4; if(ret) *ret = c->x[0];
  __builtin_memcpy(c->x, sx, sizeof sx); __builtin_memcpy(c->v, sv, sizeof sv); c->n = n; c->z = z; c->cf = cf; c->vf = vf;
  return ok; }
static int swr_cont_cstr_is(CPU* c, u64 so, const char* s){ u8* const M = c->mem; u64 p = RD64(so); int i;
  if(!p || p >= (1ull << 40)) return 0;
  for(i = 0; s[i]; i++) if(RD8(p + i) != (u8)s[i]) return 0;
  return RD8(p + i) == 0; }
static void swr_continue_tick(CPU* c){
  u8* const M = c->mem; static const u64 names[3] = {0x963352A, 0x962DC8D, 0x95FDFA6};   /* "profile0..2" in main's rodata */
  if(swr_cont_state == 0){ char b[8]; swr_cont_state = 9;
    if(GetEnvironmentVariableA("SWR_CONTINUE_SLOT", b, sizeof b) > 0 && b[0] >= '0' && b[0] <= '2'){ swr_cont_slot = b[0] - '0'; swr_cont_state = 1; swr_cont_t0 = swr_cont_ns();
      if(GetEnvironmentVariableA("SWR_CONTINUE_STATE", b, sizeof b) > 0) swr_cont_need_state = (b[0]-'0')*(b[1]? 10 : 1) + (b[1]? b[1]-'0' : 0);
}
    return; }
  if(swr_cont_state > 2 || (++swr_cont_n & 7)) return;
  u64 g = RD64(0x9CBF088), mgr = g? RD64(g) : 0, sp = RD64(0x9CC0F28), sm = sp? RD64(sp) : 0;
  if(!mgr || !sm || RD8(sm + 73)) return;                                            /* saves busy */
  u64 mode = RD64(mgr + 1176);
  if(!mode || !swr_cont_cstr_is(c, mode + 8, "MAINMENU")) return;                   /* not at the main menu yet */
  if(swr_cont_state == 1){
    if(!swr_cont_title) return;
    { u64 r_ = RD64(mgr + 8776); u64 mm_ = r_? RD64(r_ + 16) : 0; if(!mm_) return;                 /* no main menu (GUI::CMainMenu) yet */
      if(swr_cont_need_state >= 0 && (int)RD32(mm_ + 632) != swr_cont_need_state) return;
      swr_cont_menu = mm_; }
    if(!RD8(mode + (u64)(4 * swr_cont_slot + 1) * 0x50 + 0xB0)) return;             /* slot table not read yet, or empty */
    u64 so = (c->x[31] - 0x100) & ~0xFull;   /* a CString on the guest stack, below this frame */
    u64 sxsp = c->x[31]; c->x[31] = so;
    if(!swr_cont_call(c, F_8083704, 0x8083704, so, names[swr_cont_slot], 0, 0, 0)){ c->x[31] = sxsp; swr_cont_state = 8; return; }
    swr_cont_hash = RD64(so + 32);
    int ok = swr_cont_call(c, F_8DFC8CC, 0x8DFC8CC, mgr, so, 0, 0, 0);
    swr_cont_call(c, F_8083CD4, 0x8083CD4, so, 0, 0, 0, 0); c->x[31] = sxsp;
    dprintf(2, "SWRCONT %llu LoadProfile profile%d ok=%d\n", (unsigned long long)swr_cont_ns(), swr_cont_slot, ok);
    swr_cont_state = ok? 2 : 8; return; }
  if(RD64(mgr + 0x7F0 + 32) != swr_cont_hash) return;                                /* that profile not current yet */
  swr_cont_state = 3;   /* first: SetState updates GUI objects, which run this tick again */
  /* leave the title the way the menu does: the profile button moves CMainMenu to its file menu state (4) after
     LoadProfile. Without this the title film, which starts later, plays over the game; with it no menu frame shows,
     because LoadGame follows in the same frame */
  { int k = swr_cont_call(c, F_8B3A704, 0x8B3A704, swr_cont_menu, 4, 1, 0, 0);
    dprintf(2, "SWRCONT %llu SetState(menu, 4, 1) ok=%d state now %u\n", (unsigned long long)swr_cont_ns(), k, RD32(swr_cont_menu + 632)); }
  int ok = swr_cont_call(c, F_8E03CEC, 0x8E03CEC, mgr, 0, 0, 0, 0);
  dprintf(2, "SWRCONT %llu LoadGame savedata ok=%d (%.1f ms after the first check)\n", (unsigned long long)swr_cont_ns(), ok, (swr_cont_ns() - swr_cont_t0) / 1e6);
  if(!ok) swr_cont_state = 8; }
'''.split('\n')
EDITS = [
 dict(file='code_154.c', find='void F_91DDFE4(CPU* RESTRICT c, u64 e);', op='after', lines=HELPER),
 dict(file='code_154.c', anchor='void F_91DDFE4(CPU* RESTRICT c, u64 e){', find='L_91DDFE4:', op='after',
      lines=[' if(UNLIKELY(swr_cont_state < 3)) swr_continue_tick(c);   /* SWR continue (spike) */']),
 dict(file='code_129.c', find='void F_8EF878C(CPU* RESTRICT c, u64 e);', op='after', lines=['extern int swr_cont_title; extern int dprintf(int, const char*, ...);']),
 dict(file='code_129.c', anchor='void F_8EF878C(CPU* RESTRICT c, u64 e){', find='L_8EF878C:', op='after',
      lines=[' if(!swr_cont_title){ swr_cont_title = 1; dprintf(2, "SWRCONT video manager init (F_8EF878C)\\n"); }',
             ]),
]
