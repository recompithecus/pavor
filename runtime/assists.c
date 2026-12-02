/* Assists and readability. Apache-2.0; see LICENSE.txt and NOTICE.txt. */
/* Settings that change how the game plays or reads. Each one is a game patch (dread/dread_v210_patches.json) that reads
   a variable the patched game code exports; this file sets those variables from the ini every frame, so every row
   applies live, and a row at its default leaves the game as shipped. Game code made before these patches has no such
   variables: the rows then do nothing and the log says so once.
     hud_mode      normal | double. The gameplay HUD's size. Double draws energy, missiles and the Aeion gauge at
                   twice the size, grown from their corner, where the picture has room for it; the layout plan
                   (hud_plan.h) decides from the picture's shape and fills swr_hud_grow for the GUI patch
                   (code_154.c F_91E6558, code_096.c F_8B2156C). Where it steps Double down (16:9 and narrower or
                   taller pictures: the doubled corner would meet the escape timer's or the Boss Rush band's room) the
                   HUD stays Normal. The minimap keeps its size. swr_hud_mode is an int: 0 Normal, 2 Double; 1 is kept
                   for a Hidden mode.
     damage_taken  percent of the damage Samus takes: 50, 100, 200 or 400 (code_150.c F_916546C, the spot the
                   built-in Infinite HP cheat uses). Shown with the cheats. */
#include "rt.h"
#include "hud_plan.h"

static int g_hud_mode, g_damage_pct=100;
static volatile int *g_v_hud, *g_v_damage; static volatile float* g_v_grow;

void assists_ini(const char* k, const char* v){
  if(!strcmp(k,"hud_mode")) g_hud_mode= !strcmp(v,"double")? HUD_DOUBLE : HUD_NORMAL;
  else if(!strcmp(k,"damage_taken")){ int p=atoi(v); g_damage_pct= (p==50||p==200||p==400)? p : 100; } }

/* the HUD size in force: Double through the layout plan, for the picture's shape (aspect=window: the base the window
   gave; otherwise the game's 16:9). Game code without swr_hud_grow (made before this patch) shows Double as Normal */
static void hud_tick(void){
  static int last_mode=-1, last_asked=-1; static u32 last_w, last_h;
  extern int dread_aspect_window_base(u32*, u32*); u32 w=1600, h=900; int fill=1;
  if(!dread_aspect_window_base(&w,&h)){ w=1600; h=900; fill=0; }
  if(g_hud_mode==last_asked && w==last_w && h==last_h) return;
  HudPlan P=hud_plan((float)w,(float)h,g_hud_mode,fill);
  if(P.mode==HUD_DOUBLE && !g_v_grow){ P.mode=HUD_NORMAL; P.why="game code made before Double"; }
  if(g_v_grow){ g_v_grow[0]=0.0f; if(P.mode==HUD_DOUBLE){ g_v_grow[1]=P.dx[0]; g_v_grow[2]=P.dy[0]; g_v_grow[3]=P.dx[1]; g_v_grow[4]=P.dy[1]; g_v_grow[0]=P.scale; } }
  *g_v_hud=P.mode;
  if(P.mode!=last_mode || g_hud_mode!=last_asked){
    if(P.why) LOG("assists: HUD double asked, normal at %ux%u (%s; Double would cover %.1f %%)\n",w,h,P.why,P.share*100.0f);
    else if(P.mode==HUD_DOUBLE) LOG("assists: HUD double at %ux%u (x%.1f, %.1f %% of the picture; move %.4f,%.4f)\n",w,h,P.scale,P.share*100.0f,P.dx[0],P.dy[0]);
    else LOG("assists: HUD normal\n"); }
  last_mode=P.mode; last_asked=g_hud_mode; last_w=w; last_h=h; }

/* the main loop, every frame (main.c frametimer_poll) */
void assists_tick(void){
  extern void* g_code_mod; static int looked;
  if(!g_code_mod) return;
  if(!looked){ looked=1;
    g_v_damage=(volatile int*)plat_dl_sym(g_code_mod,"swr_damage_pct");
    g_v_hud=(volatile int*)plat_dl_sym(g_code_mod,"swr_hud_mode");
    g_v_grow=(volatile float*)plat_dl_sym(g_code_mod,"swr_hud_grow");
    if(!g_v_damage) LOG("assists: this game code was made before the assist patches: they come with its next rebuild (PLAY on the Play screen)\n"); }
  if(g_v_hud) hud_tick();
  if(g_v_damage && *g_v_damage!=g_damage_pct){ *g_v_damage=g_damage_pct; LOG("assists: damage taken %d%%\n",g_damage_pct); } }
