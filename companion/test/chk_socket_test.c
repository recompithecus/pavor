/* chk_socket without the game (draft 2): stands in for an ABI 3 runtime over a small fake guest, loads the module, and
   checks the triggers, the pages, the HUD hide and restore, markers and options through the module's own socket.
   Draft 3: TCP on 127.0.0.1 (port CHK_TEST_TCP_PORT, the same as chk_socket.ini's tcp_port), pairing and its lockout,
   auth gating, strided reads (against xxHash's reference values) and the unchanged skip. run.sh shortens the pairing
   times with CHK_PAIR_CODE_MS and CHK_PAIR_LOCK_MS.
   Build and run (companion/test/run.sh does both):
     cc -O2 -Wall -rdynamic chk_socket_test.c -ldl -lpthread -o chk_socket_test
     ./chk_socket_test <folder holding chk_socket.so>      (XDG_RUNTIME_DIR unset: the socket goes in that folder)
   The fake guest has Metroid Dread 2.1.0's layout only where the module reads or writes. */
#define _GNU_SOURCE 1
#include "../../runtime/companion.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <math.h>
#include <netinet/in.h>
#include <sys/stat.h>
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
static int ov_dim = -1, ov_w; static char ov_note[256]; static pthread_mutex_t ov_lk = PTHREAD_MUTEX_INITIALIZER;
int chk_overlay_set(const struct chk_overlay *o) {   /* as an any-screen runtime: it reads note */
  int with_note = o->struct_size >= offsetof(struct chk_overlay, note) + sizeof o->note;
  pthread_mutex_lock(&ov_lk); ov_dim = (int)o->dim; if (o->w) ov_w = (int)o->w;
  if (with_note) snprintf(ov_note, sizeof ov_note, "%s", o->note ? o->note : "");
  pthread_mutex_unlock(&ov_lk);
  return with_note ? CHK_OVERLAY_NOTE : CHK_OK; }
static void note_now(char *out, size_t cap) { pthread_mutex_lock(&ov_lk); snprintf(out, cap, "%s", ov_note); pthread_mutex_unlock(&ov_lk); }
static int gathers;
int chk_guest_gather(uint64_t a, uint32_t elem, uint64_t stride, uint32_t count, void *out) {   /* the whole span mapped, as the runtime */
  if (!out || elem < 1 || elem > 16 || !count || count > CHK_GATHER_MAX_COUNT || stride < elem) return CHK_ERR_ARGS;
  pthread_mutex_lock(&mem_lk); uint8_t *p = at(a, (count - 1) * stride + elem);
  if (p) for (uint32_t k = 0; k < count; k++) memcpy((uint8_t *)out + (size_t)k * elem, p + (size_t)k * stride, elem);
  pthread_mutex_unlock(&mem_lk); gathers++;
  return p ? CHK_OK : CHK_ERR_UNMAPPED; }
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
static char msg[4 << 20];
static int cl_recv(int fd) {   /* one message into msg, 0 on time-out (frames run meanwhile) */
  uint32_t L; size_t got = 0;
  for (int tries = 0; got < 4 && tries < 10; tries++) { ssize_t r = recv(fd, (char *)&L + got, 4 - got, 0); if (r > 0) got += (size_t)r; else frames(1); }
  if (got < 4 || L >= sizeof msg) return 0;
  got = 0; while (got < L) { ssize_t r = recv(fd, msg + got, L - got, 0); if (r <= 0) return 0; got += (size_t)r; }
  msg[L] = 0; return 1; }
static int cl_until(int fd, const char *needle) {   /* messages until one holds needle */
  for (int k = 0; k < 12; k++) { if (!cl_recv(fd)) { frames(2); continue; } if (strstr(msg, needle)) return 1; }
  return 0; }

/* draft 3: TCP clients, the fields of an answer, base64 */
static int tcp_connect(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(fd, (struct sockaddr *)&a, sizeof a)) { perror("tcp connect"); exit(2); }
  struct timeval tv = {0, 200000}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); return fd; }
static int jstr(const char *key, char *out, size_t cap) {   /* "key":"value" in msg */
  char pat[64]; snprintf(pat, sizeof pat, "\"%s\":\"", key); const char *p = strstr(msg, pat); if (!p) { out[0] = 0; return 0; }
  p += strlen(pat); size_t k = 0; while (*p && *p != '"' && k + 1 < cap) out[k++] = *p++; out[k] = 0; return 1; }
static size_t b64dec(const char *in, uint8_t *out, size_t cap) {
  static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"; uint32_t v = 0; int bits = 0; size_t n = 0;
  for (; *in && *in != '"' && *in != '='; in++) { const char *c = strchr(T, *in); if (!c) break; v = v << 6 | (uint32_t)(c - T); bits += 6;
    if (bits >= 8) { bits -= 8; if (n < cap) out[n] = (uint8_t)(v >> bits); n++; } }
  return n; }
static int closed(int fd) {   /* the server closed fd (frames run meanwhile) */
  char t[4096]; for (int k = 0; k < 15; k++) { ssize_t r = recv(fd, t, sizeof t, 0); if (r == 0) return 1; if (r < 0) frames(2); } return 0; }
static int silent(int fd) {   /* nothing arrives for about 0.4 s (frames run meanwhile) */
  uint32_t L; for (int k = 0; k < 2; k++) { if (recv(fd, &L, 4, MSG_PEEK) > 0) return 0; frames(2); } return 1; }
static int code_now(char *code) {   /* the 6 digits of the pairing note, as the player would read them */
  char n[256]; note_now(n, sizeof n); const char *p = strstr(n, "Pairing code  "); if (!p) return 0; p += 14;
  int k = 0; for (; *p && *p != '\n' && k < 6; p++) if (*p >= '0' && *p <= '9') code[k++] = *p; code[k] = 0; return k == 6; }
static void wrong_of(const char *code, char *out) { snprintf(out, 8, "%06ld", (atol(code) + 1) % 1000000); }
static int sha256_hex(const char *s, char *out) {   /* coreutils' sha256sum, the reference */
  char cmd[256]; snprintf(cmd, sizeof cmd, "printf %%s '%s' | sha256sum", s); FILE *p = popen(cmd, "r"); if (!p) return 0;
  int ok = fscanf(p, "%64s", out) == 1; pclose(p); return ok; }

static int fails;
#define CHECK(c, what) do { int ok_ = (c); printf("  %s: %s\n", ok_ ? "PASS" : "FAIL", what); fails += !ok_; } while (0)
static void at_exit_check(void) {   /* registered before the module's own handler, so it runs after it */
  int ok = get8(HUD + 0x236) == 0;
  printf("X1 exit with a client connected\n  %s: the HUD byte is restored at exit (no game call outside a frame)\n", ok ? "PASS" : "FAIL");
  if (!ok) _exit(1); }

/* ---------------------------------------------------------------- draft 3 */
#define GRID 0x40000000ull      /* Dread's minimap grid: 650 x 300 cells, 0x48 apart; the fog byte at +8 is k*7+3 */
#define VEC 0x50000000ull       /* xxHash reference inputs */
#define NCELL 195000u
static char token1[64], tid1[24];
static void any_screen(const char *dir, const char *sock, int c) {
  int port = atoi(getenv("CHK_TEST_TCP_PORT") ? getenv("CHK_TEST_TCP_PORT") : "0"); char code[8], wrong[8], m[512], n[256];
  { uint8_t *g = region(GRID, (uint64_t)NCELL * 72); memset(g, 0xEE, (size_t)NCELL * 72); for (uint32_t k = 0; k < NCELL; k++) g[(size_t)k * 72 + 8] = (uint8_t)(k * 7 + 3);
    uint8_t *v = region(VEC, 4096); memcpy(v, "a.b.c.", 6); memcpy(v + 16, "abcdefgh12345", 13); for (int k = 0; k < 45; k++) v[64 + k] = (uint8_t)k;
    for (int k = 0; k < 48; k++) for (int b = 0; b < 16; b++) v[1024 + k * 32 + b] = (uint8_t)(k * 16 + b); }
  while (cl_recv(c)) {}

  puts("V1 hello, Unix: proto 0, proto_minor 3, no auth, caps tcp pairing strided");
  int u = cl_connect(sock);
  CHECK(cl_recv(u) && strstr(msg, "\"proto\":0,\"proto_minor\":3,\"auth_required\":false") && strstr(msg, "\"emmi_alert\",\"tcp\",\"pairing\",\"strided\"]")
        && strstr(msg, "\"max_strided\":8,\"max_strided_count\":65000,\"max_strided_bytes\":1048576,\"max_strided_span\":16777216,\"max_read_total\":2097152,\"strided_hint_count\":65000}"), "hello: proto 0, proto_minor 3, auth_required false, caps end tcp, pairing, strided; strided limits and strided_hint_count 65000");
  CHECK(cl_until(u, "\"cause\":\"connect\""), "a Unix client gets the connect events at once");

  puts("A1 TCP before auth: hello with auth_required, no events, only auth and pairing");
  int t = tcp_connect(port);
  CHECK(cl_recv(t) && strstr(msg, "\"type\":\"hello\"") && strstr(msg, "\"auth_required\":true") && strstr(msg, "\"tcp\""), "TCP hello: auth_required true");
  CHECK(silent(t), "no events before auth (no paused, options, emmi_alert)");
  cl_send(t, "{\"type\":\"read\",\"id\":301,\"ranges\":[[1073741832,4]]}");
  CHECK(cl_until(t, "\"id\":301") && strstr(msg, "\"code\":\"unauthorized\""), "read: unauthorized");
  cl_send(t, "{\"type\":\"pause\",\"id\":302}");
  CHECK(cl_until(t, "\"id\":302") && strstr(msg, "unauthorized") && !held, "pause: unauthorized, the game not held");
  cl_send(t, "{\"type\":\"pairs\",\"id\":303}");
  CHECK(cl_until(t, "\"id\":303") && strstr(msg, "unauthorized"), "pairs: unauthorized");
  cl_send(t, "{\"type\":\"nonsense\",\"id\":304}");
  CHECK(cl_until(t, "\"id\":304") && strstr(msg, "unauthorized"), "an unknown type: unauthorized (no caps leak)");
  for (int k = 0; k < 4; k++) { snprintf(m, sizeof m, "{\"type\":\"auth\",\"id\":%d,\"token\":\"nope%d\"}", 310 + k, k); cl_send(t, m); cl_until(t, "unauthorized"); }
  CHECK(!closed(t), "four bad tokens: still open");
  cl_send(t, "{\"type\":\"auth\",\"id\":315,\"token\":\"nope5\"}");
  CHECK(cl_until(t, "\"id\":315") && strstr(msg, "unauthorized") && closed(t), "the fifth bad token: unauthorized, then closed");
  close(t);

  puts("P1 pair_begin from TCP before auth: the code in the overlay note");
  t = tcp_connect(port); cl_recv(t);
  cl_send(t, "{\"type\":\"pair_begin\",\"id\":320,\"client\":\"Simon\xe2\x80\x99s phone\"}");
  CHECK(cl_until(t, "\"id\":320") && strstr(msg, "\"ok\":true") && strstr(msg, "\"expires_in\":3"), "pair_begin: ok, expires_in (CHK_PAIR_CODE_MS 3000: 3)");
  note_now(n, sizeof n);
  CHECK(code_now(code) && strstr(n, "\nfor Simons phone"), "the note: 'Pairing code  ddd ddd', then the client's name (printable ASCII only)");
  CHECK(cl_recv(t) == 0 || !strstr(msg, code), "the code is not sent to any client");
  puts("P2 a wrong code, then the right one: a token, the note cleared, the connection in");
  wrong_of(code, wrong); snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":321,\"code\":\"%s\"}", wrong); cl_send(t, m);
  CHECK(cl_until(t, "\"id\":321") && strstr(msg, "\"code\":\"bad_code\"") && strstr(msg, "1 of 5") && strstr(msg, "\"tries_left\":4"), "wrong code: bad_code (1 of 5), tries_left 4");
  snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":322,\"code\":\"%.3s %.3s\",\"client\":\"phone\"}", code, code + 3); cl_send(t, m);
  CHECK(cl_until(t, "\"id\":322") && strstr(msg, "\"ok\":true") && jstr("token", token1, sizeof token1) && jstr("token_id", tid1, sizeof tid1)
        && strlen(token1) == 43 && strspn(token1, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") == 43 && strlen(tid1) == 16, "right code (spaced as shown): token (43 base64url), token_id (16 hex)");
  note_now(n, sizeof n); CHECK(n[0] == 0, "the note cleared");
  CHECK(cl_until(t, "\"cause\":\"connect\""), "now in: the connect events arrive");
  cl_send(t, "{\"type\":\"read\",\"id\":323,\"ranges\":[[1073741832,1]]}");
  CHECK(cl_until(t, "\"id\":323") && strstr(msg, "\"results\":[{\"ok\":true,\"data\":\"Aw==\"}]"), "read over TCP: the grid's first fog byte (3)");
  puts("P3 pairs.json: mode 0600, the token's sha256, never the token");
  { char path[4200], hex[80] = "", buf[4096] = ""; struct stat st; snprintf(path, sizeof path, "%s/pairs.json", dir);
    FILE *f = fopen(path, "r"); size_t got = f ? fread(buf, 1, sizeof buf - 1, f) : 0; if (f) fclose(f); buf[got] = 0;
    CHECK(!stat(path, &st) && (st.st_mode & 0777) == 0600, "pairs.json mode 0600");
    CHECK(sha256_hex(token1, hex) && strstr(buf, hex) && strstr(buf, tid1) && !strstr(buf, token1) && strstr(buf, "\"client\":\"phone\""), "holds sha256(token) (sha256sum's), the token_id and the client; not the token");
    snprintf(path, sizeof path, "%s/pairs.json.tmp", dir); CHECK(access(path, F_OK) != 0, "no temporary file left"); }

  puts("A2 auth with the token on a new TCP connection");
  int t2 = tcp_connect(port); cl_recv(t2);
  snprintf(m, sizeof m, "{\"type\":\"auth\",\"id\":330,\"token\":\"%s\"}", token1); cl_send(t2, m);
  CHECK(cl_until(t2, "\"id\":330") && strstr(msg, "\"ok\":true") && strstr(msg, tid1), "auth: ok, the token_id");
  cl_send(t2, "{\"type\":\"read\",\"id\":331,\"ranges\":[[1073741904,1]],\"strided\":[{\"addr\":1073741832,\"elem\":1,\"count\":3,\"stride\":72}]}");
  CHECK(cl_until(t2, "\"id\":331") && strstr(msg, "\"data\":\"Cg==\"") && strstr(msg, "\"data\":\"AwoR\""), "read with ranges and strided over TCP: cell 1 byte 10, cells 0..2 bytes 3, 10, 17");
  snprintf(m, sizeof m, "{\"type\":\"auth\",\"id\":332,\"token\":\"%s\"}", token1); cl_send(u, m);
  CHECK(cl_until(u, "\"id\":332") && strstr(msg, "\"ok\":true") && strstr(msg, tid1), "auth over Unix checks a token (the bridge's use)");
  puts("U1 pairs and unpair: Unix only; unpair ends the token's sessions");
  cl_send(u, "{\"type\":\"pairs\",\"id\":340}");
  CHECK(cl_until(u, "\"id\":340") && strstr(msg, tid1) && strstr(msg, "\"client\":\"phone\"") && strstr(msg, "\"created\":") && strstr(msg, "\"last_used\":") && !strstr(msg, "sha256"), "pairs: token_id, client, created, last_used; no hash");
  cl_send(t2, "{\"type\":\"pairs\",\"id\":341}");
  CHECK(cl_until(t2, "\"id\":341") && strstr(msg, "unauthorized"), "pairs from an authenticated TCP client: unauthorized");
  snprintf(m, sizeof m, "{\"type\":\"unpair\",\"id\":342,\"token_id\":\"%s\"}", tid1); cl_send(t2, m);
  CHECK(cl_until(t2, "\"id\":342") && strstr(msg, "unauthorized"), "unpair from TCP: unauthorized");
  snprintf(m, sizeof m, "{\"type\":\"unpair\",\"id\":343,\"token_id\":\"%s\"}", tid1); cl_send(u, m);
  CHECK(cl_until(u, "\"id\":343") && strstr(msg, "\"ok\":true"), "unpair from Unix: ok");
  CHECK(closed(t) && closed(t2), "both TCP sessions of that token closed");
  close(t); close(t2);
  cl_send(u, "{\"type\":\"unpair\",\"id\":344,\"token_id\":\"0011223344556677\"}");
  CHECK(cl_until(u, "\"id\":344") && strstr(msg, "not_found"), "unpair of an unknown token_id: not_found");
  t = tcp_connect(port); cl_recv(t); snprintf(m, sizeof m, "{\"type\":\"auth\",\"id\":345,\"token\":\"%s\"}", token1); cl_send(t, m);
  CHECK(cl_until(t, "\"id\":345") && strstr(msg, "unauthorized"), "the revoked token: unauthorized");
  close(t);

  puts("L1 lockout: five wrong codes void the code and lock pairing");
  cl_send(u, "{\"type\":\"pair_begin\",\"id\":350,\"client\":\"tablet\"}"); cl_until(u, "\"id\":350"); code_now(code); wrong_of(code, wrong);
  t = tcp_connect(port); cl_recv(t); int bad = 0;
  for (int k = 0; k < 4; k++) { snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":%d,\"code\":\"%s\"}", 351 + k, wrong); cl_send(k & 1 ? t : u, m); bad += cl_until(k & 1 ? t : u, "bad_code"); }
  cl_send(u, "{\"type\":\"pair_begin\",\"id\":355}"); cl_until(u, "\"id\":355"); code_now(code); wrong_of(code, wrong);
  snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":356,\"code\":\"%s\"}", wrong); cl_send(t, m);
  CHECK(bad == 4 && cl_until(t, "\"id\":356") && strstr(msg, "bad_code") && strstr(msg, "pairing is locked for 2 s") && strstr(msg, "\"tries_left\":0,\"retry_in\":2}"), "four wrong (Unix and TCP), a new pair_begin does not reset the count, the fifth: bad_code, locked, tries_left 0, retry_in 2");
  note_now(n, sizeof n); CHECK(n[0] == 0, "the note cleared (the code is void)");
  snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":357,\"code\":\"%s\"}", code); cl_send(u, m);
  CHECK(cl_until(u, "\"id\":357") && strstr(msg, "\"code\":\"locked\"") && strstr(msg, "\"retry_in\":2}"), "the old right code now: locked, retry_in 2");
  cl_send(t, "{\"type\":\"pair_begin\",\"id\":358}");
  CHECK(cl_until(t, "\"id\":358") && strstr(msg, "\"code\":\"locked\"") && strstr(msg, "\"retry_in\":"), "pair_begin while locked: locked, retry_in");
  usleep(1700000);   /* CHK_PAIR_LOCK_MS 1500 */
  cl_send(t, "{\"type\":\"pair_begin\",\"id\":359,\"client\":\"tablet\"}");
  CHECK(cl_until(t, "\"id\":359") && strstr(msg, "\"ok\":true") && code_now(code), "after the lock: pair_begin works again");
  snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":360,\"code\":\"%s\"}", code); cl_send(u, m);
  CHECK(cl_until(u, "\"id\":360") && strstr(msg, "\"ok\":true") && strstr(msg, "\"token\":"), "pair over Unix (the bridge for a phone): a token");
  CHECK(silent(t), "the TCP client that asked stays outside (the token went to the Unix client)");
  close(t);
  puts("E1 a code expires after its time");
  cl_send(u, "{\"type\":\"pair_begin\",\"id\":370}"); cl_until(u, "\"id\":370"); code_now(code);
  usleep(3300000); frames(2); note_now(n, sizeof n);
  CHECK(n[0] == 0, "the note cleared at the end of its time");
  snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":371,\"code\":\"%s\"}", code); cl_send(u, m);
  CHECK(cl_until(u, "\"id\":371") && strstr(msg, "\"code\":\"expired\""), "its code: expired");
  puts("B1 bad pairing requests");
  cl_send(u, "{\"type\":\"pair\",\"id\":380,\"code\":\"12a456\"}"); CHECK(cl_until(u, "\"id\":380") && strstr(msg, "bad_request"), "pair with a code that is not 6 digits: bad_request");
  cl_send(u, "{\"type\":\"auth\",\"id\":381}"); CHECK(cl_until(u, "\"id\":381") && strstr(msg, "bad_request"), "auth without token: bad_request");
  cl_send(u, "{\"type\":\"pair_begin\"}"); CHECK(cl_until(u, "bad_request"), "pair_begin without id: bad_request");
  puts("N1 pair_begin's note: the code's second line");
  cl_send(u, "{\"type\":\"pair_begin\",\"id\":385,\"note\":\"cert 0123456789abcdef0123456789abcdef01234\"}");
  CHECK(cl_until(u, "\"id\":385") && strstr(msg, "bad_request"), "a note of 41 characters: bad_request");
  cl_send(u, "{\"type\":\"pair_begin\",\"id\":386,\"note\":\"cert caf\xc3\xa9\"}");
  CHECK(cl_until(u, "\"id\":386") && strstr(msg, "bad_request"), "a note that is not ASCII: bad_request");
  cl_send(u, "{\"type\":\"pair_begin\",\"id\":387,\"client\":\"phone\",\"note\":\"cert 0123456789abcdef\"}");
  note_now(n, sizeof n);
  CHECK(cl_until(u, "\"id\":387") && strstr(msg, "\"ok\":true") && (note_now(n, sizeof n), code_now(code)) && !strcmp(strchr(n, '\n') ? strchr(n, '\n') : "", "\ncert 0123456789abcdef"),
        "note 'cert 0123456789abcdef': the second line, in place of the client's name");
  puts("W1 a TCP client without auth or pair is closed after 10 s; an authenticated one stays");
  int tw = tcp_connect(port); cl_recv(tw); int ta = tcp_connect(port); cl_recv(ta);
  snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":388,\"code\":\"%s\"}", code); cl_send(ta, m);
  CHECK(cl_until(ta, "\"id\":388") && strstr(msg, "\"ok\":true"), "the other paired over TCP (in)");
  usleep(9000000); CHECK(silent(tw), "after 9 s: still open, nothing sent");
  usleep(1200000);
  CHECK(cl_until(tw, "within 10 s") && strstr(msg, "\"code\":\"unauthorized\"") && closed(tw), "after 10 s: error unauthorized, then closed");
  cl_send(ta, "{\"type\":\"read\",\"id\":389,\"ranges\":[[1073741832,1]]}");
  CHECK(cl_until(ta, "\"id\":389") && strstr(msg, "\"ok\":true"), "the authenticated TCP client still reads");
  close(tw); close(ta);
  puts("P4 a second pair_begin replaces the code: the old one is a bad_code, the new one pairs");
  { char old[8] = "", fresh[8] = "";
    do { cl_send(u, "{\"type\":\"pair_begin\",\"id\":390,\"client\":\"first\"}"); cl_until(u, "\"id\":390"); code_now(old);
         cl_send(u, "{\"type\":\"pair_begin\",\"id\":391,\"client\":\"second\"}"); cl_until(u, "\"id\":391"); code_now(fresh); } while (!strcmp(old, fresh));
    note_now(n, sizeof n); CHECK(strstr(n, "\nfor second") != NULL, "the note shows the second request's code and name");
    snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":392,\"code\":\"%s\"}", old); cl_send(u, m);
    CHECK(cl_until(u, "\"id\":392") && strstr(msg, "\"code\":\"bad_code\"") && strstr(msg, "\"tries_left\":4"), "the replaced code: bad_code, tries_left 4");
    snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":393,\"code\":\"%s\"}", fresh); cl_send(u, m);
    CHECK(cl_until(u, "\"id\":393") && strstr(msg, "\"ok\":true") && strstr(msg, "\"token\":"), "the new code: a token"); }
  puts("P5 at most 32 paired devices (MAX_PAIRS): the 33rd pair answers limit");
  { int paired = 0, listed = 0;
    cl_send(u, "{\"type\":\"pairs\",\"id\":394}"); cl_until(u, "\"id\":394"); for (const char *q = msg; (q = strstr(q, "\"token_id\"")); q++) listed++;
    for (int k = listed; k < 32; k++) {
      snprintf(m, sizeof m, "{\"type\":\"pair_begin\",\"id\":%d,\"client\":\"device %d\"}", 500 + 2 * k, k); cl_send(u, m); snprintf(n, sizeof n, "\"id\":%d", 500 + 2 * k); cl_until(u, n); code_now(code);
      snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":%d,\"code\":\"%s\"}", 501 + 2 * k, code); cl_send(u, m); snprintf(n, sizeof n, "\"id\":%d", 501 + 2 * k);
      paired += cl_until(u, n) && strstr(msg, "\"ok\":true") != NULL; }
    cl_send(u, "{\"type\":\"pairs\",\"id\":395}"); cl_until(u, "\"id\":395"); int now = 0; for (const char *q = msg; (q = strstr(q, "\"token_id\"")); q++) now++;
    CHECK(listed + paired == 32 && now == 32, "pairs up to 32: all ok, pairs lists 32");
    cl_send(u, "{\"type\":\"pair_begin\",\"id\":396,\"client\":\"one too many\"}"); cl_until(u, "\"id\":396"); code_now(code);
    snprintf(m, sizeof m, "{\"type\":\"pair\",\"id\":397,\"code\":\"%s\"}", code); cl_send(u, m);
    CHECK(cl_until(u, "\"id\":397") && strstr(msg, "\"code\":\"limit\"") && strstr(msg, "32 devices are paired"), "the 33rd, with the right code: limit (32 devices are paired)");
    cl_send(u, "{\"type\":\"pairs\",\"id\":398}"); cl_until(u, "\"id\":398"); now = 0; for (const char *q = msg; (q = strstr(q, "\"token_id\"")); q++) now++;
    CHECK(now == 32, "still 32 paired"); }

  puts("S1 strided: Dread's fog bytes, 195,000 cells 72 apart in 3 entries of 65,000 (max_strided_count), against xxHash's reference");
  static uint8_t want[NCELL], got[NCELL + 16]; char hash[24]; for (uint32_t k = 0; k < NCELL; k++) want[k] = (uint8_t)(k * 7 + 3);
  static const char *const H0[3] = {"f1e993a830355eca", "c8ea3c8daf5bde2d", "23d9b9f72f8b4ef3"};   /* python-xxhash of each third */
  static char rq[1024];
  /* a read of the three thirds; ifc[k]: its if_changed, or NULL */
  #define THIRDS(idv, i0, i1, i2) do { const char *ifc_[3] = {i0, i1, i2}; int o_ = snprintf(rq, sizeof rq, "{\"type\":\"read\",\"id\":%d,\"strided\":[", idv); \
    for (int k_ = 0; k_ < 3; k_++) o_ += snprintf(rq + o_, sizeof rq - o_, "%s{\"addr\":%llu,\"elem\":1,\"count\":65000,\"stride\":72%s%s%s}", k_ ? "," : "", \
      (unsigned long long)(GRID + 8 + (uint64_t)k_ * 65000 * 72), ifc_[k_] ? ",\"if_changed\":\"" : "", ifc_[k_] ? ifc_[k_] : "", ifc_[k_] ? "\"" : ""); \
    snprintf(rq + o_, sizeof rq - o_, "]}"); cl_send(u, rq); } while (0)
  int g0 = gathers; THIRDS(400, NULL, NULL, NULL);
  snprintf(m, sizeof m, "\"results\":[],\"strided\":[{\"ok\":true,\"hash\":\"%s\",\"data\":\"", H0[0]);
  CHECK(cl_until(u, "\"id\":400") && strstr(msg, m) && strstr(msg, H0[1]) && strstr(msg, H0[2]) && gathers == g0 + 3, "no ranges, three entries: ok, each third's hash (python-xxhash), three gathers");
  { size_t len = 0; const char *d = msg; for (int k = 0; k < 3 && (d = strstr(d, "\"data\":\"")); k++) { len += b64dec(d + 8, got + len, sizeof got - len); d += 8; }
    CHECK(len == NCELL && !memcmp(got, want, NCELL), "the data: every cell's fog byte, in order"); }
  puts("S2 unchanged skip");
  THIRDS(401, H0[0], H0[1], H0[2]);
  CHECK(cl_until(u, "\"id\":401") && strstr(msg, "{\"ok\":true,\"hash\":\"f1e993a830355eca\",\"unchanged\":true},{\"ok\":true,\"hash\":\"c8ea3c8daf5bde2d\",\"unchanged\":true},{\"ok\":true,\"hash\":\"23d9b9f72f8b4ef3\",\"unchanged\":true}") && !strstr(msg, "\"data\""), "if_changed = the hashes: unchanged, no data");
  pthread_mutex_lock(&mem_lk); at(GRID + 1234 * 72 + 8, 1)[0] ^= 0x40; pthread_mutex_unlock(&mem_lk);
  THIRDS(402, "F1E993A830355ECA", H0[1], H0[2]);
  CHECK(cl_until(u, "\"id\":402") && jstr("hash", hash, sizeof hash) && !strcmp(hash, "ef9c146d5f883571") && strstr(msg, "\"data\"") && strstr(msg, "\"hash\":\"c8ea3c8daf5bde2d\",\"unchanged\":true"),
        "one cell of the first third changed: its data again, hash ef9c146d5f883571 (python-xxhash); the others unchanged; upper-case if_changed accepted");
  { const char *d = strstr(msg, "\"data\":\""); size_t len = d ? b64dec(d + 8, got, sizeof got) : 0; want[1234] ^= 0x40;
    CHECK(len == 65000 && !memcmp(got, want, 65000), "the data has the change"); }
  THIRDS(403, "ef9c146d5f883571", H0[0], NULL);
  CHECK(cl_until(u, "\"id\":403") && strstr(msg, "\"strided\":[{\"ok\":true,\"hash\":\"ef9c146d5f883571\",\"unchanged\":true},{\"ok\":true,\"hash\":\"c8ea3c8daf5bde2d\",\"data\":"), "each entry judged on its own if_changed (an old hash: data)");
  cl_send(u, "{\"type\":\"read\",\"id\":404,\"strided\":[{\"addr\":1073741832,\"elem\":1,\"count\":195000,\"stride\":72}]}");
  CHECK(cl_until(u, "\"id\":404") && strstr(msg, "too_large") && strstr(msg, "max_strided_count (65000)"), "the whole grid in one entry: too_large (count over max_strided_count 65000)");
  puts("S3 the hash's other paths (reference values from python-xxhash) and wider elements");
  cl_send(u, "{\"type\":\"read\",\"id\":410,\"strided\":[{\"addr\":1342177280,\"elem\":1,\"count\":3,\"stride\":2},{\"addr\":1342177296,\"elem\":1,\"count\":13,\"stride\":1},{\"addr\":1342177344,\"elem\":1,\"count\":45,\"stride\":1},{\"addr\":1342178304,\"elem\":16,\"count\":48,\"stride\":32}]}");
  CHECK(cl_until(u, "\"id\":410") && strstr(msg, "\"hash\":\"44bc2cf5ad770999\",\"data\":\"YWJj\"") && strstr(msg, "\"hash\":\"09654208655d546e\"") && strstr(msg, "\"hash\":\"10fdd84d6409abdf\"") && strstr(msg, "\"hash\":\"8e03c838c596036f\""),
        "'abc' gathered 2 apart, 13 bytes, 45 bytes, 48 elements of 16 bytes 32 apart: 44bc2cf5ad770999, 09654208655d546e, 10fdd84d6409abdf, 8e03c838c596036f");
  cl_send(u, "{\"type\":\"read\",\"id\":411,\"strided\":[{\"addr\":1073741824,\"elem\":16,\"count\":2,\"stride\":72}]}");
  { char d64[64]; CHECK(cl_until(u, "\"id\":411") && jstr("data", d64, sizeof d64) && b64dec(d64, got, 32) == 32 && got[0] == 0xEE && got[8] == 3 && got[9] == 0xEE && got[24] == 10,
          "elem 16: each cell's first 16 bytes, its fog byte at +8 (3, then 10)"); }
  puts("S4 strided limits and errors");
  static const char *const L[][2] = {
    {"{\"type\":\"read\",\"id\":420,\"strided\":[{\"addr\":1073741832,\"elem\":0,\"count\":1,\"stride\":1}]}", "bad_request"},
    {"{\"type\":\"read\",\"id\":421,\"strided\":[{\"addr\":1073741832,\"elem\":17,\"count\":1,\"stride\":17}]}", "bad_request"},
    {"{\"type\":\"read\",\"id\":422,\"strided\":[{\"addr\":1073741832,\"elem\":4,\"count\":2,\"stride\":2}]}", "bad_request"},
    {"{\"type\":\"read\",\"id\":423,\"strided\":[{\"addr\":1073741832,\"elem\":1,\"count\":0,\"stride\":72}]}", "bad_request"},
    {"{\"type\":\"read\",\"id\":424,\"strided\":[{\"addr\":1073741832,\"elem\":1,\"stride\":72}]}", "bad_request"},
    {"{\"type\":\"read\",\"id\":425,\"strided\":[{\"addr\":1073741832,\"elem\":2,\"count\":65001,\"stride\":2}]}", "too_large"},
    {"{\"type\":\"read\",\"id\":426,\"strided\":[{\"addr\":1073741832,\"elem\":1,\"count\":65000,\"stride\":300}]}", "too_large"},
    {"{\"type\":\"read\",\"id\":427,\"strided\":[{\"addr\":1,\"elem\":1,\"count\":1,\"stride\":1},{\"addr\":1,\"elem\":1,\"count\":1,\"stride\":1},{\"addr\":1,\"elem\":1,\"count\":1,\"stride\":1},{\"addr\":1,\"elem\":1,\"count\":1,\"stride\":1},{\"addr\":1,\"elem\":1,\"count\":1,\"stride\":1},{\"addr\":1,\"elem\":1,\"count\":1,\"stride\":1},{\"addr\":1,\"elem\":1,\"count\":1,\"stride\":1},{\"addr\":1,\"elem\":1,\"count\":1,\"stride\":1},{\"addr\":1,\"elem\":1,\"count\":1,\"stride\":1}]}", "too_large"},
    {"{\"type\":\"read\",\"id\":428,\"ranges\":[[1073741832,1048576]],\"strided\":[{\"addr\":1073741832,\"elem\":16,\"count\":65000,\"stride\":16},{\"addr\":1073741832,\"elem\":16,\"count\":65000,\"stride\":16}]}", "too_large"},
    {"{\"type\":\"read\",\"id\":429,\"strided\":[{\"addr\":1073741832,\"elem\":1,\"count\":1,\"stride\":1,\"if_changed\":\"xyz\"}]}", "bad_request"},
    {"{\"type\":\"read\",\"id\":430,\"ranges\":[],\"strided\":[]}", "bad_request"}};
  static const char *const what[] = {"elem 0", "elem 17", "stride below elem", "count 0", "no count", "count 65,001: over max_strided_count", "span over 16 MiB (65,000 elements 300 apart)",
    "nine entries", "ranges 1 MiB + strided 2 x 1,040,000 bytes: over 2 MiB", "if_changed not 16 hex digits", "no ranges and no strided entry"};
  for (size_t k = 0; k < sizeof L / sizeof L[0]; k++) { char idn[16]; snprintf(idn, sizeof idn, "\"id\":%d", 420 + (int)k); cl_send(u, L[k][0]);
    snprintf(m, sizeof m, "%s: %s", what[k], L[k][1]); CHECK(cl_until(u, idn) && strstr(msg, L[k][1]), m); }
  cl_send(u, "{\"type\":\"read\",\"id\":440,\"ranges\":[[1073741832,1]],\"strided\":[{\"addr\":1610612736,\"elem\":1,\"count\":4,\"stride\":8},{\"addr\":1073741832,\"elem\":16,\"count\":65000,\"stride\":16}]}");
  CHECK(cl_until(u, "\"id\":440") && strstr(msg, "\"results\":[{\"ok\":true,\"data\":\"Aw==\"}],\"strided\":[{\"ok\":false,\"error\":\"unmapped\"},{\"ok\":true,"), "unmapped entry: ok false, unmapped; the range and the other entry (1,040,000 bytes) still answered");

  puts("X2 all places taken: a Unix client takes the place of the oldest TCP client that never authenticated");
  int tc[8], nt = 0, full = 0;   /* limits.max_clients */
  for (; nt < 8; nt++) { tc[nt] = tcp_connect(port); if (!cl_recv(tc[nt]) || strstr(msg, "busy")) { full = 1; close(tc[nt]); break; } }
  int u2 = cl_connect(sock);
  CHECK(full && cl_recv(u2) && strstr(msg, "\"type\":\"hello\"") && closed(tc[0]), "the Unix client got its hello; the oldest waiting TCP client was closed");
  close(u2); for (int k = 0; k < nt; k++) close(tc[k]); close(u); frames(5); }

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
  any_screen(argv[1], sock, c);
  frames(3);
  CHECK(get8(HUD + 0x236) == 1, "the HUD hidden (a client is connected) before exit");
  printf("%s\n", fails ? "FAILED" : "all passed so far");
  if (fails) _exit(1);
  return 0; }
