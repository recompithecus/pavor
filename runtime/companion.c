/* SPDX-License-Identifier: Apache-2.0
   Copyright 2026 Simon W. Jackson

   Companion hook, runtime side. The contract is companion.h. Here: the weak empty chk_frame, the loader for one module
   in <data root>/companion/, chk_runtime_info, the bounded chk_guest_read, and companion_frame(), which main.c calls
   at the end of each present (vi_show_buffer, after the pacing wait).

   Why there, and only on the main thread: Metroid Dread's main guest thread presents every play and menu frame at the
   end of its main-loop iteration, after its update. Another thread presents the loading screens while the main
   thread loads, so presents by other threads get no call.

   The hold (ABI 2, chk_hold): companion_frame holds the main thread at frame end while a module asks for it. The
   guest clock stops (main.c guest_clock_hold), the audio fades to silence and its voices stop (audio.c), the game
   gets neutral input (companion_input, from backend_x11.c video_poll), and the last frame stays on screen with the
   PAUSE overlay (dread_ui/ov.cpp). Without a module none of it runs: every entry point returns on a NULL test.

   Modules load on Linux only for now: the module resolves chk_runtime_info and chk_guest_read from the runtime,
   which Linux builds link with -rdynamic, and chk_guest_read copies with process_vm_readv. */
#define _GNU_SOURCE 1
#include "rt.h"
#include "companion.h"
#include "companion_overlay.h"

#if defined(__linux__)
#include <dlfcn.h>
#include <errno.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

#ifndef SWR_RUNTIME_VERSION
#define SWR_RUNTIME_VERSION "unknown"   /* without an installed release's update.txt; a build may set it */
#endif

extern int g_frames;

/* ---- weak empty defaults: a module linked into the runtime replaces them; without one they do nothing */
#if defined(__GNUC__) && !defined(_WIN32)
static void chk_frame_none(const struct chk_frame_info* info){ (void)info; }
static int chk_module_load_none(const struct chk_runtime_info* info){ (void)info; return 0; }
void chk_frame(const struct chk_frame_info* info) __attribute__((weak, alias("chk_frame_none")));
int chk_module_load(const struct chk_runtime_info* info) __attribute__((weak, alias("chk_module_load_none")));
#endif

typedef void (*ChkFrameFn)(const struct chk_frame_info*);
typedef int (*ChkLoadFn)(const struct chk_runtime_info*);
typedef void (*ChkInputFn)(struct chk_input*);
static ChkFrameFn g_chk_frame;   /* NULL: no module, companion_frame returns at once */
static ChkInputFn g_chk_input;   /* optional (ABI 2) */
static volatile int g_hold_req;  /* chk_hold: the module wants the game held */
static volatile int g_held;      /* the main thread is in the hold loop */
static volatile int g_overlay;   /* the PAUSE overlay draws at each present (ov.cpp) */
static volatile u32 g_input_polls;   /* companion_input calls: the release waits for the player's input to be back */
static struct chk_runtime_info g_chk_info;
static struct chk_module_base g_chk_mods[16];
static u64 g_chk_last_frame=(u64)-1;

const struct chk_runtime_info* chk_runtime_info(void){ return &g_chk_info; }

int chk_guest_read(uint64_t addr, void* buf, size_t n){
  if(!buf || n>CHK_READ_MAX) return CHK_ERR_ARGS;
  if(!n) return CHK_OK;
  if(addr>=AS_SIZE || n>AS_SIZE-addr) return CHK_ERR_UNMAPPED;
  /* every byte must be in guest memory the runtime has mapped readable (the block list behind svcQueryMemory) */
  for(u64 a=addr, end=addr+n; a<end;){ MemBlock b; mem_query(a,&b);
    if(b.state==MS_FREE || b.state==MS_INACCESSIBLE || !(b.perm&PERM_R) || b.addr+b.size<=a) return CHK_ERR_UNMAPPED;
    a=b.addr+b.size; }
#if defined(__linux__)
  /* the game can unmap between the check and the copy: process_vm_readv on our own process returns EFAULT for a page
     that is gone, where memcpy would crash. A short count means part of the range went away */
  struct iovec local={buf,n}, remote={(void*)GP(addr),n};
  ssize_t got=process_vm_readv(getpid(),&local,1,&remote,1,0);
  if(got==(ssize_t)n) return CHK_OK;
  if(got>=0 || errno==EFAULT) return CHK_ERR_UNMAPPED;
  { static int said; if(!said){ said=1; WARN("companion: process_vm_readv failed (errno %d): guest reads are off\n",errno); } }
  return CHK_ERR_PLATFORM;
#else
  return CHK_ERR_PLATFORM;
#endif
}

/* ABI 3. The same checks as chk_guest_read, plus write permission; process_vm_writev on our own process reports a
   page that went away instead of crashing */
int chk_guest_write(uint64_t addr, const void* buf, size_t n){
  if(!buf || n>CHK_READ_MAX) return CHK_ERR_ARGS;
  if(!n) return CHK_OK;
  if(addr>=AS_SIZE || n>AS_SIZE-addr) return CHK_ERR_UNMAPPED;
  for(u64 a=addr, end=addr+n; a<end;){ MemBlock b; mem_query(a,&b);
    if(b.state==MS_FREE || b.state==MS_INACCESSIBLE || (b.perm&PERM_RW)!=PERM_RW || b.addr+b.size<=a) return CHK_ERR_UNMAPPED;
    a=b.addr+b.size; }
#if defined(__linux__)
  struct iovec local={(void*)buf,n}, remote={(void*)GP(addr),n};
  ssize_t got=process_vm_writev(getpid(),&local,1,&remote,1,0);
  if(got==(ssize_t)n) return CHK_OK;
  if(got>=0 || errno==EFAULT) return CHK_ERR_UNMAPPED;
  return CHK_ERR_PLATFORM;
#else
  return CHK_ERR_PLATFORM;
#endif
}

/* ABI 3: game calls. Only on the main thread while chk_frame runs (g_in_frame): the thread is then at the end of its
   frame, inside the present (vi's queue-buffer request, no runtime lock held), and its guest registers are those of
   that request. The call runs below a scratch area under the thread's stack pointer, with its own return address
   (CALL_RET, never code), and everything the thread had is put back afterwards: all registers, and the IPC message
   buffer at the start of its TLS (the game's own request is still in it; a call that talks to a service writes
   there). */
#define CALL_RET 0xFFFFFFFFFFFFFFF0ull
#define SCRATCH_MAX (16u<<10)
static int g_in_frame;               /* main thread: inside a chk_frame call */
static u64 g_scratch_top, g_scratch_used;
uint64_t chk_guest_scratch(size_t n){
  if(!g_in_frame) return 0;
  KThread* t=kthread_cur(); if(!t || !t->is_main) return 0;
  n=(n+15)&~(size_t)15; if(!n || n>SCRATCH_MAX || g_scratch_used+n>SCRATCH_MAX) return 0;
  g_scratch_used+=n; return g_scratch_top-g_scratch_used; }
int chk_guest_call(struct chk_call* k){
  if(!k || k->struct_size<sizeof *k) return CHK_ERR_ARGS;
  KThread* t=kthread_cur(); if(!g_in_frame || !t || !t->is_main) return CHK_ERR_STATE;
  CPU* c=&t->cpu;
  if(k->fn<c->code_lo || k->fn>=c->code_hi || (k->fn&3)) return CHK_ERR_ARGS;
  static CPU saved; static u8 ipc[0x100];
  memcpy(&saved,c,sizeof saved);
  u64 tls=c->tpidrro; int has_tls= tls && chk_guest_read(tls,ipc,sizeof ipc)==CHK_OK;
  for(int i=0;i<8;i++){ c->x[i]=k->x[i]; c->v[i].d[0]=k->v[i]; c->v[i].d[1]=0; }
  c->x[30]=CALL_RET; c->x[31]=(g_scratch_top-g_scratch_used-64)&~15ull; c->pc=k->fn; c->excl_on=0;
  GuestFn f=swr_lookup(c,k->fn); f(c,k->fn);
  while(c->pc!=CALL_RET){ if(!c->pc) break; GuestFn g=swr_lookup(c,c->pc); g(c,c->pc); }
  int ok=c->pc==CALL_RET;
  k->ret_x0=c->x[0]; k->ret_v0=c->v[0].d[0];
  memcpy(c,&saved,sizeof saved);
  if(has_tls) memcpy(GP(tls),ipc,sizeof ipc);
  if(!ok){ WARN("companion: guest call %llx did not return to the module\n",(unsigned long long)k->fn); return CHK_ERR_PLATFORM; }
  return CHK_OK; }

/* ABI 3: the strided gather, under the memory map's lock (mem.c mem_gather) */
int chk_guest_gather(uint64_t addr, uint32_t elem, uint64_t stride, uint32_t count, void* out){
  if(!out || elem<1 || elem>16 || !count || count>CHK_GATHER_MAX_COUNT || stride<elem || (u64)elem*count>CHK_READ_MAX) return CHK_ERR_ARGS;   /* the count bounds the lock's hold */
  u64 span=(u64)(count-1)*stride+elem;
  if(stride>CHK_READ_MAX || span>CHK_READ_MAX) return CHK_ERR_ARGS;
  if(addr>=AS_SIZE || span>AS_SIZE-addr) return CHK_ERR_UNMAPPED;
  return mem_gather(addr,elem,stride,count,(u8*)out)? CHK_OK : CHK_ERR_UNMAPPED; }

/* ABI 3: the overlay's look, read by dread_ui/ov.cpp at each overlay frame (ov_look), the note included */
static PMutex g_ovl_lk; static int g_ovl_init;
static u32 g_ovl_dim=89, g_ovl_text=1, g_ovl_w, g_ovl_h, g_ovl_rev; static u8* g_ovl_px; static float g_ovl_height;
static char g_ovl_note[CHK_OVERLAY_NOTE_MAX+1]; static volatile int g_ovl_has_note;
int chk_overlay_set(const struct chk_overlay* o){
  if(!o || o->struct_size<offsetof(struct chk_overlay,note) || o->dim>255) return CHK_ERR_ARGS;   /* the size before note still goes */
  int with_note= o->struct_size>=offsetof(struct chk_overlay,note)+sizeof o->note;
  if(o->w || o->h){ if(!o->rgba || !o->w || !o->h || o->w>4096 || o->h>4096 || !(o->height>=0.0f && o->height<=1.0f)) return CHK_ERR_ARGS; }
  if(!__atomic_exchange_n(&g_ovl_init,1,__ATOMIC_ACQ_REL)) pm_init(&g_ovl_lk);
  u8* px=NULL; if(o->w && !g_ovl_px){ px=malloc((size_t)o->w*o->h*4); if(!px) return CHK_ERR_ARGS; memcpy(px,o->rgba,(size_t)o->w*o->h*4); }
  pm_lock(&g_ovl_lk);
  int had_note=g_ovl_has_note;
  g_ovl_dim=o->dim; g_ovl_text=!!o->text;
  if(px){ g_ovl_px=px; g_ovl_w=o->w; g_ovl_h=o->h; g_ovl_height=o->height; }
  if(with_note){ snprintf(g_ovl_note,sizeof g_ovl_note,"%s",o->note? o->note : ""); __atomic_store_n(&g_ovl_has_note,g_ovl_note[0]!=0,__ATOMIC_RELEASE); }
  g_ovl_rev++;
  pm_unlock(&g_ovl_lk);
  if(with_note && (had_note || g_ovl_has_note)) LOG("companion: overlay note %s\n",g_ovl_has_note? "shown" : "cleared");   /* never the note's text: it may be a pairing code */
  else LOG("companion: overlay dim %u/255, %s\n",o->dim,g_ovl_px? "an image" : o->text? "the PAUSE text" : "no text");
  return with_note? CHK_OVERLAY_NOTE : CHK_OK; }
/* ov.cpp: the look now. The image's pixels stay valid for the process once set; note (cap bytes) is copied */
void companion_overlay_look(u32* dim, u32* text, u32* w, u32* h, const u8** px, float* height, u32* rev, char* note, u32 cap){
  if(cap) note[0]=0;
  if(!g_ovl_init){ *dim=89; *text=1; *w=*h=0; *px=NULL; *height=0; *rev=0; return; }
  pm_lock(&g_ovl_lk); *dim=g_ovl_dim; *text=g_ovl_text; *w=g_ovl_w; *h=g_ovl_h; *px=g_ovl_px; *height=g_ovl_height; *rev=g_ovl_rev;
  if(cap) snprintf(note,cap,"%s",g_ovl_note);
  pm_unlock(&g_ovl_lk); }

static void info_fill(void){
  struct chk_runtime_info* r=&g_chk_info; memset(r,0,sizeof *r);
  r->struct_size=sizeof *r; r->abi_version=CHK_ABI_VERSION;
  r->runtime_name="SwitchRecomp"; r->runtime_version=SWR_RUNTIME_VERSION;
  r->game_title= g_mod && g_mod->title? g_mod->title : "";
  r->title_id=g_title_id; r->guest_base=(uint64_t)(uintptr_t)g_mem; r->guest_size=AS_SIZE;
  u32 n=0;
  for(u32 i=0; g_mod && i<g_mod->nmods && n<16; i++){ const SwrModInfo* m=&g_mod->mods[i]; struct chk_module_base* o=&g_chk_mods[n++];
    o->name=m->name; o->base=m->base; o->size=m->size; memcpy(o->build_id,m->build_id,32);
    if(!strcmp(m->name,"main")) memcpy(r->build_id,m->build_id,32); }
  r->module_count=n; r->modules=g_chk_mods; }

/* Start-up, after the game's modules are mapped and before the game starts. Loads one module from
   <data root>/companion/ only when that folder exists: no folder, no load, no log line. */
void companion_init(void){
  info_fill();
#if defined(__GNUC__) && !defined(_WIN32)
  if(chk_frame!=chk_frame_none){   /* a module linked into the runtime */
    if(chk_module_load!=chk_module_load_none && chk_module_load(&g_chk_info)){ LOG("companion: the linked module refused to load\n"); return; }
    g_chk_frame=chk_frame; LOG("companion: linked module active (ABI %d)\n",CHK_ABI_VERSION); return; }
#endif
  char dir[1100]; snprintf(dir,sizeof dir,"%scompanion",g_datadir);
  if(!plat_is_dir(dir)) return;
  { /* the installed release's version: the "version" line of update.txt beside the program (fe_update.cpp) */
    static char ver[64]; char p[1100]; snprintf(p,sizeof p,"%supdate.txt",g_exedir); FILE* f=fopen(p,"r");
    if(f){ char l[256]; while(fgets(l,sizeof l,f)) if(!strncmp(l,"version ",8)){ size_t n=strcspn(l+8,"\r\n"); if(n && n<sizeof ver){ memcpy(ver,l+8,n); ver[n]=0; g_chk_info.runtime_version=ver; } break; }
      fclose(f); } }
#if defined(__linux__)
  char found[8][512]; int nf=0; PDir d;
  if(!plat_dir_open(&d,dir)){
    while(plat_dir_next(&d)){ size_t l=strlen(d.name);
      if(!d.is_dir && l>3 && !strcmp(d.name+l-3,".so")){ if(nf<8) snprintf(found[nf],sizeof found[nf],"%s",d.name); nf++; } }
    plat_dir_close(&d); }
  if(nf==0){ LOG("companion: %s/ has no module (*.so): none loaded\n",dir); return; }
  if(nf>1){ LOG("companion: %s/ has %d modules (*.so), it takes one: none loaded\n",dir,nf); return; }
  char path[1700]; snprintf(path,sizeof path,"%s/%s",dir,found[0]);
  void* h=dlopen(path,RTLD_NOW|RTLD_LOCAL);
  if(!h){ LOG("companion: cannot load %s: %s\n",path,dlerror()); return; }
  ChkFrameFn f=(ChkFrameFn)dlsym(h,"chk_frame"); ChkLoadFn ld=(ChkLoadFn)dlsym(h,"chk_module_load");
  ChkInputFn in=(ChkInputFn)dlsym(h,"chk_input");
  if(!f){ LOG("companion: %s has no chk_frame: not loaded\n",path); dlclose(h); return; }
  if(ld){ int rc=ld(&g_chk_info); if(rc){ LOG("companion: %s refused to load (chk_module_load returned %d)\n",path,rc); dlclose(h); return; } }
  g_chk_input=in; g_chk_frame=f;
  LOG("companion: loaded %s (ABI %d)%s\n",path,CHK_ABI_VERSION,in? ", with input" : "");
#else
  LOG("companion: %s/ exists, but this build loads companion modules on Linux only\n",dir);
#endif
}

void chk_hold(int on){ __atomic_store_n(&g_hold_req,!!on,__ATOMIC_RELEASE); }
int companion_held(void){ return g_held; }
/* ABI 3: the module's allow window for new voices during a hold (audio.c): only voices that start before it ends play */
static volatile u64 g_audio_allow_until;
/* ABI 3: a short rumble pulse of the module's own, layered on the game's rumble by the backend's
   controller poll (backend_x11.c video_poll, the input thread, which runs while the game is held) */
volatile int g_pad_rumble=-1;   /* backend: 1 the pad has motors, 0 not (SDL says so, or a rumble call failed), -1 no pad yet */
static volatile u64 g_rb_t0; static volatile u32 g_rb_on, g_rb_gap, g_rb_n; static volatile float g_rb_lo, g_rb_hi;
int chk_rumble(float low, float high, uint32_t on_ms, uint32_t gap_ms, uint32_t count){
  extern int g_opt_rumble; extern volatile int g_rumble_mute;
  if(!(low>=0&&low<=1&&high>=0&&high<=1) || !on_ms || on_ms>500 || gap_ms>500 || !count || count>4) return CHK_ERR_ARGS;
  if(g_opt_rumble<=0 || g_rumble_mute) return 2;   /* [Input] rumble = 0: nothing */
  float s=g_opt_rumble/100.0f;
  g_rb_lo=low*s; g_rb_hi=high*s; g_rb_on=on_ms; g_rb_gap=gap_ms; g_rb_n=count; __atomic_store_n(&g_rb_t0,plat_ns(),__ATOMIC_RELEASE);
  return g_pad_rumble==1? CHK_OK : 1; }   /* 1: no pad with motors to play it */
int companion_rumble(u64 now,float* lo,float* hi,u32* left){   /* backend: the pulse's amplitudes now */
  u64 t0=__atomic_load_n(&g_rb_t0,__ATOMIC_ACQUIRE); if(!t0) return 0;
  u64 period=(u64)(g_rb_on+g_rb_gap)*1000000ull, end=period*g_rb_n, d=now-t0;
  if(d>=end){ return 0; }
  if(d%period >= (u64)g_rb_on*1000000ull){ *lo=*hi=0; return 1; }
  *lo=g_rb_lo; *hi=g_rb_hi; *left=(u32)((g_rb_on*1000000ull-d%period)/1000000ull); return 1; }
/* ABI 3: a module callback before a guest function, for calls that go through the dispatch table
   (indirect calls: function pointers, virtual calls, signals). The table entry is swapped for a wrapper that calls the
   callback with x0..x3 and then the original, unchanged. Direct calls from generated code do not pass the table and
   are not seen. Up to 8 functions; the first firing of each is logged once. */
typedef void (*ChkHookCb)(uint64_t pc, const uint64_t *x, void *ctx);
static struct { u64 pc; GuestFn orig; ChkHookCb cb; void* ctx; volatile int fired; } g_hooks[8]; static volatile int g_nhooks;
static void chk_hook_wrap(CPU* RESTRICT c, u64 e){
  int n=__atomic_load_n(&g_nhooks,__ATOMIC_ACQUIRE);
  for(int k=0;k<n;k++) if(g_hooks[k].pc==e){
    if(!g_hooks[k].fired){ g_hooks[k].fired=1; LOG("companion: hook at %llx fired the first time\n",(unsigned long long)e); }
    u64 x[4]={c->x[0],c->x[1],c->x[2],c->x[3]}; g_hooks[k].cb(e,x,g_hooks[k].ctx);
    g_hooks[k].orig(c,e); return; }
  c->pc=e; swr_interp_entry(c,e); }
int chk_hook(uint64_t pc, ChkHookCb cb, void* ctx){
  extern GuestFn* g_disp; extern u64 g_code_lo, g_code_hi;
  if(!cb || !g_disp || pc<g_code_lo || pc>=g_code_hi || (pc&3)) return CHK_ERR_ARGS;
  GuestFn* slot=&g_disp[(pc-g_code_lo)/4]; GuestFn orig=*slot;
  if(!orig || orig==chk_hook_wrap) return CHK_ERR_ARGS;
  int n=g_nhooks; if(n>=8) return CHK_ERR_STATE;
  g_hooks[n].pc=pc; g_hooks[n].orig=orig; g_hooks[n].cb=cb; g_hooks[n].ctx=ctx; g_hooks[n].fired=0;
  __atomic_store_n(&g_nhooks,n+1,__ATOMIC_RELEASE); __atomic_store_n(slot,chk_hook_wrap,__ATOMIC_RELEASE);
  LOG("companion: hook at %llx installed\n",(unsigned long long)pc); return CHK_OK; }
void chk_ui_sound(const char* name, int play){ extern void audio_ui_sound(const char*,int); if(g_chk_frame) audio_ui_sound(name,play); }   /* audio.c */
void chk_audio_allow(uint32_t ms){ if(ms>2000) ms=2000; __atomic_store_n(&g_audio_allow_until,plat_ns()+(u64)ms*1000000ull,__ATOMIC_RELEASE); }
int companion_audio_allowed(void){ return g_chk_frame && plat_ns()<__atomic_load_n(&g_audio_allow_until,__ATOMIC_ACQUIRE); }            /* main.c, audio.c */
/* dread_ui/ov.cpp, the GPU thread at each present (companion_overlay.h) */
enum companion_overlay companion_overlay_on(void){
  return g_overlay? COMPANION_OVERLAY_HOLD : __atomic_load_n(&g_ovl_has_note,__ATOMIC_ACQUIRE)? COMPANION_OVERLAY_NOTE : COMPANION_OVERLAY_NONE; }

/* backend_x11.c video_poll, the input thread, every controller poll: phys and the sticks as the player holds them;
   b and g* what the game gets. No module: returns at once */
void companion_input(u64 phys, i32 lx, i32 ly, i32 rx, i32 ry, u64* b, i32* glx, i32* gly, i32* grx, i32* gry){
  if(!g_chk_frame) return;
  if(g_chk_input){ struct chk_input in; in.struct_size=sizeof in; in.held=(uint32_t)(g_hold_req || g_held); in.time_ns=plat_ns();
    in.buttons=phys&0xFFFFull; in.lx=lx; in.ly=ly; in.rx=rx; in.ry=ry;
    in.game_buttons=*b; in.game_lx=*glx; in.game_ly=*gly; in.game_rx=*grx; in.game_ry=*gry;
    g_chk_input(&in);
    *b=in.game_buttons; *glx=in.game_lx; *gly=in.game_ly; *grx=in.game_rx; *gry=in.game_ry; }
  if(g_held){ *b=0; *glx=*gly=*grx=*gry=0; }
  __atomic_add_fetch(&g_input_polls,1,__ATOMIC_RELEASE); }   /* the frame before the hold (the overlay frame) still gets the player's input */

/* chk_frame with the game calls allowed: the scratch area starts 512 bytes under the thread's stack pointer */
static void frame_call(struct chk_frame_info* i){
  KThread* t=kthread_cur();
  g_scratch_top=(t->cpu.x[31]-512)&~15ull; g_scratch_used=0; g_in_frame=1;
  g_chk_frame(i);
  g_in_frame=0; }

/* The hold, on the main thread at frame end. The frame after the request is presented with the overlay, then the
   thread waits here: chk_frame keeps running (paused = 1) about every 16.7 ms, so reads still get answers. */
static void companion_hold(struct chk_frame_info* i){
  extern void guest_clock_hold(int); extern volatile int g_quit;
  u64 t0=plat_ns(); guest_clock_hold(1); __atomic_store_n(&g_held,1,__ATOMIC_RELEASE);
  LOG("companion: game held at frame %llu\n",(unsigned long long)i->frame);
  u64 next=t0; u32 rev=__atomic_load_n(&g_ovl_rev,__ATOMIC_ACQUIRE);
  while(__atomic_load_n(&g_hold_req,__ATOMIC_ACQUIRE) && !g_quit){
    /* the overlay's look changed during the hold (a pairing code shown or cleared): the held frame again,
       with it (main.c vi_represent; nothing else presents while held) */
    { u32 r=__atomic_load_n(&g_ovl_rev,__ATOMIC_ACQUIRE); if(r!=rev){ rev=r; extern void vi_represent(void); vi_represent(); } }
    next+=16666667ull; u64 now=plat_ns();
    while(now<next && __atomic_load_n(&g_hold_req,__ATOMIC_ACQUIRE) && !g_quit){ u64 d=next-now; plat_sleep_ns((i64)(d>2000000ull? 2000000ull : d)); now=plat_ns(); }
    if(now-next>100000000ull) next=now;
    if(!__atomic_load_n(&g_hold_req,__ATOMIC_ACQUIRE)) break;
    i->paused=1; i->time_ns=plat_ns(); i->presents_since_last=0; frame_call(i); }
  /* the release: the game's controller state is the player's again (two polls: video_poll, then hid_update writes it)
     before the main thread runs on, or the first frame would read the neutral state of the hold and Samus would stop */
  __atomic_store_n(&g_held,0,__ATOMIC_RELEASE);
  { u32 p0=__atomic_load_n(&g_input_polls,__ATOMIC_ACQUIRE); u64 w0=plat_ns();
    while(__atomic_load_n(&g_input_polls,__ATOMIC_ACQUIRE)-p0<2 && plat_ns()-w0<50000000ull) plat_sleep_ns(1000000); }
  g_overlay=0; guest_clock_hold(0);
  LOG("companion: game released at frame %llu after %.3f s (guest clock on at %llu ns)\n",(unsigned long long)i->frame,(plat_ns()-t0)/1e9,(unsigned long long)plat_ns()); }

/* main.c, vi_show_buffer, after the pacing wait: once per present, on the presenting thread */
void companion_frame(void){
  if(!g_chk_frame) return;
  KThread* t=kthread_cur(); if(!t || !t->is_main) return;
  u64 fr=(u64)(unsigned)g_frames;
  struct chk_frame_info i; i.struct_size=sizeof i; i.paused=0; i.frame=fr; i.time_ns=plat_ns();
  i.presents_since_last= g_chk_last_frame==(u64)-1? 0 : fr-g_chk_last_frame;
  g_chk_last_frame=fr;
  /* SWR_COMPANION_STATS=1: the time of each chk_frame call, logged as median and max per 1,000 calls */
  static int stats=-1; if(stats<0) stats= getenv("SWR_COMPANION_STATS")!=NULL;
  if(!stats) frame_call(&i);
  else { static u32 ns[1000]; static int n;
    u64 t0=plat_ns(); frame_call(&i); u64 d=plat_ns()-t0; ns[n++]= d>0xFFFFFFFFull? 0xFFFFFFFFu : (u32)d;
    if(n==1000){ n=0; u32 v[1000]; memcpy(v,ns,sizeof v);
      for(int a=1;a<1000;a++){ u32 x=v[a]; int b=a; while(b && v[b-1]>x){ v[b]=v[b-1]; b--; } v[b]=x; }
      LOG("companion: chk_frame over 1000 frames (to frame %llu): median %.1f us, max %.1f us\n",(unsigned long long)fr,(v[499]+v[500])/2e3,v[999]/1e3); } }
  /* the hold: the request's next frame is presented with the overlay; the frame after that one holds */
  if(__atomic_load_n(&g_hold_req,__ATOMIC_ACQUIRE)){ if(!g_overlay){ g_overlay=1; return; } companion_hold(&i); }
  else g_overlay=0; }
