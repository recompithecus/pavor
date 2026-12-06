/* Assists and readability. Apache-2.0; see LICENSE.txt and NOTICE.txt. */
/* Settings that change how the game plays or reads. Each one is a game patch (dread/dread_v210_patches.json) that reads
   a variable the patched game code exports; this file sets those variables from the ini every frame, so every row
   applies live, and a row at its default leaves the game as shipped. Game code made before these patches has no such
   variables: the rows then do nothing and the log says so once.
     damage_taken  percent of the damage Samus takes: 50, 100, 200 or 400 (code_150.c F_916546C, the spot the
                   built-in Infinite HP cheat uses). Shown with the cheats. */
#include "rt.h"

static int g_damage_pct=100;
static volatile int *g_v_damage;

void assists_ini(const char* k, const char* v){
  if(!strcmp(k,"damage_taken")){ int p=atoi(v); g_damage_pct= (p==50||p==200||p==400)? p : 100; } }

/* the main loop, every frame (main.c frametimer_poll) */
void assists_tick(void){
  extern void* g_code_mod; static int looked;
  if(!g_code_mod) return;
  if(!looked){ looked=1;
    g_v_damage=(volatile int*)plat_dl_sym(g_code_mod,"swr_damage_pct");
    if(!g_v_damage) LOG("assists: this game code was made before the assist patches: they come with its next rebuild (PLAY on the Play screen)\n"); }
  if(g_v_damage && *g_v_damage!=g_damage_pct){ *g_v_damage=g_damage_pct; LOG("assists: damage taken %d%%\n",g_damage_pct); } }
