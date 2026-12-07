/* chk_socket without the game (draft 2): stands in for an ABI 3 runtime over a small fake guest, loads the module, and
   checks the triggers, the pages, the HUD hide and restore, markers and options through the module's own socket.
   Build and run (companion/test/run.sh does both):
     cc -O2 -Wall -rdynamic chk_socket_test.c -ldl -lpthread -o chk_socket_test
     ./chk_socket_test <folder holding chk_socket.so>      (XDG_RUNTIME_DIR unset: the socket goes in that folder)
   The fake guest has Metroid Dread 2.1.0's layout only where the module reads or writes. */
#define _GNU_SOURCE 1
#include "../../runtime/companion.h"
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAIN 0x8005000ull
static struct chk_module_base mods[1] = {{"main", MAIN, 0x80000000ull, {0x64, 0x67, 0x61, 0xF6, 0x43, 0xAF, 0xEB, 0xB3}}};
static struct chk_runtime_info ri = {sizeof ri, 3, "SwitchRecomp", "test", "Metroid Dread", 0x010093801237C000ull, {0x64}, 0, 1ull << 37, 1, mods};
const struct chk_runtime_info *chk_runtime_info(void) { return &ri; }

/* ---------------------------------------------------------------- the fake guest: regions of bytes */
typedef struct { uint64_t a, n; uint8_t *p; } Region;
static Region R[64]; static int NR; static int read_fail;
static pthread_mutex_t mem_lk = PTHREAD_MUTEX_INITIALIZER;
static uint8_t *region(uint64_t a, uint64_t n) { R[NR].a = a; R[NR].n = n; R[NR].p = calloc(1, n); return R[NR++].p; }
static uint8_t *at(uint64_t a, uint64_t n) { for (int i = 0; i < NR; i++) if (a >= R[i].a && a + n <= R[i].a + R[i].n) return R[i].p + (a - R[i].a); return NULL; }
static void put64(uint64_t a, uint64_t v) { memcpy(at(a, 8), &v, 8); }
static void put32(uint64_t a, uint32_t v) { memcpy(at(a, 4), &v, 4); }
static void put8(uint64_t a, uint8_t v) { *at(a, 1) = v; }
static uint8_t get8(uint64_t a) { return *at(a, 1); }
int chk_guest_read(uint64_t a, void *b, size_t n) {
  pthread_mutex_lock(&mem_lk); uint8_t *p = read_fail ? NULL : at(a, n); if (p) memcpy(b, p, n); pthread_mutex_unlock(&mem_lk);
  return p ? CHK_OK : CHK_ERR_UNMAPPED; }
static int writes;
int chk_guest_write(uint64_t a, const void *b, size_t n) {
  pthread_mutex_lock(&mem_lk); uint8_t *p = at(a, n); if (p) { memcpy(p, b, n); writes++; } pthread_mutex_unlock(&mem_lk);
  return p ? CHK_OK : CHK_ERR_UNMAPPED; }
static int in_frame; static uint64_t scratch_used;
#define SCR 0x9000000ull
uint64_t chk_guest_scratch(size_t n) { if (!in_frame) return 0; n = (n + 15) & ~(size_t)15; if (scratch_used + n > 16384) return 0; scratch_used += n; return SCR + 16384 - scratch_used; }

/* addresses (main + offset, as the module has them) */
#define GAME 0x20000ull
#define MM 0x1000000ull
#define MM2 0x3000000ull
#define INPUT 0x40000ull
#define GAMMAG 0x50000ull
#define PROFILE 0x60000ull
#define STRTAB 0x70000ull
#define HUD 0xB0000ull
static uint32_t reasons(uint64_t m) { uint32_t n; memcpy(&n, at(m + 0xD63D98, 4), 4); return n; }
static uint32_t ids[16], nids, next_id = 1; static int saves, bbsets; static char last_key[32];
static uint64_t mm_now = MM; static int reason_in[2], minimap_calls;
static char last_sound[96]; static int sounds, audio_window;
void chk_audio_allow(uint32_t ms) { audio_window = (int)ms; }
static char last_ui[64]; static int ui_plays, ui_loads;
static int rb_calls, rb_rc; static float rb_lo, rb_hi; static uint32_t rb_on, rb_gap, rb_n;
static void (*hk_cb[2])(uint64_t, const uint64_t *, void *); static void *hk_ctx[2]; static uint64_t hk_pc[2]; static int nhk;
int chk_hook(uint64_t pc, void (*cb)(uint64_t, const uint64_t *, void *), void *ctx) { if (nhk >= 2) return CHK_ERR_STATE; hk_pc[nhk] = pc; hk_cb[nhk] = cb; hk_ctx[nhk] = ctx; nhk++; return CHK_OK; }
static void fire(uint64_t off, uint64_t x1) { for (int k = 0; k < nhk; k++) if (hk_pc[k] == MAIN + off) { uint64_t x[4] = {0xB0000, x1, 0, 0}; hk_cb[k](hk_pc[k], x, hk_ctx[k]); } }
int chk_rumble(float lo, float hi, uint32_t on, uint32_t gap, uint32_t n) { rb_calls++; rb_lo = lo; rb_hi = hi; rb_on = on; rb_gap = gap; rb_n = n; return rb_rc; }
void chk_ui_sound(const char *name, int play) { if (play) { ui_plays++; snprintf(last_ui, sizeof last_ui, "%s", name); } else ui_loads++; }
static uint64_t cstr_of(const char *s) { uint64_t h = 0xA0000; for (; *s; s++) h = h * 31 + (uint8_t)*s; return 0x100000000ull + (h & 0xFFFFF0); }
static char strs[16][32]; static int nstrs;
int chk_guest_call(struct chk_call *c) {
  if (!in_frame) return CHK_ERR_STATE;
  uint64_t off = c->fn - MAIN; c->ret_x0 = 0;
  if (off == 0x3D4) {   /* CStrId(out, str, 1) */
    char s[32] = ""; chk_guest_read(c->x[1], s, 31); uint64_t v = cstr_of(s); chk_guest_write(c->x[0], &v, 8);
    if (nstrs < 16) snprintf(strs[nstrs++], 32, "%s", s); }
  else if (off == 0x74E3C) put8(INPUT + 0x2209, (uint8_t)(c->x[1] & 1));
  else if (off == 0xE04AAC) { float g; uint32_t bits = (uint32_t)c->v[0]; memcpy(&g, &bits, 4); memcpy(at(GAMMAG + 0x24, 4), &g, 4); }
  else if (off == 0x10472E0) c->ret_x0 = 0x7000;
  else if (off == 0xABBC || off == 0xD228) c->ret_x0 = 0x7100;
  else if (off == 0x332C80) { bbsets++; uint64_t k; chk_guest_read(c->x[1], &k, 8); last_key[0] = 0;
    for (int i = 0; i < nstrs; i++) if (cstr_of(strs[i]) == k) memcpy(last_key, strs[i], sizeof last_key); }
  else if (off == 0x1203854) saves++;
  else if (off == 0xEA5584) { if (nids < 16) ids[nids++] = next_id; c->ret_x0 = next_id++;
    put64(mm_now + 0xD643F0 + 8, 0x80000); memcpy(at(0x80000, 64), ids, 64); put32(mm_now + 0xD64400, nids); }
  else if (off == 0xEA5A48) { for (uint32_t i = 0; i < nids; i++) if (ids[i] == c->x[1]) { memmove(ids + i, ids + i + 1, (nids - i - 1) * 4); nids--; break; }
    memcpy(at(0x80000, 64), ids, 64); put32(mm_now + 0xD64400, nids); }
  else if (off == 0xE8F9A0) {   /* the minimap's disable reasons: a count at M+0xD63D90+8, one reason here */
    uint32_t n; memcpy(&n, at(c->x[0] + 0xD63D98, 4), 4); uint64_t r; chk_guest_read(c->x[2], &r, 8);
    if (!(c->x[1] & 1) && !reason_in[c->x[0] == MM2]) { n++; reason_in[c->x[0] == MM2] = 1; }
    else if ((c->x[1] & 1) && reason_in[c->x[0] == MM2]) { n--; reason_in[c->x[0] == MM2] = 0; }
    memcpy(at(c->x[0] + 0xD63D98, 4), &n, 4); minimap_calls++; }
  else if (off == 0x7E6E4 || off == 0x7ED40 || off == 0x7ECD4 || off == 0x1F074) {}
  else if (off == 0x7E77C) { chk_guest_read(c->x[1], last_sound, 95); }
  else if (off == 0x1024E28) { sounds++; if (!audio_window) return CHK_ERR_ARGS; }
  else return CHK_ERR_ARGS;
  return CHK_OK; }
static int ov_dim = -1, ov_w;
int chk_overlay_set(const struct chk_overlay *o) { ov_dim = (int)o->dim; ov_w = (int)o->w; return CHK_OK; }
static int held, menu;
void chk_hold(int on) { held = on; }
int ov_is_open(void) { return menu; }
void logf_(int lvl, const char *f, ...) { (void)lvl; va_list a; va_start(a, f); printf("    log: "); vprintf(f, a); va_end(a); }
__attribute__((weak)) void chk_frame(const struct chk_frame_info *i) { (void)i; }
__attribute__((weak)) int chk_module_load(const struct chk_runtime_info *i) { (void)i; return 0; }

static void mm_make(uint64_t m, const char *scen) {   /* a CMinimapManager with the scenario's name and no markers */
  region(m, 8); put64(m, MAIN + 0x1CA9E48); region(m + 0x110, 8); region(m + 0xD63D90, 16); region(m + 0xD643F0, 24); region(m + 0xD64400, 4);
  uint64_t sid = m + 0x500000; region(sid, 0x18); uint64_t name = m + 0x600000; strcpy((char *)region(name, 32), scen);
  put64(m + 0x110, sid); put64(sid + 0x10, name); }
static void guest_make(void) {
  region(MAIN + 0x1CBA088, 8); region(MAIN + 0x1CBA0F0, 8); region(MAIN + 0x1CBA108, 8); region(MAIN + 0x1CBBF28, 8);
  region(MAIN + 0x1D09D58, 8); region(MAIN + 0x1CBA0D0, 8); region(MAIN + 0x1CBA068, 8);
  region(0x1000, 8); put64(MAIN + 0x1CBA088, 0x1000); put64(0x1000, GAME);
  region(GAME, 0x3000); put64(GAME + 0x2228, MM);
  region(0xA000, 0x20); region(HUD, 0x500); put64(GAME + 0x2240, 0xA000); put64(0xA000 + 0x10, 0xA100); region(0xA100, 0x300);
  put64(0xA100 + 0x2D0, HUD); put64(HUD, MAIN + 0x1CB6050);
  region(0x3000, 8); region(0x4000, 0x60); put64(MAIN + 0x1CBA0F0, 0x3000); put64(0x3000, 0x4000);   /* no cutscene */
  region(0x5000, 8); region(INPUT, 0x2210); put64(MAIN + 0x1CBA108, 0x5000); put64(0x5000, INPUT); put8(INPUT + 0x2209, 1);
  region(GAMMAG, 0x30); put64(MAIN + 0x1D09D58, GAMMAG); float g = 2.2f; memcpy(at(GAMMAG + 0x24, 4), &g, 4);
  region(0x6000, 8); region(PROFILE, 0x300); put64(MAIN + 0x1CBBF28, 0x6000); put64(0x6000, PROFILE); put64(PROFILE + 0x2B0, 0x6800); region(0x6800, 0x100);
  region(0x6100, 8); region(0x6200, 8); put64(MAIN + 0x1CBA0D0, 0x6100); put64(0x6100, 0x6200);
  region(0x6300, 8); region(STRTAB, 0x20); put64(MAIN + 0x1CBA068, 0x6300); put64(0x6300, STRTAB);
  region(SCR, 16384); region(0x80000, 64);
  region(MAIN + 0x1CBA198, 8); region(0x6400, 8); put64(MAIN + 0x1CBA198, 0x6400); put64(0x6400, 0xC0000);   /* the sound manager */
  region(MAIN + 0x1CBCF98, 8); put64(MAIN + 0x1CBCF98, 0xC1000);
  mm_make(MM, "s010_cave"); }

/* ---------------------------------------------------------------- driving the module */
static void (*in_fn)(struct chk_input *); static void (*frame_fn)(const struct chk_frame_info *);
static uint64_t t = 1000000000ull, frameno = 100;
static void frame(void) { struct chk_frame_info f = {sizeof f, (uint32_t)held, frameno++, t, 1}; in_frame = 1; scratch_used = 0; frame_fn(&f); in_frame = 0; }
static uint64_t pad(uint64_t b, int ms) {   /* hold b for ms, a poll and a frame every 16 ms: what the game got last */
  uint64_t g = 0;
  for (int k = 0; k < ms; k += 16) { struct chk_input in = {sizeof in, (uint32_t)held, t, b, 0, 0, 0, 0, b, 0, 0, 0, 0};
    in_fn(&in); g = held ? 0 : in.game_buttons; t += 16000000ull; frame(); }
  return g; }
static void frames(int n) { for (int i = 0; i < n; i++) { usleep(2000); frame(); } }

/* a client */
static int cl_connect(const char *path) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0); struct sockaddr_un a = {0}; a.sun_family = AF_UNIX; snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
  if (connect(fd, (struct sockaddr *)&a, sizeof a)) { perror("connect"); exit(2); }
  struct timeval tv = {0, 200000}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); return fd; }
static void cl_send(int fd, const char *json) { uint32_t L = (uint32_t)strlen(json); (void)!write(fd, &L, 4); (void)!write(fd, json, L); }
static char msg[65536];
static int cl_recv(int fd) {   /* one message into msg, 0 on time-out (frames run meanwhile) */
  uint32_t L; size_t got = 0;
  for (int tries = 0; got < 4 && tries < 10; tries++) { ssize_t r = recv(fd, (char *)&L + got, 4 - got, 0); if (r > 0) got += (size_t)r; else frames(1); }
  if (got < 4 || L >= sizeof msg) return 0;
  got = 0; while (got < L) { ssize_t r = recv(fd, msg + got, L - got, 0); if (r <= 0) return 0; got += (size_t)r; }
  msg[L] = 0; return 1; }
static int cl_until(int fd, const char *needle) {   /* messages until one holds needle */
  for (int k = 0; k < 12; k++) { if (!cl_recv(fd)) { frames(2); continue; } if (strstr(msg, needle)) return 1; }
  return 0; }

static int fails;
#define CHECK(c, what) do { int ok_ = (c); printf("  %s: %s\n", ok_ ? "PASS" : "FAIL", what); fails += !ok_; } while (0)
static void at_exit_check(void) {   /* registered before the module's own handler, so it runs after it */
  int ok = get8(HUD + 0x236) == 0;
  printf("X1 exit with a client connected\n  %s: the HUD byte is restored at exit (no game call outside a frame)\n", ok ? "PASS" : "FAIL");
  if (!ok) _exit(1); }

int main(int argc, char **argv) {
  if (argc < 2) return 2;
  setvbuf(stdout, NULL, _IONBF, 0);
  guest_make();
  char so[4096], sock[4200]; snprintf(so, sizeof so, "%s/chk_socket.so", argv[1]); snprintf(sock, sizeof sock, "%s/010093801237C000.sock", argv[1]);
  unsetenv("XDG_RUNTIME_DIR");
  atexit(at_exit_check);
  void *h = dlopen(so, RTLD_NOW | RTLD_LOCAL); if (!h) { puts(dlerror()); return 2; }
  int (*ld)(const struct chk_runtime_info *) = (int (*)(const struct chk_runtime_info *))dlsym(h, "chk_module_load");
  in_fn = (void (*)(struct chk_input *))dlsym(h, "chk_input"); frame_fn = (void (*)(const struct chk_frame_info *))dlsym(h, "chk_frame");
  if (!ld || !in_fn || !frame_fn || ld(&ri)) return 3;
  uint64_t g;
  puts("C0 the config: overlay_dim 60, no image");
  CHECK(ov_dim == 153 && ov_w == 0, "chk_overlay_set got dim 153/255 and no image");

  puts("H0 no client: the HUD is the game's"); frames(3);
  CHECK(get8(HUD + 0x236) == 0 && reasons(MM) == 0 && minimap_calls == 0, "nothing written, no game call");
  puts("H1 a client connects: hello, the options event, the HUD hidden");
  int c = cl_connect(sock);
  CHECK(cl_recv(c) && strstr(msg, "\"hello\"") && strstr(msg, "\"options\",\"markers\",\"hud\",\"ui_sound\",\"haptic\",\"emmi_alert\""), "hello caps has options, markers, hud, ui_sound, haptic, emmi_alert");
  CHECK(nhk == 2 && hk_pc[0] == MAIN + 0x11E7E8C && hk_pc[1] == MAIN + 0x11E7ED8, "the two HUD border handlers hooked");
  CHECK(cl_until(c, "\"name\":\"options\"") && strstr(msg, "\"rumble\":true") && strstr(msg, "\"gamma\":2.20") && strstr(msg, "\"gamma_range\":[1.2,3.2,2.2,0.1]"), "options event: rumble true, gamma 2.20, range");
  frames(2);
  CHECK(get8(HUD + 0x236) == 1 && reasons(MM) == 1, "HUD forced-hidden byte 1, one minimap reason");
  int calls = minimap_calls; frames(5);
  CHECK(minimap_calls == calls, "no further minimap calls while nothing changes");
  puts("H2 a new scene: a new minimap manager is hidden at once; the game shows its HUD again");
  mm_make(MM2, "s020_magma"); put64(GAME + 0x2228, MM2); put8(HUD + 0x236, 0); frames(2);
  CHECK(reasons(MM2) == 1 && get8(HUD + 0x236) == 1, "new manager: our reason; the HUD byte 1 again");
  put64(GAME + 0x2228, MM); frames(2);
  puts("H3 the client disconnects: the game's state back");
  close(c); frames(5);
  CHECK(get8(HUD + 0x236) == 0 && reasons(MM) == 0, "HUD byte 0, our minimap reason removed");
  puts("H4 the game clears the minimap reasons while hidden: added again");
  c = cl_connect(sock); frames(3); { uint32_t z = 0; memcpy(at(MM + 0xD63D98, 4), &z, 4); reason_in[0] = 0; } frames(2);
  CHECK(reasons(MM) == 1, "our reason added again");
  close(c); frames(5);
  CHECK(reasons(MM) == 0 && get8(HUD + 0x236) == 0, "restored");
  puts("H6 an object with another vtable: not touched");
  put64(HUD, MAIN + 0x1CB6058); c = cl_connect(sock); frames(3);
  CHECK(get8(HUD + 0x236) == 0, "HUD left alone (vtable is not the HUD's)");
  close(c); frames(5); put64(HUD, MAIN + 0x1CB6050);
  puts("H5 a HUD byte that is not a flag: not touched");
  put8(HUD + 0x236, 7); c = cl_connect(sock); frames(3);
  CHECK(get8(HUD + 0x236) == 7, "left alone (not a HUD)");
  close(c); frames(5); put8(HUD + 0x236, 0);

  c = cl_connect(sock); while (cl_recv(c)) {}
  puts("T1 + tap: paused on map");
  pad(0x400, 100); g = pad(0, 100); frames(2);
  CHECK(held && cl_until(c, "\"paused\":true") && strstr(msg, "\"page\":\"map\""), "held; paused event page map");
  CHECK(sounds == 0, "no game play call at the pause (its sound system waits while held)");
  CHECK(ui_loads == 12, "the twelve UI sounds preloaded once by the runtime");
  CHECK(ui_plays == 1 && !strcmp(last_ui, "hud_hud_gametomenu_wav"), "the pause-open sound played by the runtime (hud_pressstart's wave)");
  int before = sounds;
  cl_send(c, "{\"type\":\"ui_sound\",\"id\":71,\"name\":\"cursor\"}");
  CHECK(cl_until(c, "\"id\":71") && strstr(msg, "\"ok\":true") && strstr(msg, "\"played\":true") && sounds == before && !strcmp(last_ui, "hud_hud_upndown_wav"), "ui_sound cursor while held: the runtime plays hud_updown's wave, no game call");
  cl_send(c, "{\"type\":\"ui_sound\",\"id\":72,\"name\":\"page\",\"page\":\"log\"}");
  CHECK(cl_until(c, "\"id\":72") && sounds == before && !strcmp(last_ui, "hud_hud_enterw_log_wav") && ui_plays == 3, "page log while held: hud_enterw_log's wave by the runtime");
  pad(0x400, 100); pad(0, 200); CHECK(!held, "resumed by +");
  frames(2); CHECK(!strcmp(last_sound, "audiopreset:system/snd/presets/hud/hud_returntogame") && sounds == before + 1 && audio_window == 300, "only the game's pause-close sound at the release (no burst)");
  CHECK(cl_until(c, "\"paused\":false") && !strstr(msg, "\"page\""), "paused:false has no page");
  puts("T2 - tap: paused on options");
  g = 0; for (int k = 0; k < 150; k += 16) g |= pad(0x800, 16); pad(0, 100); frames(2);
  CHECK(held && !(g & 0x800) && cl_until(c, "\"paused\":true") && strstr(msg, "\"page\":\"options\""), "held; the game never saw -; page options");
  pad(0x800, 100); pad(0, 200); CHECK(!held, "resumed by -");
  puts("T3 - held 1 s: to the game (Dread's options)");
  g = 0; for (int k = 0; k < 1000; k += 16) g |= pad(0x800, 16); pad(0, 200);
  CHECK(!held && (g & 0x800), "no hold; - reaches the game after the tap window");
  puts("T4 - then + (the menu shortcut): both to the game, no hold");
  pad(0x800, 100); g = pad(0xC00, 300); pad(0, 200); CHECK(!held && (g & 0xC00) == 0xC00, "no hold; the game gets - and +");
  puts("T5 + then - : both to the game, no hold");
  pad(0x400, 100); g = pad(0xC00, 300); pad(0, 200); CHECK(!held && (g & 0xC00) == 0xC00, "no hold; the game gets + and -");
  puts("T6 the game's own menu open: - tap goes to the game");
  put8(GAME + 0x231C, 1); g = 0; for (int k = 0; k < 150; k += 16) g |= pad(0x800, 16); pad(0, 200); put8(GAME + 0x231C, 0);
  CHECK(!held && (g & 0x800), "no hold; - reaches the game at once");
  while (cl_recv(c)) {}
  puts("P1 pause request with page samus, then a bad page");
  cl_send(c, "{\"type\":\"pause\",\"id\":11,\"page\":\"samus\"}");
  CHECK(cl_until(c, "\"id\":11") && strstr(msg, "\"page\":\"samus\"") && strstr(msg, "\"paused\":true"), "answer: paused, page samus");
  cl_send(c, "{\"type\":\"resume\",\"id\":12}"); CHECK(cl_until(c, "\"id\":12") && strstr(msg, "\"paused\":false"), "resumed");
  cl_send(c, "{\"type\":\"pause\",\"id\":13,\"page\":\"amiibo\"}"); CHECK(cl_until(c, "\"id\":13") && strstr(msg, "bad_request"), "page amiibo: bad_request");

  puts("M1 markers");
  cl_send(c, "{\"type\":\"place_marker\",\"id\":21,\"area\":\"s020_magma\",\"x\":100,\"y\":200}");
  CHECK(cl_until(c, "\"id\":21") && strstr(msg, "wrong_area") && strstr(msg, "s010_cave"), "another area: wrong_area naming the live one");
  cl_send(c, "{\"type\":\"place_marker\",\"id\":22,\"area\":\"s010_cave\",\"x\":-3600.5,\"y\":-9603,\"color\":2}");
  CHECK(cl_until(c, "\"id\":22") && strstr(msg, "\"ok\":true") && strstr(msg, "\"marker\":1") && strstr(msg, "\"count\":1") && strstr(msg, "\"limit\":6"), "placed: marker 1, count 1, limit 6");
  for (int k = 0; k < 5; k++) { char m[160]; snprintf(m, sizeof m, "{\"type\":\"place_marker\",\"id\":%d,\"area\":\"s010_cave\",\"x\":%d,\"y\":0}", 30 + k, k * 100); cl_send(c, m); }
  int five = 0; for (int k = 0; k < 5; k++) five += cl_until(c, "\"type\":\"place_marker\"") && strstr(msg, "\"ok\":true") != NULL;
  CHECK(five == 5 && nids == 6, "five more placed, one per frame: six");
  cl_send(c, "{\"type\":\"place_marker\",\"id\":40,\"area\":\"s010_cave\",\"x\":0,\"y\":0}");
  CHECK(cl_until(c, "\"id\":40") && strstr(msg, "\"code\":\"limit\""), "a seventh: limit");
  cl_send(c, "{\"type\":\"place_marker\",\"id\":41,\"area\":\"s010_cave\",\"x\":0,\"y\":0,\"color\":5}");
  CHECK(cl_until(c, "\"id\":41") && strstr(msg, "bad_request"), "color 5: bad_request");
  cl_send(c, "{\"type\":\"remove_marker\",\"id\":42,\"marker\":3}");
  CHECK(cl_until(c, "\"id\":42") && strstr(msg, "\"ok\":true") && strstr(msg, "\"count\":5") && nids == 5, "removed marker 3: five left");
  cl_send(c, "{\"type\":\"remove_marker\",\"id\":43,\"marker\":3}");
  CHECK(cl_until(c, "\"id\":43") && strstr(msg, "not_found"), "marker 3 again: not_found");

  puts("S1 ui_sound");
  cl_send(c, "{\"type\":\"ui_sound\",\"id\":61,\"name\":\"cursor\"}");
  CHECK(cl_until(c, "\"id\":61") && strstr(msg, "\"ok\":true") && strstr(msg, "\"played\":true") && !strcmp(last_sound, "audiopreset:system/snd/presets/hud/hud_updown"), "cursor (not held): hud_updown, played");
  cl_send(c, "{\"type\":\"ui_sound\",\"id\":62,\"name\":\"page\",\"page\":\"samus\"}");
  CHECK(cl_until(c, "\"id\":62") && !strcmp(last_sound, "audiopreset:system/snd/presets/hud/hud_enterw_samus"), "page samus: hud_enterw_samus");
  cl_send(c, "{\"type\":\"ui_sound\",\"id\":63,\"name\":\"marker_remove\"}");
  CHECK(cl_until(c, "\"id\":63") && !strcmp(last_sound, "audiopreset:system/snd/presets/hud/hud_marker_erase"), "marker_remove: hud_marker_erase");
  cl_send(c, "{\"type\":\"ui_sound\",\"id\":64,\"name\":\"open\"}");
  CHECK(cl_until(c, "\"id\":64") && strstr(msg, "bad_request"), "open (module-only): bad_request");
  cl_send(c, "{\"type\":\"ui_sound\",\"id\":65,\"name\":\"boom\"}");
  CHECK(cl_until(c, "\"id\":65") && strstr(msg, "bad_request"), "unknown name: bad_request");
  puts("E1 emmi_alert");
  fire(0x11E7E8C, 0); CHECK(cl_until(c, "\"emmi_alert\"") && strstr(msg, "\"alert\":\"search\""), "alert(false): search");
  fire(0x11E7E8C, 1); CHECK(cl_until(c, "\"emmi_alert\"") && strstr(msg, "\"alert\":\"chase\""), "alert(true): chase");
  fire(0x11E7E8C, 1); fire(0x11E7ED8, 0); CHECK(cl_until(c, "\"emmi_alert\"") && strstr(msg, "\"alert\":null"), "default: none (a repeat of chase sends nothing)");
  { int c2 = cl_connect(sock); int got = 0; for (int k = 0; k < 6; k++) if (cl_recv(c2) && strstr(msg, "\"emmi_alert\"") && strstr(msg, "\"alert\":null")) got = 1;
    CHECK(got, "a new client gets the state now"); close(c2); frames(3); }
  puts("R1 haptic");
  cl_send(c, "{\"type\":\"haptic\",\"id\":81,\"kind\":\"lock\"}");
  CHECK(cl_until(c, "\"id\":81") && strstr(msg, "\"played_to\":\"pad\"") && rb_calls == 1 && rb_lo == 0 && fabsf(rb_hi - 0.30f) < 1e-6 && rb_on == 25 && rb_n == 1, "lock: high 0.30, 25 ms, once, to the pad");
  cl_send(c, "{\"type\":\"haptic\",\"id\":82,\"kind\":\"refuse\"}");
  CHECK(cl_until(c, "\"id\":82") && fabsf(rb_lo - 0.55f) < 1e-6 && rb_on == 45 && rb_gap == 55 && rb_n == 2, "refuse: low 0.55, 45 ms twice, 55 ms apart");
  rb_rc = 1; cl_send(c, "{\"type\":\"haptic\",\"id\":83,\"kind\":\"marker\"}");
  CHECK(cl_until(c, "\"id\":83") && strstr(msg, "\"played_to\":\"none\"") && fabsf(rb_lo - 0.40f) < 1e-6 && rb_on == 50, "marker on a pad without motors: played_to none");
  rb_rc = 0; put8(INPUT + 0x2209, 0); int rcalls = rb_calls;
  cl_send(c, "{\"type\":\"haptic\",\"id\":84,\"kind\":\"lock\"}");
  CHECK(cl_until(c, "\"id\":84") && strstr(msg, "\"played_to\":\"off\"") && rb_calls == rcalls, "the game's Rumble option off: played_to off, no pulse");
  put8(INPUT + 0x2209, 1);
  cl_send(c, "{\"type\":\"haptic\",\"id\":85,\"kind\":\"buzz\"}");
  CHECK(cl_until(c, "\"id\":85") && strstr(msg, "bad_request"), "unknown kind: bad_request");
  puts("O1 options");
  cl_send(c, "{\"type\":\"set_option\",\"id\":51,\"name\":\"gamma\",\"value\":2.47}");
  CHECK(cl_until(c, "\"id\":51") && strstr(msg, "\"value\":2.5") && strstr(msg, "\"saved\":true") && !strcmp(last_key, "GammaValue"), "gamma 2.47: applied 2.5, saved as GammaValue");
  CHECK(cl_until(c, "\"name\":\"options\"") && strstr(msg, "\"gamma\":2.50"), "options event: gamma 2.50");
  cl_send(c, "{\"type\":\"set_option\",\"id\":52,\"name\":\"gamma\",\"value\":9}");
  CHECK(cl_until(c, "\"id\":52") && strstr(msg, "\"value\":3.2"), "gamma 9: clamped to 3.2");
  cl_send(c, "{\"type\":\"set_option\",\"id\":53,\"name\":\"rumble\",\"value\":false}");
  CHECK(cl_until(c, "\"id\":53") && strstr(msg, "\"value\":false") && !strcmp(last_key, "RumbleTunable") && get8(INPUT + 0x2209) == 0, "rumble off: applied, saved as RumbleTunable");
  CHECK(cl_until(c, "\"name\":\"options\"") && strstr(msg, "\"rumble\":false"), "options event: rumble false");
  cl_send(c, "{\"type\":\"set_option\",\"id\":54,\"name\":\"rumble\",\"value\":1}");
  CHECK(cl_until(c, "\"id\":54") && strstr(msg, "bad_request"), "rumble 1 (not a bool): bad_request");
  CHECK(saves == 3, "the profile saved once per applied option (3)");
  puts("O2 the game changes gamma itself: an options event");
  { float g2 = 1.5f; memcpy(at(GAMMAG + 0x24, 4), &g2, 4); }
  CHECK(cl_until(c, "\"gamma\":1.50"), "options event: gamma 1.50");
  frames(3);
  CHECK(get8(HUD + 0x236) == 1, "the HUD hidden (a client is connected) before exit");
  printf("%s\n", fails ? "FAILED" : "all passed so far");
  if (fails) _exit(1);
  return 0; }
