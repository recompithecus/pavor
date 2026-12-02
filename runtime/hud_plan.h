/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the Apache License 2.0. See LICENSE.txt and NOTICE.txt;
   any copy or derived work must keep the credit to SwitchRecomp by MZ Labs. */
/* hud_mode=double (assists.c): where the gameplay HUD goes and at what size, as one pure function of the picture's
   size. The game patch (code_096.c, F_8B2156C) applies what it returns; work-profiler/test_hud_plan.c tests it and
   draws it for the shape ladder.

   The picture is the game's base render size (aspect=window: the window's shape; otherwise 16:9). GUI positions are
   fractions of it. With aspect=window the GUI shape patch keeps every piece at its 16:9 pixel size, at the edge or
   centre it sits nearest; that is "Normal" here: a piece at p (1920x1080 reference pixels) sits at A*S + (p - A*Sr)*u,
   with A its anchor (0, 0.5 or 1 per axis), S the picture's side, Sr the reference side and u the 16:9 rectangle that
   fits the picture over 1920x1080. The minimap is left out of that map (A5: its view is built from its properties):
   with fill on a picture wider than 16:9 it keeps the game's own, stretched place and width (x and width in fractions
   of the picture's width).

   Double draws the top-left group (energy, missiles, Aeion gauge) at HUD_DOUBLE times that size. The minimap stays
   at Normal size: the game sizes and places it every frame from its own view, and a view built larger does not yet
   bring its frame along (see the GUI patch, code_154.c). A group that grows grows away from its corner: its drawn edge keeps the game's own margin to the picture's edge, so a piece
   the game already puts at the edge gets no second offset. Double needs room, and steps down to Normal for the whole
   HUD when either check fails:
   - share: the two corner groups together cover more than HUD_SHARE_MAX of the picture;
   - collision: a doubled group comes closer than HUD_GAP_MIN (reference pixels, scaled with the HUD) to another piece
     of the top band, in either axis: the other group, the escape counter or the Boss Rush time band. Those two show
     only at times, but they carry a timer that must stay readable, so the room is kept for them always.
   At 16:9 and on narrower or taller pictures the doubled corner groups would meet the timers: Double steps down there.

   The piece table is the game's own layout (romfs gui/scripts iconshudcomposition and escapecomposition .bmscp, read
   with mercury-engine-data-structures), checked against a 1920x1080 still: box is the GUI container the game composes
   (its top-left corner is what the patch moves, and the children's offsets from it scale with it), vis what is drawn
   (frames and glows included). */
#ifndef SWR_HUD_PLAN_H
#define SWR_HUD_PLAN_H

enum { HUD_NORMAL=0, HUD_HIDDEN=1, HUD_DOUBLE=2 };
enum { HP_STATUS, HP_MINIMAP, HP_ESCAPE, HP_BOSSRUSH, HP_N };

#define HUD_REF_W 1920.0f
#define HUD_REF_H 1080.0f
#define HUD_DOUBLE 2.0f          /* Double's size over Normal's */
#define HUD_SHARE_MAX 0.25f      /* the most of the picture's area the two groups may cover at Double: a quarter (guess) */
#define HUD_GAP_MIN 24.0f        /* reference pixels between a doubled group and any other piece of the band (guess) */

typedef struct { float x, y, w, h; } HudRect;
typedef struct { const char* name; HudRect box, vis; int grows, stretch; } HudPiece;

/* 1920x1080 reference pixels, the game's Normal layout at 16:9 */
static const HudPiece HUD_PIECES[HP_N]={
  /* HUDComposition (X 0.0325 Y 0.069, 0.0625 x 0.1111); drawn: Background and Line_top (Center anchors), the Aeion bar
     (AEIONBARComposition X 0.0044 Y 0.0912, 0.205 x 0.0222, and its frame) */
  {"status",   {62.4f,  74.5f, 120.0f, 120.0f}, {48.0f,  43.0f, 417.0f, 158.0f}, 1, 0},
  /* minimapComposition (X 0.843 Y 0.04, 0.145 x 0.1589); drawn to the edge of MapBorder-glow (-0.0075, -0.0111,
     0.1587 x 0.1833) */
  {"minimap",  {1618.6f, 43.2f, 278.4f, 171.6f}, {1604.0f, 31.0f, 305.0f, 198.0f}, 0, 1},
  /* escapecomposition Counter (X 0.25 Y 0.0389, 0.5 x 0.1111); drawn: Background and the corner decorations */
  {"escape",   {480.0f,  42.0f, 960.0f, 120.0f}, {747.0f,  40.0f, 426.0f, 121.0f}, 0, 0},
  /* BossRushPanel (Center 0, -0.31, 0.3 x 0.2); drawn: the time band's gradients (0.38-0.62) and the two labels */
  {"bossrush", {672.0f,  97.0f, 576.0f, 216.0f}, {730.0f,  11.0f, 460.0f, 264.0f}, 0, 0},
};

typedef struct {
  int asked, mode;          /* the mode asked for and the mode used (Double can step down to Normal) */
  float scale, u;           /* HUD size over Normal; 16:9 rectangle over 1920x1080 */
  float share;              /* what the corner groups would cover at Double, of the picture's area */
  const char* why;          /* why Double stepped down, or 0 */
  HudRect vis[HP_N];        /* where each piece is drawn, picture pixels */
  float dx[2], dy[2];       /* the patch's move for the left-corner and right-corner group, fractions of the picture,
                               on top of the GUI shape patch's own (0 at Normal) */
} HudPlan;

/* nearest third, as the GUI shape patch picks a piece's anchor */
static float hud_anchor(float centre, float side){ float t=centre/side; return t<1.0f/3.0f? 0.0f : t>2.0f/3.0f? 1.0f : 0.5f; }

/* a piece at its Normal place, or grown by g from its anchor's edge (keeping its drawn margin there). sx: the piece
   is stretched with the picture's width (the minimap, with fill on a wide picture) */
static HudRect hud_place(const HudPiece* p, float W, float H, float u, float g, int sx, float* ox, float* oy){
  float Ax=hud_anchor(p->box.x+p->box.w*0.5f,HUD_REF_W), Ay=hud_anchor(p->box.y+p->box.h*0.5f,HUD_REF_H);
  float ux= sx? W/HUD_REF_W : u;   /* pixels per reference pixel across */
  float bx= sx? p->box.x*ux : Ax*W+(p->box.x-Ax*HUD_REF_W)*u, by=Ay*H+(p->box.y-Ay*HUD_REF_H)*u;   /* the container's Normal corner */
  float vx= sx? p->vis.x*ux : Ax*W+(p->vis.x-Ax*HUD_REF_W)*u, vy=Ay*H+(p->vis.y-Ay*HUD_REF_H)*u;   /* what is drawn, Normal */
  float vw=p->vis.w*ux, vh=p->vis.h*u;
  /* grown: the drawn rectangle keeps its anchor-side edge (or centre), the container moves to stay under it */
  float gx=vx+Ax*vw*(1.0f-g), gy=vy+Ay*vh*(1.0f-g);
  float cx=gx-(p->vis.x-p->box.x)*ux*g, cy=gy-(p->vis.y-p->box.y)*u*g;
  if(ox) *ox=(cx-bx)/W;
  if(oy) *oy=(cy-by)/H;
  HudRect r={gx,gy,vw*g,vh*g}; return r; }

/* the gap between two rectangles: negative when they overlap; the larger of the two axes' gaps */
static float hud_gap(HudRect a, HudRect b){
  float gx= a.x<b.x? b.x-(a.x+a.w) : a.x-(b.x+b.w), gy= a.y<b.y? b.y-(a.y+a.h) : a.y-(b.y+b.h);
  return gx>gy? gx : gy; }

/* fill: aspect=window, the GUI shape patch in use */
static HudPlan hud_plan(float W, float H, int mode, int fill){
  HudPlan P; int i, j;
  P.asked=mode; P.mode= mode==HUD_HIDDEN? HUD_HIDDEN : mode==HUD_DOUBLE? HUD_DOUBLE : HUD_NORMAL;
  P.why=0; P.share=0.0f; P.dx[0]=P.dx[1]=P.dy[0]=P.dy[1]=0.0f;
  P.u= W*HUD_REF_H<H*HUD_REF_W? W/HUD_REF_W : H/HUD_REF_H;
  if(!(W>0.0f) || !(H>0.0f)){ P.u=1.0f; if(P.mode==HUD_DOUBLE){ P.mode=HUD_NORMAL; P.why="no picture size"; } }
  for(int pass=0;pass<2;pass++){
    int dbl= P.mode==HUD_DOUBLE;
    P.scale= dbl? HUD_DOUBLE : 1.0f;
    float area=0.0f; int g=0;
    for(i=0;i<HP_N;i++){ const HudPiece* p=&HUD_PIECES[i]; float ox, oy; int sx= p->stretch && fill && W*HUD_REF_H>H*HUD_REF_W;
      P.vis[i]=hud_place(p,W,H,P.u,(dbl && p->grows)? HUD_DOUBLE : 1.0f,sx,&ox,&oy);
      if(p->grows){ if(g<2){ P.dx[g]=dbl? ox : 0.0f; P.dy[g]=dbl? oy : 0.0f; } g++; }
      if(i<HP_ESCAPE){ HudRect d=hud_place(p,W,H,P.u,p->grows? HUD_DOUBLE : 1.0f,sx,0,0); area+=d.w*d.h; } }
    P.share=area/(W*H);
    if(!dbl) break;
    if(P.share>HUD_SHARE_MAX){ P.why="share"; P.mode=HUD_NORMAL; continue; }
    for(i=0;i<HP_N && !P.why;i++){
      HudRect r=P.vis[i];
      if(r.x<-0.5f || r.y<-0.5f || r.x+r.w>W+0.5f || r.y+r.h>H+0.5f) P.why="outside the picture";
      if(!HUD_PIECES[i].grows) continue;
      for(j=0;j<HP_N && !P.why;j++) if(j!=i && hud_gap(r,P.vis[j])<HUD_GAP_MIN*P.u) P.why=HUD_PIECES[j].name; }
    if(!P.why) break;
    P.mode=HUD_NORMAL; }
  return P; }
#endif
