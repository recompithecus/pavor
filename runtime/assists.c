/* Assists and readability. Apache-2.0; see LICENSE.txt and NOTICE.txt. */
/* Settings that change how the game plays or reads. Each one is a game patch (dread/dread_v210_patches.json) that reads
   a variable the patched game code exports; this file sets those variables from the ini every frame, so every row
   applies live, and a row at its default leaves the game as shipped. Game code made before these patches has no such
   variables: the rows then do nothing and the log says so once.
     hud_mode      normal | hidden. Hidden makes the HUD's per-frame update (code_154.c F_91E6558) read its
                   force-visibility state as hidden and its minimap as switched off (as Lua Game.EnableMinimap(false)),
                   and the minimap manager (code_125.c F_8E949C0) hide its map view: the HUD fades out as in a
                   cutscene. Dialogue, item messages, the map screen and the menus are other screens and stay.
                   swr_hud_mode is an int, so a later mode can add a value.
     damage_taken  percent of the damage Samus takes: 50, 100, 200 or 400 (code_150.c F_916546C, the spot the
                   built-in Infinite HP cheat uses). Shown with the cheats.
     screen_shake  1 | 0. Off: camera shake effects are not started (code_146.c F_90E9804, which starts every camera
                   effect); other camera effects and the camera itself are unchanged. */
#include "rt.h"

static int g_hud_mode, g_damage_pct=100, g_shake_off;
static volatile int *g_v_hud, *g_v_damage, *g_v_shake;

void assists_ini(const char* k, const char* v){
  if(!strcmp(k,"hud_mode")) g_hud_mode= !strcmp(v,"hidden")? 1 : 0;
  else if(!strcmp(k,"damage_taken")){ int p=atoi(v); g_damage_pct= (p==50||p==200||p==400)? p : 100; }
  else if(!strcmp(k,"screen_shake")) g_shake_off= atoi(v)==0; }

/* the main loop, every frame (main.c frametimer_poll) */
void assists_tick(void){
  extern void* g_code_mod; static int looked;
  if(!g_code_mod) return;
  if(!looked){ looked=1;
    g_v_hud=(volatile int*)plat_dl_sym(g_code_mod,"swr_hud_mode");
    g_v_damage=(volatile int*)plat_dl_sym(g_code_mod,"swr_damage_pct");
    g_v_shake=(volatile int*)plat_dl_sym(g_code_mod,"swr_shake_off");
    if(!g_v_hud) LOG("assists: this game code was made before the assist patches: they come with its next rebuild (PLAY on the Play screen)\n"); }
  if(g_v_hud && *g_v_hud!=g_hud_mode){ *g_v_hud=g_hud_mode; LOG("assists: HUD %s\n",g_hud_mode? "hidden" : "normal"); }
  if(g_v_damage && *g_v_damage!=g_damage_pct){ *g_v_damage=g_damage_pct; LOG("assists: damage taken %d%%\n",g_damage_pct); }
  if(g_v_shake && *g_v_shake!=g_shake_off){ *g_v_shake=g_shake_off; LOG("assists: screen shake %s\n",g_shake_off? "off" : "on"); } }
