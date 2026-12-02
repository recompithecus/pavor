/* hud_mode=double layout plan (runtime/hud_plan.h).
   Build and run: gcc -O2 -Wall -o /tmp/thp work-profiler/test_hud_plan.c && /tmp/thp
   /tmp/thp --ladder prints the plan for the shape ladder, one piece per line, for the offline render
   (work-profiler/render_hud_plan.py). Checks:
   - Normal and Hidden never move or grow anything, at any size;
   - at 16:9 Double steps down to Normal (the share cap and the escape counter);
   - where Double is kept, every piece is inside the picture, the doubled group keeps the game's own margin at its
     corner, is twice the Normal size, and keeps HUD_GAP_MIN from every other piece; the minimap does not move;
   - the decision depends on the picture's shape only (the same shape at other sizes decides the same);
   - one pixel either side of the shape where Double starts. */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "../runtime/hud_plan.h"

static int fails, checked;
#define FAIL(...) do{ printf("FAIL " __VA_ARGS__); fails++; }while(0)
static int near(float a, float b){ return fabsf(a-b)<=0.01f+fabsf(b)*1e-5f; }

static void check(float W, float H){
  HudPlan n=hud_plan(W,H,HUD_NORMAL,1), h=hud_plan(W,H,HUD_HIDDEN,1), d=hud_plan(W,H,HUD_DOUBLE,1); checked++;
  if(n.mode!=HUD_NORMAL || n.scale!=1.0f || n.dx[0]!=0.0f || n.dx[1]!=0.0f || n.dy[0]!=0.0f || n.dy[1]!=0.0f) FAIL("%gx%g: Normal moves\n",W,H);
  if(h.mode!=HUD_HIDDEN || h.scale!=1.0f || h.dx[0]!=0.0f || h.dy[1]!=0.0f) FAIL("%gx%g: Hidden moves\n",W,H);
  if(d.mode==HUD_NORMAL){
    if(!d.why) FAIL("%gx%g: stepped down with no reason\n",W,H);
    if(d.scale!=1.0f || d.dx[0]!=0.0f || d.dx[1]!=0.0f) FAIL("%gx%g: stepped down but moves\n",W,H);
    return; }
  if(d.mode!=HUD_DOUBLE || d.scale!=HUD_DOUBLE || d.why) FAIL("%gx%g: bad Double plan\n",W,H);
  if(d.share>HUD_SHARE_MAX) FAIL("%gx%g: share %.3f over the cap\n",W,H,d.share);
  for(int i=0;i<HP_N;i++){ HudRect r=d.vis[i], m=n.vis[i];
    if(r.x<-0.5f || r.y<-0.5f || r.x+r.w>W+0.5f || r.y+r.h>H+0.5f) FAIL("%gx%g: %s outside the picture\n",W,H,HUD_PIECES[i].name);
    if(!HUD_PIECES[i].grows){ if(!near(r.x,m.x) || !near(r.w,m.w)) FAIL("%gx%g: %s moved\n",W,H,HUD_PIECES[i].name); continue; }
    if(!near(r.w,2.0f*m.w) || !near(r.h,2.0f*m.h)) FAIL("%gx%g: %s not twice Normal\n",W,H,HUD_PIECES[i].name);
    if(!near(r.y,m.y)) FAIL("%gx%g: %s left the top margin\n",W,H,HUD_PIECES[i].name);
    int left= HUD_PIECES[i].box.x<HUD_REF_W/3.0f;
    if(left? !near(r.x,m.x) : !near(r.x+r.w,m.x+m.w)) FAIL("%gx%g: %s left its corner margin\n",W,H,HUD_PIECES[i].name);
    for(int j=0;j<HP_N;j++) if(j!=i && hud_gap(r,d.vis[j])<HUD_GAP_MIN*d.u-0.01f) FAIL("%gx%g: %s meets %s\n",W,H,HUD_PIECES[i].name,HUD_PIECES[j].name); }
  /* the patch's move reproduces the drawn rectangle: container corner + offset, children scaled about it */
  for(int g=0,i=0;i<HP_N;i++){ if(!HUD_PIECES[i].grows) continue; const HudPiece* p=&HUD_PIECES[i];
    float Ax=hud_anchor(p->box.x+p->box.w*0.5f,HUD_REF_W); int sx= p->stretch && W*HUD_REF_H>H*HUD_REF_W; float ux= sx? W/HUD_REF_W : d.u;
    float bx= sx? p->box.x*ux : Ax*W+(p->box.x-Ax*HUD_REF_W)*d.u, by=p->box.y*d.u;   /* the shape patch's corner (top band: Ay 0) */
    float vx=bx+d.dx[g]*W+(p->vis.x-p->box.x)*ux*HUD_DOUBLE, vy=by+d.dy[g]*H+(p->vis.y-p->box.y)*d.u*HUD_DOUBLE;
    if(!near(vx,d.vis[i].x) || !near(vy,d.vis[i].y)) FAIL("%gx%g: %s patch move gives %.1f,%.1f, plan %.1f,%.1f\n",W,H,p->name,vx,vy,d.vis[i].x,d.vis[i].y);
    g++; } }

static void print(float W, float H, int mode){
  HudPlan P=hud_plan(W,H,mode,1);
  for(int i=0;i<HP_N;i++) printf("%g %g %d %d %s %.4f %.4f %s %.1f %.1f %.1f %.1f %d\n",W,H,P.asked,P.mode,P.why? P.why : "-",P.share,P.u,
    HUD_PIECES[i].name,P.vis[i].x,P.vis[i].y,P.vis[i].w,P.vis[i].h,HUD_PIECES[i].grows); }

int main(int argc, char** argv){
  static const float ladder[][2]={{1920,1080},{2688,1216},{1600,1200},{1240,1080},{2560,1080},{5120,1440},{640,480},{3840,2160},{1080,1920},
    {1337,777},{1009,1733}};
  if(argc>1 && !strcmp(argv[1],"--ladder")){ for(unsigned i=0;i<sizeof ladder/sizeof ladder[0];i++){ print(ladder[i][0],ladder[i][1],HUD_NORMAL); print(ladder[i][0],ladder[i][1],HUD_DOUBLE); } return 0; }
  for(unsigned i=0;i<sizeof ladder/sizeof ladder[0];i++){ HudPlan d=hud_plan(ladder[i][0],ladder[i][1],HUD_DOUBLE,1);
    printf("%5gx%-5g Double -> %-6s share %4.1f %%%s%s\n",ladder[i][0],ladder[i][1],d.mode==HUD_DOUBLE? "Double" : "Normal",d.share*100.0f,d.why? "  stepped down: " : "",d.why? d.why : ""); }
  if(hud_plan(1920,1080,HUD_DOUBLE,1).mode!=HUD_NORMAL) FAIL("16:9 keeps Double\n");
  if(hud_plan(1600,900,HUD_DOUBLE,0).mode!=HUD_NORMAL) FAIL("16:9 base keeps Double\n");
  if(hud_plan(0,0,HUD_DOUBLE,1).mode!=HUD_NORMAL) FAIL("no size keeps Double\n");
  /* every window from 64x64 to 8192x8192 in steps of 8 and 7 */
  for(float W=64;W<=8192;W+=8) for(float H=64;H<=8192;H+=7) check(W,H);
  /* shape only: the same shape at four sizes decides the same */
  for(float W=640;W<=8192;W+=16){ float H=floorf(W*0.45f); int m=hud_plan(W,H,HUD_DOUBLE,1).mode;
    for(int k=2;k<=4;k++) if(hud_plan(W*k,H*k,HUD_DOUBLE,1).mode!=m) FAIL("%gx%g and x%d decide differently\n",W,H,k); }
  /* the threshold at height 1080: the narrowest width that keeps Double, and one pixel less */
  float t=0; for(float W=1920;W<=4000;W+=1) if(hud_plan(W,1080,HUD_DOUBLE,1).mode==HUD_DOUBLE){ t=W; break; }
  if(!t) FAIL("Double never kept at height 1080\n");
  else { HudPlan a=hud_plan(t,1080,HUD_DOUBLE,1), b=hud_plan(t-1,1080,HUD_DOUBLE,1);
    printf("Double from %gx1080 (%.3f:1); %gx1080 steps down (%s)\n",t,t/1080.0f,t-1,b.why? b.why : "?");
    if(a.mode!=HUD_DOUBLE || b.mode!=HUD_NORMAL) FAIL("threshold\n");
    for(float W=t;W<=8192;W+=1) if(hud_plan(W,1080,HUD_DOUBLE,1).mode!=HUD_DOUBLE){ FAIL("%gx1080 steps down past the threshold\n",W); break; } }
  printf("%d sizes, %d failures\n",checked,fails);
  return fails!=0; }
