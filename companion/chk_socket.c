/* SPDX-License-Identifier: Apache-2.0
   Copyright 2026 Simon W. Jackson

   Companion hook, layer 1 (draft 0: every name may change): a game-agnostic companion module that serves guest
   memory reads on a local Unix socket. It uses only layer 0 (runtime/companion.h) and knows nothing about any game.

   Install: build it (companion/build.sh) and copy chk_socket.so into <data root>/companion/. The runtime loads it
   only when that folder exists. The wire contract is in the companion-hook contract (draft 0).

   - Socket: $XDG_RUNTIME_DIR/<runtime name>/<title id>.sock, folder 0700, socket 0600. When XDG_RUNTIME_DIR is unset
     or not writable (Korri's sandbox): <data root>/companion/<title id>.sock, bound relative to the working folder,
     socket 0660. No /tmp fallback. Draft 3 adds TCP on 127.0.0.1 only (below).
   - Same user or root only: every connection's SO_PEERCRED uid must be ours or 0, or it is closed at once (root can
     read all of the game's memory through /proc already).
   - The pause (draft 1, caps "pause"; ABI 2 runtimes only): requests pause and resume, a controller chord (default:
     a tap of + alone; CHK_PAUSE_MODE=tap|hold, CHK_PAUSE_BUTTONS, CHK_PAUSE_TAP_MS, CHK_PAUSE_HOLD_MS) the game never
     sees, and while held +, B or - (after the
     press that paused it is released; CHK_RESUME_BUTTONS) resumes. Events to every client: paused on each change,
     pad on each controller change while held.
   - Framing: a 4-byte little-endian length, then that many bytes of UTF-8 JSON. Bytes travel as base64.
   - The server thread does all socket I/O and JSON. chk_frame (the game's main thread) only copies the bytes each
     pending read asks for, and never waits for a lock: when the server thread holds it, the reads run next frame.
   - Draft 3 (any screen, proto 0, proto_minor 3): the same messages also on TCP, 127.0.0.1 only (chk_socket.ini
     tcp = on|off, tcp_port, default 47213). A TCP client must first authenticate: auth with a token, or pair with
     the 6-digit code that pair_begin shows in the game's overlay for 120 s. The module is the pairing authority:
     tokens are stored as sha256 in pairs.json beside it (0600, written atomically); 5 wrong codes lock pairing for
     60 s. Unix clients stay trusted by SO_PEERCRED and may list (pairs) and revoke (unpair) tokens. Reads may carry
     strided gathers (the runtime's chk_guest_gather), each answered with its xxh64 and skipped when unchanged. */
#define _GNU_SOURCE 1
#include "../runtime/companion.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define PROTO 0
#define PROTO_MINOR 3               /* draft 3: TCP, pairing, strided reads (additive: proto stays 0) */
#define MAX_STRIDED 8               /* strided entries in one read */
#define MAX_STRIDED_BYTES (1u << 20)   /* count * elem of one strided entry */
#define MAX_READ_TOTAL (2u << 20)   /* a read's ranges and strided entries together */
#define STRIDED_SPAN (16u << 20)    /* from an entry's first byte to its last element's end (CHK_READ_MAX) */
#define TCP_PORT 47213
#define PAIR_CODE_NS (120ull * 1000000000ull)   /* a pairing code shows this long */
#define PAIR_LOCK_NS (60ull * 1000000000ull)    /* after PAIR_WRONG_MAX wrong codes, pairing is locked this long */
#define PAIR_WRONG_MAX 5
#define AUTH_BAD_MAX 5              /* bad tokens on one TCP connection before it is closed */
#define AUTH_WAIT_NS (10ull * 1000000000ull)    /* a TCP client that has not authenticated by then is closed */
#define PAIR_NOTE_MAX 40            /* pair_begin's note, the code's second line */
#define MAX_STRIDED_COUNT 65000     /* count of one strided entry (limits.max_strided_count): 100 grid rows, a gather of
                                       about 215 us median / 255 us p95 cold on aka (Ryzen 5 7600X), so one gather holds the
                                       runtime's memory-map lock no longer; the whole grid is 3 entries or 3 reads */
#define STRIDED_HINT_COUNT MAX_STRIDED_COUNT   /* limits.strided_hint_count: the count a client should use per read */
#define MAX_STRIDED_ELEM 16
#define MAX_PAIRS 32                /* tokens in pairs.json */
#define MAX_CLIENTS 8
#define MAX_IN (64u << 10)          /* largest client message, bytes of JSON */
#define MAX_RANGES 256              /* ranges in one read */
#define MAX_READ_BYTES (1u << 20)   /* sum of the lengths in one read */
#define MAX_PENDING 8               /* reads per client waiting for a frame */
#define MAX_OUT_QUEUED (16u << 20)  /* unsent reply bytes per client before it is dropped as too slow */
#define STICK_STEP 256              /* a pad event for a stick change of at least this much */

/* the runtime's hold (ABI 2): weak, so the module still loads, without the pause, on an ABI 1 runtime */
extern void chk_hold(int on) __attribute__((weak));
static int g_can_pause;             /* the runtime has chk_hold */
static uint64_t g_main;             /* main module base, when the build is Metroid Dread 2.1.0 (the tap guard); else 0 */
/* Not part of the companion ABI: this runtime's own exports, used when they are there (weak, so any other runtime
   still loads the module). logf_ writes the game log (runtime/rt.h LOG); ov_is_open says the in-game menu (F1, or
   the controller shortcut) is open: nothing presents while the game is held, so a menu opened then would be
   invisible, and the hold gives way to it. */
extern void logf_(int lvl, const char *fmt, ...) __attribute__((weak));
extern int ov_is_open(void) __attribute__((weak));
static void glog(const char *f, ...) {
  char t[256]; va_list a; va_start(a, f); vsnprintf(t, sizeof t, f, a); va_end(a);
  if (logf_) logf_(1, "chk_socket: %s\n", t); else fprintf(stderr, "chk_socket: %s\n", t); }

/* ABI 3 (weak: the module still loads on an ABI 1 or 2 runtime, without them): writes and game calls on the game
   thread, and the overlay's look */
extern int chk_guest_write(uint64_t addr, const void *buf, size_t n) __attribute__((weak));
extern int chk_guest_call(struct chk_call *c) __attribute__((weak));
extern uint64_t chk_guest_scratch(size_t n) __attribute__((weak));
extern int chk_overlay_set(const struct chk_overlay *o) __attribute__((weak));
extern void chk_audio_allow(uint32_t ms) __attribute__((weak));   /* dualpause3: new voices may play during a hold */
extern void chk_ui_sound(const char *name, int play) __attribute__((weak));
extern int chk_rumble(float low, float high, uint32_t on_ms, uint32_t gap_ms, uint32_t count) __attribute__((weak));   /* dualpause4 */
extern int chk_hook(uint64_t pc, void (*cb)(uint64_t pc, const uint64_t *x, void *ctx), void *ctx) __attribute__((weak));   /* dualpause5 */   /* dualpause4: the runtime plays a game sound during a hold */
extern int chk_guest_gather(uint64_t addr, uint32_t elem, uint64_t stride, uint32_t count, void *out) __attribute__((weak));   /* any-screen: strided reads */
static int g_can_note;              /* chk_overlay_set draws a note (it answered CHK_OVERLAY_NOTE): pairing */
static int g_can_stride;            /* the runtime has chk_guest_gather: strided reads */
static int g_can_act;               /* ABI 3 and Metroid Dread 2.1.0: options, markers and the HUD */
static int g_nclients;              /* atomic: clients connected (the HUD hides while there is one) */
static int g_emmi_hooked;           /* dualpause5: the HUD's E.M.M.I. border handlers are hooked (emmi_alert) */
enum { F_HUD_ALERT = 0x11E7E8C, F_HUD_DEFAULT = 0x11E7ED8 };
static uint64_t hud_obj(void);

static const struct chk_runtime_info *g_ri;
static char g_path[108];
static int g_listen = -1, g_wake[2] = {-1, -1};
static int g_tcp_listen = -1;       /* draft 3: 127.0.0.1:g_tcp_port, or -1 */
static int g_tcp_cfg = 1, g_tcp_port = TCP_PORT;
static char g_dir[4096];            /* the module's folder: chk_socket.ini, pairs.json */

/* ---------------------------------------------------------------- reads waiting for a frame, and done ones */
enum { K_READ, K_PAUSE, K_RESUME, K_EVENT, K_REPLY, K_MARK_ADD, K_MARK_DEL, K_OPTION, K_SOUND, K_TEST_EMMI };
typedef struct Req {
  struct Req *next;
  int kind;                         /* K_*: a read, a pause or resume request, or an event for every client */
  unsigned hold_gen;                /* K_PAUSE/K_RESUME: g_hold_gen when it was asked */
  char *text;                       /* K_EVENT: the message, made where the event happened */
  int client;                       /* slot; gen tells a reused slot apart */
  unsigned gen;
  uint64_t id;
  uint32_t n;
  uint64_t addr[MAX_RANGES];
  uint32_t len[MAX_RANGES];
  int rc[MAX_RANGES];
  uint8_t *data;                    /* the ranges' bytes, back to back */
  uint32_t ns;                      /* draft 3: strided entries (a count above MAX_STRIDED while parsing means too many) */
  struct { uint64_t addr, stride, if_hash; uint32_t elem, count; int has_if, rc; uint8_t *data; } st[MAX_STRIDED];
  uint64_t frame, time_ns, psl, cost_ns, queued_ns;
  int paused_now;                   /* K_PAUSE/K_RESUME: the hold state when answered */
  const char *page;                 /* K_PAUSE: the page asked for ("map" when none) */
  /* K_MARK_ADD, K_MARK_DEL, K_OPTION: the request's fields; done on the game thread, which makes the answer (K_REPLY) */
  char type[16], area[32], name[16];
  double x, y, value; uint64_t color, marker;
  int has_x, has_y, has_value, value_bool, has_color, has_marker;
} Req;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Req *g_pending;              /* reads waiting for a frame, in arrival order */
static Req *g_done, **g_done_tail = &g_done;   /* reads done, in order, for the server thread to answer */
static Req *g_hold;                 /* game thread only: done reads the lock was too busy to hand over */
static uint32_t g_stat[1000]; static uint64_t g_stat_frame; static int g_stat_ready;   /* CHK_SOCKET_STATS */

/* the hold, as this module asks for it (any thread) and as the game thread sees it */
static int g_want;                  /* atomic: 1 = this module asked the runtime to hold */
static unsigned g_hold_gen;         /* atomic: +1 at every ask */
static const char *g_cause = "request";   /* why the last ask: "request", "chord", "button" */
static int g_paused_seen;           /* game thread: the paused state of the last chk_frame */
static const char *g_page = "map";  /* the page the last pause asked for: "map", "log", "samus", "options" (draft 2) */
static void hold_page(int on, const char *cause, const char *page) {
  if (!g_can_pause) return;
  if (on && page) __atomic_store_n(&g_page, page, __ATOMIC_RELEASE);
  __atomic_store_n(&g_cause, cause, __ATOMIC_RELEASE); __atomic_store_n(&g_want, on, __ATOMIC_RELEASE); __atomic_add_fetch(&g_hold_gen, 1, __ATOMIC_ACQ_REL);
  chk_hold(on); }
static void hold(int on, const char *cause) { hold_page(on, cause, on ? "map" : NULL); }

/* ---------------------------------------------------------------- clients (server thread only) */
typedef struct {
  int fd; unsigned gen;
  uint8_t *in; size_t in_n, in_cap;
  uint8_t *out; size_t out_n, out_off, out_cap;
  int pending;
  int tcp;                          /* draft 3: a TCP client (it must authenticate); else Unix, trusted by SO_PEERCRED */
  int authed;                       /* may send any request and gets events (Unix: from accept) */
  int counted;                      /* counted in g_nclients (the HUD hides while there is one) */
  int bad_auth;                     /* TCP: bad tokens so far */
  char token_id[24];                /* TCP: the token it authenticated with */
  uint64_t since_ns;                /* connected at */
} Client;
static Client g_cl[MAX_CLIENTS];

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

/* ---------------------------------------------------------------- a growable string */
typedef struct { char *p; size_t n, cap; int bad; } Buf;
static void b_need(Buf *b, size_t k) {
  if (b->bad || b->n + k + 1 <= b->cap) return;
  size_t c = b->cap ? b->cap : 4096; while (c < b->n + k + 1) c *= 2;
  char *q = realloc(b->p, c); if (!q) { b->bad = 1; return; } b->p = q; b->cap = c; }
static void b_add(Buf *b, const char *s, size_t k) { b_need(b, k); if (b->bad) return; memcpy(b->p + b->n, s, k); b->n += k; b->p[b->n] = 0; }
#define B_LIT(b, lit) b_add(b, lit, sizeof(lit) - 1)   /* a string literal, its length counted by the compiler */
static void b_fmt(Buf *b, const char *f, ...) {
  va_list a; va_start(a, f); char t[512]; int k = vsnprintf(t, sizeof t, f, a); va_end(a);
  if (k > 0) b_add(b, t, (size_t)k < sizeof t ? (size_t)k : sizeof t - 1); }
static void b_str(Buf *b, const char *s) {   /* a JSON string */
  B_LIT(b, "\"");
  for (; s && *s; s++) { unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') { char e[2] = {'\\', (char)c}; b_add(b, e, 2); }
    else if (c < 0x20) b_fmt(b, "\\u%04x", c);
    else b_add(b, (const char *)&c, 1); }
  B_LIT(b, "\""); }
static void b_hex(Buf *b, const uint8_t *p, size_t n) { B_LIT(b, "\""); for (size_t i = 0; i < n; i++) b_fmt(b, "%02X", p[i]); B_LIT(b, "\""); }
static void b_b64(Buf *b, const uint8_t *p, size_t n) {
  static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  b_need(b, (n + 2) / 3 * 4 + 2); if (b->bad) return;
  char *o = b->p + b->n; *o++ = '"';
  size_t i = 0;
  for (; i + 2 < n; i += 3) { uint32_t v = (uint32_t)p[i] << 16 | (uint32_t)p[i + 1] << 8 | p[i + 2];
    *o++ = T[v >> 18]; *o++ = T[(v >> 12) & 63]; *o++ = T[(v >> 6) & 63]; *o++ = T[v & 63]; }
  if (i < n) { uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0);
    *o++ = T[v >> 18]; *o++ = T[(v >> 12) & 63]; *o++ = i + 1 < n ? T[(v >> 6) & 63] : '='; *o++ = '='; }
  *o++ = '"'; b->n = (size_t)(o - b->p); b->p[b->n] = 0; }

/* ---------------------------------------------------------------- sending (server thread) */
static void cl_drop(int i) {
  Client *c = &g_cl[i]; if (c->fd < 0) return;
  close(c->fd); c->fd = -1; c->gen++; if (c->counted) __atomic_sub_fetch(&g_nclients, 1, __ATOMIC_ACQ_REL); free(c->in); free(c->out); c->in = c->out = NULL;
  c->in_n = c->in_cap = c->out_n = c->out_off = c->out_cap = 0; c->pending = 0;
  c->tcp = c->authed = c->counted = c->bad_auth = 0; c->token_id[0] = 0; }
static void cl_queue(int i, const Buf *m) {   /* one framed message */
  Client *c = &g_cl[i]; if (c->fd < 0) return;
  if (m->bad) { cl_drop(i); return; }
  size_t k = m->n + 4;
  if (c->out_n - c->out_off + k > MAX_OUT_QUEUED) { cl_drop(i); return; }   /* a client that does not read is dropped */
  if (c->out_off && c->out_off == c->out_n) c->out_off = c->out_n = 0;
  if (c->out_n + k > c->out_cap) { size_t cap = c->out_cap ? c->out_cap : 65536; while (cap < c->out_n + k) cap *= 2;
    uint8_t *q = realloc(c->out, cap); if (!q) { cl_drop(i); return; } c->out = q; c->out_cap = cap; }
  uint32_t L = (uint32_t)m->n; uint8_t h[4] = {(uint8_t)L, (uint8_t)(L >> 8), (uint8_t)(L >> 16), (uint8_t)(L >> 24)};
  memcpy(c->out + c->out_n, h, 4); memcpy(c->out + c->out_n + 4, m->p, m->n); c->out_n += k; }
static void cl_flush(int i) {
  Client *c = &g_cl[i];
  while (c->fd >= 0 && c->out_off < c->out_n) {
    ssize_t w = send(c->fd, c->out + c->out_off, c->out_n - c->out_off, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (w > 0) c->out_off += (size_t)w;
    else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    else if (w < 0 && errno == EINTR) continue;
    else { cl_drop(i); return; } } }
/* an error; fields: NULL, or more members for clients to act on (draft 3: \"tries_left\":N, \"retry_in\":S) */
static void send_error_with(int i, int has_id, uint64_t id, const char *code, const char *msg, const char *fields) {
  Buf b = {0}; B_LIT(&b, "{\"type\":\"error\",\"id\":");
  if (has_id) b_fmt(&b, "%llu", (unsigned long long)id); else B_LIT(&b, "null");
  B_LIT(&b, ",\"code\":"); b_str(&b, code); B_LIT(&b, ",\"message\":"); b_str(&b, msg);
  if (fields) { B_LIT(&b, ","); b_add(&b, fields, strlen(fields)); }
  B_LIT(&b, "}"); cl_queue(i, &b); free(b.p); }
static void send_error(int i, int has_id, uint64_t id, const char *code, const char *msg) { send_error_with(i, has_id, id, code, msg, NULL); }
static void send_hello(int i) {
  const struct chk_runtime_info *r = g_ri; Buf b = {0};
  b_fmt(&b, "{\"type\":\"hello\",\"proto\":%d,\"proto_minor\":%d,\"auth_required\":%s,\"runtime\":{\"name\":", PROTO, PROTO_MINOR,
        g_cl[i].authed ? "false" : "true"); b_str(&b, r->runtime_name);
  B_LIT(&b, ",\"version\":"); b_str(&b, r->runtime_version); b_fmt(&b, ",\"abi\":%u}", r->abi_version);
  B_LIT(&b, ",\"game\":{\"title\":"); b_str(&b, r->game_title);
  b_fmt(&b, ",\"title_id\":\"%016llX\",\"build_id\":", (unsigned long long)r->title_id); b_hex(&b, r->build_id, 32);
  B_LIT(&b, "},\"modules\":[");
  for (uint32_t k = 0; k < r->module_count; k++) { const struct chk_module_base *m = &r->modules[k];
    if (k) B_LIT(&b, ",");
    B_LIT(&b, "{\"name\":"); b_str(&b, m->name);
    b_fmt(&b, ",\"base\":%llu,\"size\":%llu,\"build_id\":", (unsigned long long)m->base, (unsigned long long)m->size); b_hex(&b, m->build_id, 32); B_LIT(&b, "}"); }
  b_fmt(&b, "],\"guest_size\":%llu,\"caps\":[\"read\"%s%s%s%s],", (unsigned long long)r->guest_size,
        g_can_pause ? (g_can_act ? (chk_audio_allow ? (chk_rumble ? (g_emmi_hooked ? ",\"pause\",\"options\",\"markers\",\"hud\",\"ui_sound\",\"haptic\",\"emmi_alert\"" : ",\"pause\",\"options\",\"markers\",\"hud\",\"ui_sound\",\"haptic\"") : ",\"pause\",\"options\",\"markers\",\"hud\",\"ui_sound\"") : ",\"pause\",\"options\",\"markers\",\"hud\"") : ",\"pause\"") : "",
        g_tcp_listen >= 0 ? ",\"tcp\"" : "", g_can_note ? ",\"pairing\"" : "", g_can_stride ? ",\"strided\"" : "");
  b_fmt(&b, "\"limits\":{\"max_message\":%u,\"max_ranges\":%u,\"max_read_bytes\":%u,\"max_pending\":%u,\"max_clients\":%u", MAX_IN, MAX_RANGES, MAX_READ_BYTES, MAX_PENDING, MAX_CLIENTS);
  if (g_can_stride) b_fmt(&b, ",\"max_strided\":%u,\"max_strided_count\":%u,\"max_strided_bytes\":%u,\"max_strided_span\":%u,\"max_read_total\":%u,\"strided_hint_count\":%u",
                          MAX_STRIDED, MAX_STRIDED_COUNT, MAX_STRIDED_BYTES, STRIDED_SPAN, MAX_READ_TOTAL, STRIDED_HINT_COUNT);
  B_LIT(&b, "}}");
  cl_queue(i, &b); free(b.p); }
static uint64_t xxh64(const uint8_t *p, size_t n, uint64_t seed);
static const char *read_error(int rc) { return rc == CHK_ERR_UNMAPPED ? "unmapped" : rc == CHK_ERR_ARGS ? "bad_range" : "platform"; }   /* a range's or entry's error */
static void send_read(Req *q) {
  if (q->kind == K_EVENT) { Buf b = {0}; b_add(&b, q->text, strlen(q->text));
    for (int i = 0; i < MAX_CLIENTS; i++) if (g_cl[i].fd >= 0 && g_cl[i].authed) cl_queue(i, &b);   /* never to a TCP client before auth */
    free(b.p); return; }
  int i = q->client; if (g_cl[i].fd < 0 || g_cl[i].gen != q->gen) return;
  g_cl[i].pending--;
  Buf b = {0};
  if (q->kind == K_REPLY) { b_add(&b, q->text, strlen(q->text)); cl_queue(i, &b); free(b.p); return; }
  if (q->kind != K_READ) {
    b_fmt(&b, "{\"type\":\"%s\",\"id\":%llu,\"ok\":true,\"paused\":%s,\"frame\":%llu,\"time_ns\":%llu", q->kind == K_PAUSE ? "pause" : "resume",
          (unsigned long long)q->id, q->paused_now ? "true" : "false", (unsigned long long)q->frame, (unsigned long long)q->time_ns);
    if (q->kind == K_PAUSE) b_fmt(&b, ",\"page\":\"%s\"", q->page);
    B_LIT(&b, "}"); cl_queue(i, &b); free(b.p); return; }
  b_fmt(&b, "{\"type\":\"read\",\"id\":%llu,\"frame\":%llu,\"time_ns\":%llu,\"presents_since_last\":%llu,\"frame_cost_ns\":%llu,\"wait_ns\":%llu,\"results\":[",
        (unsigned long long)q->id, (unsigned long long)q->frame, (unsigned long long)q->time_ns, (unsigned long long)q->psl,
        (unsigned long long)q->cost_ns, (unsigned long long)(q->time_ns - q->queued_ns));
  size_t off = 0;
  for (uint32_t k = 0; k < q->n; k++) {
    if (k) B_LIT(&b, ",");
    if (q->rc[k] == CHK_OK) { B_LIT(&b, "{\"ok\":true,\"data\":"); b_b64(&b, q->data + off, q->len[k]); B_LIT(&b, "}"); }
    else b_fmt(&b, "{\"ok\":false,\"error\":\"%s\"}", read_error(q->rc[k]));
    off += q->len[k]; }
  B_LIT(&b, "]");
  if (q->ns) {   /* draft 3: each entry's xxh64, and its bytes unless the client has them (if_changed) */
    B_LIT(&b, ",\"strided\":[");
    for (uint32_t k = 0; k < q->ns; k++) { if (k) B_LIT(&b, ",");
      if (q->st[k].rc != CHK_OK) { b_fmt(&b, "{\"ok\":false,\"error\":\"%s\"}", read_error(q->st[k].rc)); continue; }
      size_t n = (size_t)q->st[k].count * q->st[k].elem; uint64_t h = xxh64(q->st[k].data, n, 0);
      b_fmt(&b, "{\"ok\":true,\"hash\":\"%016llx\"", (unsigned long long)h);
      if (q->st[k].has_if && q->st[k].if_hash == h) B_LIT(&b, ",\"unchanged\":true}");
      else { B_LIT(&b, ",\"data\":"); b_b64(&b, q->st[k].data, n); B_LIT(&b, "}"); } }
    B_LIT(&b, "]"); }
  B_LIT(&b, "}"); cl_queue(i, &b); free(b.p); }
static void req_free(Req *q) { if (!q) return; for (uint32_t k = 0; k < q->ns && k < MAX_STRIDED; k++) free(q->st[k].data); free(q->data); free(q->text); free(q); }

/* ---------------------------------------------------------------- a small JSON reader, enough for requests */
typedef struct { const char *s, *e; int err; } J;
static void j_ws(J *j) { while (j->s < j->e && (*j->s == ' ' || *j->s == '\t' || *j->s == '\n' || *j->s == '\r')) j->s++; }
static int j_ch(J *j, char c) { j_ws(j); if (j->s < j->e && *j->s == c) { j->s++; return 1; } return 0; }
static int j_str(J *j, char *out, size_t cap) {   /* plain strings only: keys and type names */
  j_ws(j); if (j->s >= j->e || *j->s != '"') { j->err = 1; return 0; } j->s++;
  size_t k = 0; while (j->s < j->e && *j->s != '"') { if (*j->s == '\\' || (unsigned char)*j->s < 0x20) { j->err = 1; return 0; } if (k + 1 < cap) out[k++] = *j->s; j->s++; }
  if (j->s >= j->e) { j->err = 1; return 0; } j->s++; out[k] = 0; return 1; }
static int j_u64(J *j, uint64_t *v) {   /* a non-negative integer below 2^53 */
  j_ws(j); const char *p = j->s; uint64_t x = 0; int d = 0;
  while (p < j->e && *p >= '0' && *p <= '9') { x = x * 10 + (uint64_t)(*p - '0'); if (++d > 16) { j->err = 1; return 0; } p++; }
  if (!d || (p < j->e && (*p == '.' || *p == 'e' || *p == 'E')) || x >= (1ull << 53)) { j->err = 1; return 0; }
  j->s = p; *v = x; return 1; }
static int j_num(J *j, double *v) {   /* a JSON number, finite (draft 2: marker positions, option values) */
  j_ws(j); const char *p = j->s; char t[40]; size_t k = 0;
  while (p < j->e && k + 1 < sizeof t && ((*p >= '0' && *p <= '9') || *p == '-' || *p == '+' || *p == '.' || *p == 'e' || *p == 'E')) t[k++] = *p++;
  t[k] = 0; char *end; double x = strtod(t, &end);
  if (!k || *end || x != x || x > 1e300 || x < -1e300) { j->err = 1; return 0; }
  j->s = p; *v = x; return 1; }
static int j_end(J *j, char close) {   /* after a member: 1 at the close (or an error: j->err), 0 after a comma */
  if (j->err || j_ch(j, close)) return 1;
  if (!j_ch(j, ',')) { j->err = 1; return 1; }
  return 0; }
static int j_lit(J *j, const char *w) {   /* true, false */
  j_ws(j); size_t n = strlen(w); if ((size_t)(j->e - j->s) >= n && !memcmp(j->s, w, n)) { j->s += n; return 1; } return 0; }
static void j_skip(J *j, int depth) {   /* any value */
  if (depth > 16) { j->err = 1; return; }
  j_ws(j); if (j->s >= j->e) { j->err = 1; return; }
  char c = *j->s;
  if (c == '"') { j->s++; while (j->s < j->e && *j->s != '"') { if (*j->s == '\\') j->s++; j->s++; } if (j->s >= j->e) { j->err = 1; return; } j->s++; }
  else if (c == '{' || c == '[') { char close = c == '{' ? '}' : ']'; j->s++;
    if (j_ch(j, close)) return;
    for (;;) { if (c == '{') { char k[64]; j_str(j, k, sizeof k); if (j->err || !j_ch(j, ':')) { j->err = 1; return; } }
      j_skip(j, depth + 1); if (j->err) return; if (j_ch(j, close)) return; if (!j_ch(j, ',')) { j->err = 1; return; } } }
  else { const char *p = j->s; while (p < j->e && (*p == '-' || *p == '+' || *p == '.' || (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z'))) p++;
    if (p == j->s) { j->err = 1; return; } j->s = p; } }

/* ---------------------------------------------------------------- hashes (draft 3)
   xxh64 (seed 0) of each strided entry, so a client can skip bytes it already has; sha256 of each pairing token, so
   pairs.json holds no token. Both from their specifications (xxHash's XXH64, FIPS 180-4), checked against their
   reference vectors in companion/test. */
#define ROTL64(x, r) (((x) << (r)) | ((x) >> (64 - (r))))
static const uint64_t XP1 = 0x9E3779B185EBCA87ull, XP2 = 0xC2B2AE3D27D4EB4Full, XP3 = 0x165667B19E3779F9ull, XP4 = 0x85EBCA77C2B2AE63ull, XP5 = 0x27D4EB2F165667C5ull;
static uint64_t rd_le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }   /* little-endian hosts only (x86_64, aarch64) */
static uint32_t rd_le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t xx_round(uint64_t acc, uint64_t in) { acc += in * XP2; acc = ROTL64(acc, 31); return acc * XP1; }
static uint64_t xx_merge(uint64_t acc, uint64_t v) { acc ^= xx_round(0, v); return acc * XP1 + XP4; }
static uint64_t xxh64(const uint8_t *p, size_t n, uint64_t seed) {
  const uint8_t *e = p + n; uint64_t h;
  if (n >= 32) {
    uint64_t v1 = seed + XP1 + XP2, v2 = seed + XP2, v3 = seed, v4 = seed - XP1;
    do { v1 = xx_round(v1, rd_le64(p)); v2 = xx_round(v2, rd_le64(p + 8)); v3 = xx_round(v3, rd_le64(p + 16)); v4 = xx_round(v4, rd_le64(p + 24)); p += 32; } while (p + 32 <= e);
    h = ROTL64(v1, 1) + ROTL64(v2, 7) + ROTL64(v3, 12) + ROTL64(v4, 18);
    h = xx_merge(h, v1); h = xx_merge(h, v2); h = xx_merge(h, v3); h = xx_merge(h, v4);
  } else h = seed + XP5;
  h += (uint64_t)n;
  for (; p + 8 <= e; p += 8) { h ^= xx_round(0, rd_le64(p)); h = ROTL64(h, 27) * XP1 + XP4; }
  if (p + 4 <= e) { h ^= (uint64_t)rd_le32(p) * XP1; h = ROTL64(h, 23) * XP2 + XP3; p += 4; }
  for (; p < e; p++) { h ^= (uint64_t)*p * XP5; h = ROTL64(h, 11) * XP1; }
  h ^= h >> 33; h *= XP2; h ^= h >> 29; h *= XP3; h ^= h >> 32;
  return h; }
#define ROTR32(x, r) (((x) >> (r)) | ((x) << (32 - (r))))
static void sha256(const uint8_t *msg, size_t n, uint8_t out[32]) {
  static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t H[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  uint8_t blk[64]; uint64_t bits = (uint64_t)n * 8; size_t total = (n + 9 + 63) / 64 * 64;
  for (size_t off = 0; off < total; off += 64) {
    for (size_t k = 0; k < 64; k++) { size_t at = off + k;
      blk[k] = at < n ? msg[at] : at == n ? 0x80 : at >= total - 8 ? (uint8_t)(bits >> (8 * (total - 1 - at))) : 0; }
    uint32_t w[64], a = H[0], b = H[1], c = H[2], d = H[3], e = H[4], f = H[5], g = H[6], h = H[7];
    for (int k = 0; k < 16; k++) w[k] = (uint32_t)blk[4 * k] << 24 | (uint32_t)blk[4 * k + 1] << 16 | (uint32_t)blk[4 * k + 2] << 8 | blk[4 * k + 3];
    for (int k = 16; k < 64; k++) {
      uint32_t s0 = ROTR32(w[k - 15], 7) ^ ROTR32(w[k - 15], 18) ^ (w[k - 15] >> 3), s1 = ROTR32(w[k - 2], 17) ^ ROTR32(w[k - 2], 19) ^ (w[k - 2] >> 10);
      w[k] = w[k - 16] + s0 + w[k - 7] + s1; }
    for (int k = 0; k < 64; k++) {
      uint32_t t1 = h + (ROTR32(e, 6) ^ ROTR32(e, 11) ^ ROTR32(e, 25)) + ((e & f) ^ (~e & g)) + K[k] + w[k];
      uint32_t t2 = (ROTR32(a, 2) ^ ROTR32(a, 13) ^ ROTR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2; }
    H[0] += a; H[1] += b; H[2] += c; H[3] += d; H[4] += e; H[5] += f; H[6] += g; H[7] += h; }
  for (int k = 0; k < 8; k++) { out[4 * k] = (uint8_t)(H[k] >> 24); out[4 * k + 1] = (uint8_t)(H[k] >> 16); out[4 * k + 2] = (uint8_t)(H[k] >> 8); out[4 * k + 3] = (uint8_t)H[k]; } }
static int same(const void *a, const void *b, size_t n) {   /* compare without an early exit (codes, token hashes) */
  const uint8_t *x = a, *y = b; uint8_t d = 0; for (size_t k = 0; k < n; k++) d |= x[k] ^ y[k]; return d == 0; }
static int random_bytes(void *p, size_t n) {
  for (size_t got = 0; got < n;) { ssize_t r = getrandom((uint8_t *)p + got, n - got, 0); if (r < 0) { if (errno == EINTR) continue; return 0; } got += (size_t)r; }
  return 1; }

/* ---------------------------------------------------------------- pairing (draft 3; server thread only, except loading)
   The module is the authority. pair_begin shows a 6-digit code in the game's overlay for 120 s (chk_overlay_set's
   note: under PAUSE while held, a corner box otherwise); pair with that code makes a token (32 random bytes,
   base64url, sent once) and keeps only its sha256 in pairs.json beside the module (mode 0600, written to a temporary
   file and renamed). auth with a token authenticates a TCP connection. Wrong codes count across codes: the fifth voids
   the code and locks pair and pair_begin for 60 s (a new pair_begin does not reset the count, so taking turns between
   codes gains nothing). */
static struct { int active; char code[7]; char client[40]; uint64_t expires_ns, locked_until_ns; int wrong; } PR;
static struct Pair { char token_id[24]; uint8_t hash[32]; char client[40]; long long created, last_used; } g_pairs[MAX_PAIRS];
static int g_npairs;
static uint64_t g_pair_code_ns = PAIR_CODE_NS, g_pair_lock_ns = PAIR_LOCK_NS;   /* CHK_PAIR_CODE_MS, CHK_PAIR_LOCK_MS (tests) */
static uint64_t g_auth_wait_ns = AUTH_WAIT_NS;   /* CHK_TCP_AUTH_MS (tests) */
static struct chk_overlay g_ovl;    /* the module's look from chk_socket.ini, without the image: each note call keeps it */
static void clean_name(char *out, size_t cap, const char *in) {   /* a client's name as shown and stored: printable ASCII */
  size_t k = 0; for (; in && *in && k + 1 < cap && k < 32; in++) if (*in >= 0x20 && *in < 0x7F && *in != '"' && *in != '\\') out[k++] = *in;
  out[k] = 0; }
static void overlay_note(const char *note) {
  if (!g_can_note) return;
  struct chk_overlay o = g_ovl; o.struct_size = sizeof o; o.w = o.h = 0; o.rgba = NULL; o.note = note; chk_overlay_set(&o); }
static void pairs_save(void) {   /* pairs.json, atomically: a temporary file of mode 0600, fsync, rename, fsync of the folder */
  if (!g_dir[0]) { glog("pairs: no module folder: pairs hold until the game exits"); return; }
  char path[4200], tmp[4210]; snprintf(path, sizeof path, "%s/pairs.json", g_dir); snprintf(tmp, sizeof tmp, "%s.tmp", path);
  Buf b = {0}; B_LIT(&b, "{\"pairs\":[");
  for (int k = 0; k < g_npairs; k++) { struct Pair *p = &g_pairs[k]; if (k) B_LIT(&b, ",");
    B_LIT(&b, "\n {\"token_id\":"); b_str(&b, p->token_id); B_LIT(&b, ",\"sha256\":\"");
    for (int x = 0; x < 32; x++) b_fmt(&b, "%02x", p->hash[x]);
    B_LIT(&b, "\",\"client\":"); b_str(&b, p->client); b_fmt(&b, ",\"created\":%lld,\"last_used\":%lld}", p->created, p->last_used); }
  B_LIT(&b, "\n]}\n");
  int fd = b.bad ? -1 : open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600), ok = fd >= 0;
  if (ok) { ok = !fchmod(fd, 0600); for (size_t off = 0; ok && off < b.n;) { ssize_t w = write(fd, b.p + off, b.n - off); if (w < 0 && errno == EINTR) continue; if (w <= 0) ok = 0; else off += (size_t)w; }
    ok = ok && !fsync(fd); ok = !close(fd) && ok; }
  if (ok && !rename(tmp, path)) { int d = open(g_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC); if (d >= 0) { (void)!fsync(d); close(d); } }
  else { glog("pairs: cannot write %s (errno %d): the change holds until the game exits", path, errno); if (fd >= 0) unlink(tmp); }
  free(b.p); }
static void pairs_load(void) {   /* at load: pairs.json when it is ours and only we can write it */
  char path[4200]; snprintf(path, sizeof path, "%s/pairs.json", g_dir); struct stat st;
  if (lstat(path, &st)) return;
  if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 022) || st.st_size > (1 << 20)) { glog("pairs: %s is not a file of ours that only we can write: ignored (no paired devices)", path); return; }
  FILE *f = fopen(path, "r"); if (!f) return;
  char *s = malloc((size_t)st.st_size + 1); size_t n = s ? fread(s, 1, (size_t)st.st_size, f) : 0; fclose(f); if (!s) return;
  J j = {s, s + n, 0}; char key[32];
  if (!j_ch(&j, '{')) j.err = 1;
  else if (!j_ch(&j, '}')) for (;;) {
    j_str(&j, key, sizeof key); if (j.err || !j_ch(&j, ':')) { j.err = 1; break; }
    if (strcmp(key, "pairs")) j_skip(&j, 1);
    else if (!j_ch(&j, '[')) j.err = 1;
    else if (!j_ch(&j, ']')) for (;;) {
      struct Pair p; memset(&p, 0, sizeof p); char hex[72] = "", k2[32]; uint64_t v;
      if (!j_ch(&j, '{')) { j.err = 1; break; }
      if (!j_ch(&j, '}')) for (;;) {
        j_str(&j, k2, sizeof k2); if (j.err || !j_ch(&j, ':')) { j.err = 1; break; }
        if (!strcmp(k2, "token_id")) j_str(&j, p.token_id, sizeof p.token_id);
        else if (!strcmp(k2, "sha256")) j_str(&j, hex, sizeof hex);
        else if (!strcmp(k2, "client")) j_str(&j, p.client, sizeof p.client);
        else if (!strcmp(k2, "created")) { if (j_u64(&j, &v)) p.created = (long long)v; }
        else if (!strcmp(k2, "last_used")) { if (j_u64(&j, &v)) p.last_used = (long long)v; }
        else j_skip(&j, 2);
        if (j_end(&j, '}')) break; }
      if (j.err) break;
      int good = strlen(hex) == 64 && p.token_id[0];
      for (int x = 0; good && x < 32; x++) { unsigned byte; if (sscanf(hex + 2 * x, "%2x", &byte) != 1) good = 0; else p.hash[x] = (uint8_t)byte; }
      if (good && g_npairs < MAX_PAIRS) g_pairs[g_npairs++] = p;
      if (j_end(&j, ']')) break; }
    if (j_end(&j, '}')) break; }
  free(s);
  if (j.err) { glog("pairs: %s is not readable JSON: ignored (no paired devices; the next pairing rewrites it)", path); g_npairs = 0; }
  else glog("pairs: %d paired device%s", g_npairs, g_npairs == 1 ? "" : "s"); }
static void pair_clear(const char *why) { if (!PR.active) return; PR.active = 0; overlay_note(NULL); glog("pairing: code cleared (%s)", why); }
static int pair_tick(void) {   /* the server thread's poll time-out, ms: until the code expires (-1: no code) */
  if (!PR.active) return -1;
  uint64_t t = now_ns(); if (t >= PR.expires_ns) { pair_clear("expired"); return -1; }
  return (int)((PR.expires_ns - t) / 1000000ull) + 1; }
static int pair_locked(int i, uint64_t id) {   /* answers locked while pairing is locked */
  uint64_t t = now_ns(); if (t >= PR.locked_until_ns) return 0;
  unsigned long long in = (PR.locked_until_ns - t + 999999999ull) / 1000000000ull; char m[96], f[32];
  snprintf(m, sizeof m, "too many wrong codes: pairing is locked for %llu s more", in); snprintf(f, sizeof f, "\"retry_in\":%llu", in);
  send_error_with(i, 1, id, "locked", m, f); return 1; }
static void send_connect_events(int i);
static void client_authed(int i, const char *token_id) {   /* a TCP client is in: counted, and the state now, as at a Unix connect */
  Client *c = &g_cl[i]; if (c->authed) return;
  c->authed = 1; snprintf(c->token_id, sizeof c->token_id, "%s", token_id);
  if (!c->counted) { c->counted = 1; __atomic_add_fetch(&g_nclients, 1, __ATOMIC_ACQ_REL); }
  send_connect_events(i); }
/* pair_begin's second line: note (the bridge: "cert " + its fingerprint's first 16 hex digits) when given, else the
   client's name */
static void pair_begin(int i, uint64_t id, const char *client, const char *line2) {
  if (pair_locked(i, id)) return;
  uint32_t v; do { if (!random_bytes(&v, sizeof v)) { send_error(i, 1, id, "not_ready", "no random numbers"); return; } } while (v >= 4294000000u);
  snprintf(PR.code, sizeof PR.code, "%06u", v % 1000000u); clean_name(PR.client, sizeof PR.client, client);
  PR.active = 1; PR.expires_ns = now_ns() + g_pair_code_ns;
  char note[96];
  if (line2[0]) snprintf(note, sizeof note, "Pairing code  %.3s %.3s\n%s", PR.code, PR.code + 3, line2);
  else snprintf(note, sizeof note, "Pairing code  %.3s %.3s%s%s", PR.code, PR.code + 3, PR.client[0] ? "\nfor " : "", PR.client);
  overlay_note(note);
  glog("pairing: a code shows for %llu s%s%s (asked by a %s client)", (unsigned long long)(g_pair_code_ns / 1000000000ull), PR.client[0] ? " for " : "", PR.client, g_cl[i].tcp ? "TCP" : "Unix");
#ifdef CHK_SOCKET_TEST   /* test builds only (cc -DCHK_SOCKET_TEST): the code also on stderr; the shipped module shows it only on screen */
  fprintf(stderr, "chk_socket: TEST pairing code %s\n", PR.code);
#endif
  Buf b = {0}; b_fmt(&b, "{\"type\":\"pair_begin\",\"id\":%llu,\"ok\":true,\"expires_in\":%llu}", (unsigned long long)id, (unsigned long long)(g_pair_code_ns / 1000000000ull));
  cl_queue(i, &b); free(b.p); }
static void pair_try(int i, uint64_t id, const char *code_in, const char *client) {
  if (pair_locked(i, id)) return;
  char code[8]; size_t k = 0; int bad = 0;
  for (const char *s = code_in; *s; s++) { if (*s == ' ') continue; if (*s < '0' || *s > '9' || k >= 6) { bad = 1; break; } code[k++] = *s; }
  code[k] = 0;
  if (bad || k != 6) { send_error(i, 1, id, "bad_request", "code is the 6 digits the game shows, as a string"); return; }
  pair_tick();
  if (!PR.active) { char m[112]; snprintf(m, sizeof m, "no pairing code is showing (none asked, or its %llu s are over): send pair_begin", (unsigned long long)(g_pair_code_ns / 1000000000ull));
    send_error(i, 1, id, "expired", m); return; }
  if (!same(code, PR.code, 6)) {
    if (++PR.wrong >= PAIR_WRONG_MAX) { PR.wrong = 0; PR.locked_until_ns = now_ns() + g_pair_lock_ns; pair_clear("too many wrong codes");
      glog("pairing: %d wrong codes, locked for %llu s", PAIR_WRONG_MAX, (unsigned long long)(g_pair_lock_ns / 1000000000ull));
      unsigned long long in = (g_pair_lock_ns + 999999999ull) / 1000000000ull; char m[128], f[48];
      snprintf(m, sizeof m, "wrong code %d of %d: the code is void and pairing is locked for %llu s", PAIR_WRONG_MAX, PAIR_WRONG_MAX, in);
      snprintf(f, sizeof f, "\"tries_left\":0,\"retry_in\":%llu", in); send_error_with(i, 1, id, "bad_code", m, f); return; }
    char m[96], f[32]; snprintf(m, sizeof m, "wrong code (%d of %d before pairing locks)", PR.wrong, PAIR_WRONG_MAX);
    snprintf(f, sizeof f, "\"tries_left\":%d", PAIR_WRONG_MAX - PR.wrong); send_error_with(i, 1, id, "bad_code", m, f); return; }
  if (g_npairs >= MAX_PAIRS) { char m[64]; snprintf(m, sizeof m, "%d devices are paired: unpair one first", MAX_PAIRS); send_error(i, 1, id, "limit", m); return; }
  uint8_t raw[32], tid[8]; if (!random_bytes(raw, sizeof raw) || !random_bytes(tid, sizeof tid)) { send_error(i, 1, id, "not_ready", "no random numbers"); return; }
  static const char U[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";   /* base64url, no padding: 43 characters */
  char token[48]; size_t o = 0;
  for (size_t x = 0; x < 32; x += 3) { uint32_t w = (uint32_t)raw[x] << 16 | (x + 1 < 32 ? (uint32_t)raw[x + 1] << 8 : 0) | (x + 2 < 32 ? raw[x + 2] : 0);
    token[o++] = U[w >> 18]; token[o++] = U[(w >> 12) & 63]; if (x + 1 < 32) token[o++] = U[(w >> 6) & 63]; if (x + 2 < 32) token[o++] = U[w & 63]; }
  token[o] = 0;
  struct Pair *p = &g_pairs[g_npairs++]; memset(p, 0, sizeof *p);
  for (int x = 0; x < 8; x++) snprintf(p->token_id + 2 * x, 3, "%02x", tid[x]);
  sha256((const uint8_t *)token, o, p->hash);
  char name[40]; clean_name(name, sizeof name, client); snprintf(p->client, sizeof p->client, "%s", name[0] ? name : PR.client[0] ? PR.client : "unnamed");
  p->created = p->last_used = (long long)time(NULL);
  PR.wrong = 0; pair_clear("paired"); pairs_save();
  glog("pairing: paired %s as %s (%d device%s)", p->client, p->token_id, g_npairs, g_npairs == 1 ? "" : "s");
  Buf b = {0}; b_fmt(&b, "{\"type\":\"pair\",\"id\":%llu,\"ok\":true,\"token\":\"%s\",\"token_id\":\"%s\"}", (unsigned long long)id, token, p->token_id);
  cl_queue(i, &b); free(b.p); memset(token, 0, sizeof token); memset(raw, 0, sizeof raw);
  if (g_cl[i].tcp) client_authed(i, p->token_id); }
static void auth_try(int i, uint64_t id, const char *token) {
  uint8_t h[32]; sha256((const uint8_t *)token, strlen(token), h); int found = -1;
  for (int k = 0; k < g_npairs; k++) if (same(h, g_pairs[k].hash, 32)) found = k;
  if (found < 0) {
    send_error(i, 1, id, "unauthorized", "not a token of this game (unpaired, or never paired)");
    if (g_cl[i].tcp && !g_cl[i].authed && ++g_cl[i].bad_auth >= AUTH_BAD_MAX) { glog("auth: %d bad tokens on one TCP connection: closed", AUTH_BAD_MAX); cl_flush(i); cl_drop(i); }
    return; }
  struct Pair *p = &g_pairs[found]; long long t = (long long)time(NULL);
  if (t - p->last_used >= 60) { p->last_used = t; pairs_save(); }   /* the time of use, to the minute: no write per reconnect */
  Buf b = {0}; b_fmt(&b, "{\"type\":\"auth\",\"id\":%llu,\"ok\":true,\"token_id\":\"%s\"}", (unsigned long long)id, p->token_id);
  cl_queue(i, &b); free(b.p);
  if (g_cl[i].tcp) client_authed(i, p->token_id); }
static void unpair(int i, uint64_t id, const char *token_id) {
  int found = -1; for (int k = 0; k < g_npairs; k++) if (!strcmp(g_pairs[k].token_id, token_id)) found = k;
  if (found < 0) { send_error(i, 1, id, "not_found", "no paired device with that token_id"); return; }
  glog("pairing: unpaired %s (%s)", g_pairs[found].client, token_id);
  memmove(&g_pairs[found], &g_pairs[found + 1], sizeof g_pairs[0] * (size_t)(g_npairs - found - 1)); g_npairs--; pairs_save();
  Buf b = {0}; b_fmt(&b, "{\"type\":\"unpair\",\"id\":%llu,\"ok\":true,\"token_id\":", (unsigned long long)id); b_str(&b, token_id); B_LIT(&b, "}");
  cl_queue(i, &b); free(b.p);
  for (int k = 0; k < MAX_CLIENTS; k++) if (g_cl[k].fd >= 0 && g_cl[k].tcp && !strcmp(g_cl[k].token_id, token_id)) cl_drop(k); }   /* its live sessions end */
static void pairs_list(int i, uint64_t id) {
  Buf b = {0}; b_fmt(&b, "{\"type\":\"pairs\",\"id\":%llu,\"ok\":true,\"pairs\":[", (unsigned long long)id);
  for (int k = 0; k < g_npairs; k++) { if (k) B_LIT(&b, ",");
    B_LIT(&b, "{\"token_id\":"); b_str(&b, g_pairs[k].token_id); B_LIT(&b, ",\"client\":"); b_str(&b, g_pairs[k].client);
    b_fmt(&b, ",\"created\":%lld,\"last_used\":%lld}", g_pairs[k].created, g_pairs[k].last_used); }
  B_LIT(&b, "]}"); cl_queue(i, &b); free(b.p); }

/* ---------------------------------------------------------------- Metroid Dread 2.1.0 (draft 2, ABI 3)
   Options, markers and the HUD, through the game's own code on its main thread (chk_frame). Every address is main +
   an offset of build 646761F643AFEBB3 (g_can_act needs that build); found by static reading of the game's own options,
   gamma and custom-marker screens (pause-hook-2, 2026-12-06):
   - gamma: SetGamma main+0xE04AAC(Game, s0) (the gamma screen calls it at +0xB20AA0); live float [[main+0x1D09D58]]+0x24;
     the screen's range: +0xB20D04 adds 0.1 up to 3.2, +0xB20DCC takes 0.1 down to 1.2; default 2.2 (+0xE04B14, +0xB21060)
   - rumble: the input manager [[main+0x1CBA108]], flag byte +0x2209, setter main+0x74E3C(mgr, on) (the options menu calls
     it at +0xB65974)
   - both saved as the options screens do: profile P = [[main+0x1CBBF28]], its blackboard [P+0x2B0], section USER_DATA,
     props GammaValue (float, type main+0xABBC) and RumbleTunable (bool, type main+0xD228), set by main+0x332C80, then the
     profile saved by main+0x1203854(P)
   - markers: CMinimapManager M = [Game+0x2228] (Game = [[main+0x1CBA088]]), the current scenario's CStrId at M+0x110 (name
     at [id]+0x10); markers M+0xD643F0 (records, ids at +8), count M+0xD64400; at most 6 (CanAdd main+0xEA53F0); add
     main+0xEA5584(M, color, &{x, y-100}, &CStrId "", 0) as the marker dialog's main+0xEA5408 does (it saves them to the
     scenario's blackboard MINIMAP:CustomMarkers); remove main+0xEA5A48(M, id)
   - HUD: the in-game GUI's HUD H = [[Game+0x2240]+0x10]+0x2D0 (as the Lua HideHUD main+0x109AEA0 finds it). Its own
     update (main+0x11E1558) hides it, with its own fade, every frame its forced-hidden byte H+0x236 is non-zero in its
     normal mode (H+0x4A0 == 0); the game itself only ever clears that byte (main+0x11E4080, +0x11E7E7C)
   - minimap: the manager's disable reasons, a set at M+0xD63D90 (count at +8; the minimap shows while it is empty):
     main+0xE8F9A0(M, enable, &CStrId reason), as Lua EnableMinimap and the cutscene start (+0x118E408) use it
   Not Eden Duo's HUD targets: in this build main+0x72A01914 is the debug ToggleHideHudAlways byte that nothing reads,
   Game+0x1AE8 is the start of a member object, and M+0xD63D90 is that set's data pointer, not a flag */
static Req *event_req(Buf *b);
static void append(Req ***tail, Req *r);
enum { D_GAME = 0x1CBA088, D_INPUT = 0x1CBA108, D_PROFILE = 0x1CBBF28, D_GAMMA = 0x1D09D58, D_RENDER = 0x1CBA0D0, D_STRTAB = 0x1CBA068 };
enum { F_CSTRID = 0x3D4, F_SETGAMMA = 0xE04AAC, F_SETVIB = 0x74E3C, F_SECTION = 0x10472E0, F_TFLOAT = 0xABBC, F_TBOOL = 0xD228,
       F_BBSET = 0x332C80, F_SAVEPROFILE = 0x1203854, F_MARK_ADD = 0xEA5584, F_MARK_DEL = 0xEA5A48, F_MINIMAP_ENABLE = 0xE8F9A0 };
enum { MM_SCENARIO = 0x110, MM_MAP = 0xD643F0, MM_COUNT = 0xD64400, MM_REASONS = 0xD63D90, MARKER_LIMIT = 6 };
enum { G_GUI = 0x2240, GUI_HUD = 0x2D0, HUD_HIDDEN = 0x236, HUD_MODE = 0x4A0 };
/* the objects' vtables, read live on aka (run r2b, 2026-12-06): an object without its class's vtable is left alone */
#define VT_HUD 0x1CB6050ull
#define VT_MINIMAP 0x1CA9E48ull
#define GAMMA_MIN 1.2
#define GAMMA_MAX 3.2
#define GAMMA_DEFAULT 2.2
#define GAMMA_STEP 0.1
static int g_hide_cfg = 1;          /* config hide_hud: hide the HUD and minimap while a client is connected */

static int rd64(uint64_t a, uint64_t *v) { *v = 0; return a && chk_guest_read(a, v, 8) == CHK_OK; }
static int rd32(uint64_t a, uint32_t *v) { *v = 0; return a && chk_guest_read(a, v, 4) == CHK_OK; }
static int rd8(uint64_t a, uint8_t *v) { *v = 0; return a && chk_guest_read(a, v, 1) == CHK_OK; }
static uint64_t rdp(uint64_t a) { uint64_t v; return rd64(a, &v) ? v : 0; }   /* a pointer, 0 when unreadable */
static uint64_t game_obj(void) { return rdp(rdp(g_main + D_GAME)); }
static uint64_t minimap_mgr(void) { uint64_t g = game_obj(); return g ? rdp(g + 0x2228) : 0; }

/* the options as the game has them now (any thread: reads only) */
static int g_opt_valid, g_opt_rumble, g_opt_gamma_c;   /* atomic; gamma in hundredths */
static int g_opt_force;             /* game thread: an option was set, read and send them now */
static int opt_read(int *rumble, int *gamma_c) {
  uint64_t in = rdp(rdp(g_main + D_INPUT)), gp = rdp(g_main + D_GAMMA); uint8_t r; float g;
  if (!in || !gp || !rd8(in + 0x2209, &r) || chk_guest_read(gp + 0x24, &g, 4) != CHK_OK || !(g > 0.5f && g < 5.0f)) return 0;
  *rumble = r != 0; *gamma_c = (int)(g * 100.0f + 0.5f); return 1; }
static int options_event(Buf *b) {
  if (!__atomic_load_n(&g_opt_valid, __ATOMIC_ACQUIRE)) return 0;
  int gc = __atomic_load_n(&g_opt_gamma_c, __ATOMIC_ACQUIRE);
  b_fmt(b, "{\"type\":\"event\",\"name\":\"options\",\"rumble\":%s,\"gamma\":%d.%02d,\"gamma_range\":[%.1f,%.1f,%.1f,%.1f]}",
        __atomic_load_n(&g_opt_rumble, __ATOMIC_ACQUIRE) ? "true" : "false", gc / 100, gc % 100, GAMMA_MIN, GAMMA_MAX, GAMMA_DEFAULT, GAMMA_STEP);
  return 1; }

/* game calls (chk_frame only) */
static int gcall(uint64_t off, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x4, const float *s0, uint64_t *ret) {
  struct chk_call c; memset(&c, 0, sizeof c); c.struct_size = sizeof c; c.fn = g_main + off;
  c.x[0] = x0; c.x[1] = x1; c.x[2] = x2; c.x[3] = x3; c.x[4] = x4;
  if (s0) { uint32_t bits; memcpy(&bits, s0, 4); c.v[0] = bits; }
  int rc = chk_guest_call(&c); if (ret) *ret = c.ret_x0;
  if (rc != CHK_OK) glog("game call main+0x%llx failed (%d)", (unsigned long long)off, rc);
  return rc == CHK_OK; }
static uint64_t put(const void *p, size_t n) {   /* n bytes into the guest scratch area: its address, 0 when none */
  uint64_t a = chk_guest_scratch(n); if (!a || chk_guest_write(a, p, n) != CHK_OK) return 0; return a; }
static uint64_t cstrid(const char *str) {   /* the game's interned id of str (main+0x3D4, as the options screens do) */
  uint64_t a = put(str, strlen(str) + 1), o = put("\0\0\0\0\0\0\0\0", 8), v;
  if (!a || !o || !gcall(F_CSTRID, o, a, 1, 0, 0, NULL, NULL) || !rd64(o, &v)) return 0;
  return v; }
/* USER_DATA:<key> = value in the profile, then the profile saved: NULL, or why not */
static const char *persist(const char *key, uint64_t type_fn, const void *value, size_t n) {
  uint64_t P = rdp(rdp(g_main + D_PROFILE)), bb = P ? rdp(P + 0x2B0) : 0; uint8_t locked;
  if (!bb) return "no profile";
  uint64_t sec = cstrid("USER_DATA"), k = cstrid(key);
  uint64_t secp = sec ? put(&sec, 8) : 0, keyp = k ? put(&k, 8) : 0, valp = put(value, n), sect, td;
  if (!secp || !keyp || !valp) return "no scratch room";
  if (!gcall(F_SECTION, bb, secp, 0, 0, 0, NULL, &sect) || !sect) return "no USER_DATA section";
  if (!rd8(bb + 0xE8, &locked) || locked) return "the profile is locked";
  if (!gcall(type_fn, 0, 0, 0, 0, 0, NULL, &td) || !td) return "no type";
  uint64_t pair[2] = {td, valp}, pp = put(pair, 16);
  if (!pp || !gcall(F_BBSET, sect, keyp, pp, 0, 0, NULL, NULL) || !gcall(F_SAVEPROFILE, P, 0, 0, 0, 0, NULL, NULL)) return "the game call failed";
  return NULL; }

/* The game's own UI sounds (draft 2, ui_sound). Each name is the preset the game's GUI plays for that action, from
   its event table system/snd/guisoundevents.bgsnds (composition, event -> audiopreset):
     open    IngameMenuRoot OnOpened -> hud/hud_pressstart        close  IngameMenuRoot OnClosed -> hud/hud_returntogame
     page    the page's own OnOpened: map mapmenucomposition -> hud/hud_enterw_maps, log missionmenucomposition ->
             hud/hud_enterw_log, samus samusmenucomposition -> hud/hud_enterw_samus, options configmenucomposition ->
             hud/hud_config_enter
     tab     Mission Log - Events/Tutos OnOpened -> hud/hud_movelr_log
     cursor  Lists Buttons @GUI::CList OnItemSelected -> hud/hud_updown
     confirm Lists Buttons OnActivated -> hud/hud_select           back  Main Menu OnCancel -> hud/hud_back
     marker_place / marker_remove  Custom Markers OnActivated / OnMarkerRemoved -> hud/hud_marker_place / hud_marker_erase
     option  Rumble tunable button OnRumbleChanged -> hud/hud_select
   Played as Lua Game.PlayPresetSound does (main+0x108E6E0): the string "audiopreset:system/snd/presets/<name>" in the
   game's string object (main+0x7E6E4, +0x7E77C; allocator vtable [main+0x1CBCF98]+0x10), its sound id (main+0x1F074),
   then main+0x1024E28([[main+0x1CBA198]], &id, 0, 0); the string freed (main+0x7ED40, +0x7ECD4). Before the play,
   chk_audio_allow opens a 300 ms window so the voice plays during a hold. */
static const char *ui_sound_preset(const char *name, const char *page) {
  static const char *const T[][2] = {{"tab", "hud/hud_movelr_log"}, {"cursor", "hud/hud_updown"}, {"confirm", "hud/hud_select"},
    {"back", "hud/hud_back"}, {"marker_place", "hud/hud_marker_place"}, {"marker_remove", "hud/hud_marker_erase"}, {"option", "hud/hud_select"},
    {"open", "hud/hud_pressstart"}, {"close", "hud/hud_returntogame"}};
  if (!strcmp(name, "page")) {
    if (!page || !*page || !strcmp(page, "map")) return "hud/hud_enterw_maps";
    if (!strcmp(page, "log")) return "hud/hud_enterw_log";
    if (!strcmp(page, "samus")) return "hud/hud_enterw_samus";
    if (!strcmp(page, "options")) return "hud/hud_config_enter";
    return NULL; }
  for (size_t k = 0; k < sizeof T / sizeof T[0]; k++) if (!strcmp(name, T[k][0]) && strcmp(name, "open") && strcmp(name, "close")) return T[k][1];
  return NULL; }
/* While held, the game's sound system does not run; the runtime plays the same sound itself (chk_ui_sound) from the
   game's own files. Each preset's wave, read from the preset file (system/snd/presets/<preset>.bapd names one .wav),
   as the archive's wave sound name (the path with '/' and '.' as '_'). */
static const char *ui_sound_wave(const char *preset) {
  static const char *const W[][2] = {{"hud/hud_pressstart", "hud_hud_gametomenu_wav"}, {"hud/hud_returntogame", "hud_hud_backtogame_wav"},
    {"hud/hud_enterw_maps", "hud_hud_enterw_maps_wav"}, {"hud/hud_enterw_log", "hud_hud_enterw_log_wav"},
    {"hud/hud_enterw_samus", "hud_hud_enterw_samus_wav"}, {"hud/hud_config_enter", "hud_hud_config_in_wav"},
    {"hud/hud_movelr_log", "hud_hud_movelr_log_wav"}, {"hud/hud_updown", "hud_hud_upndown_wav"}, {"hud/hud_select", "hud_hud_select_wav"},
    {"hud/hud_back", "hud_hud_back_wav"}, {"hud/hud_marker_place", "hud_hud_placemarker_wav"}, {"hud/hud_marker_erase", "hud_hud_marker_erase_wav"}};
  for (size_t k = 0; k < sizeof W / sizeof W[0]; k++) if (!strcmp(preset, W[k][0])) return W[k][1];
  return NULL; }
static void ui_sound_preload(void) {   /* once, at the first frame (the RomFS is open by then) */
  static const char *const P[] = {"hud/hud_pressstart", "hud/hud_returntogame", "hud/hud_enterw_maps", "hud/hud_enterw_log", "hud/hud_enterw_samus",
    "hud/hud_config_enter", "hud/hud_movelr_log", "hud/hud_updown", "hud/hud_select", "hud/hud_back", "hud/hud_marker_place", "hud/hud_marker_erase"};
  static int done; if (done || !chk_ui_sound) return; done = 1;
  for (size_t k = 0; k < sizeof P / sizeof P[0]; k++) chk_ui_sound(ui_sound_wave(P[k]), 0); }
enum { D_SOUND = 0x1CBA198, D_STRALLOC = 0x1CBCF98, F_STR_INIT = 0x7E6E4, F_STR_SET = 0x7E77C, F_STR_FREE1 = 0x7ED40, F_STR_FREE2 = 0x7ECD4,
       F_SOUND_ID = 0x1F074, F_PLAY_PRESET = 0x1024E28 };
static int play_preset(const char *preset) {   /* game thread, in a frame */
  char path[96]; snprintf(path, sizeof path, "audiopreset:system/snd/presets/%s", preset);
  uint64_t mgr = rdp(rdp(g_main + D_SOUND)), alloc = rdp(g_main + D_STRALLOC);
  if (!mgr || !alloc) return 0;
  static const uint8_t zero[0xD0];
  uint64_t obj = put(zero, sizeof zero), cs = put(path, strlen(path) + 1), id = put(zero, 24), vt = alloc + 0x10, z = 0;
  if (!obj || !cs || !id || !gcall(F_STR_INIT, obj, obj + 0x30, 0, 0, 0, NULL, NULL)) return 0;
  chk_guest_write(obj + 0x30, &vt, 8); chk_guest_write(obj + 0xB8, &z, 8); chk_guest_write(obj + 0xC0, &z, 4);
  int ok = gcall(F_STR_SET, obj, cs, 0, 0, 0, NULL, NULL) && gcall(F_SOUND_ID, id, obj, 0, 0, 0, NULL, NULL);
  if (ok) { if (chk_audio_allow) chk_audio_allow(300); ok = gcall(F_PLAY_PRESET, mgr, id, 0, 0, 0, NULL, NULL); }
  gcall(F_STR_FREE1, obj, 0, 0, 0, 0, NULL, NULL); gcall(F_STR_FREE2, obj, 0, 0, 0, 0, NULL, NULL);
  return ok; }

static void broadcast(Buf *b, Req ***dt) { Req *e = event_req(b); if (e) append(dt, e); }
static void opt_poll(Req ***dt, int force) {   /* every 30 frames, and after a change: an options event when it moved */
  static unsigned n; int r, g;
  if (!force && ++n % 30) return;
  if (!opt_read(&r, &g)) { __atomic_store_n(&g_opt_valid, 0, __ATOMIC_RELEASE); return; }
  if (__atomic_load_n(&g_opt_valid, __ATOMIC_ACQUIRE) && r == g_opt_rumble && g == g_opt_gamma_c) return;
  __atomic_store_n(&g_opt_rumble, r, __ATOMIC_RELEASE); __atomic_store_n(&g_opt_gamma_c, g, __ATOMIC_RELEASE); __atomic_store_n(&g_opt_valid, 1, __ATOMIC_RELEASE);
  Buf b = {0}; if (options_event(&b)) broadcast(&b, dt); else free(b.p); }

/* one request, on the game thread: its answer or error goes into r->text (K_REPLY) */
static void reply_error(Req *r, const char *code, const char *msg) {
  Buf b = {0}; b_fmt(&b, "{\"type\":\"error\",\"id\":%llu,\"code\":", (unsigned long long)r->id); b_str(&b, code);
  B_LIT(&b, ",\"message\":"); b_str(&b, msg); B_LIT(&b, "}"); r->text = b.p; r->kind = K_REPLY; }
static void act(Req *r) {
  Buf b = {0};
  if (r->kind == K_TEST_EMMI) {   /* call the HUD's handler as the signal would: x0 the HUD */
    uint64_t h = hud_obj(); int ok = h && (strcmp(r->name, "none") ? gcall(F_HUD_ALERT, h, !strcmp(r->name, "chase"), 0, 0, 0, NULL, NULL) : gcall(F_HUD_DEFAULT, h, 0, 0, 0, 0, NULL, NULL));
    b_fmt(&b, "{\"type\":\"test_emmi\",\"id\":%llu,\"ok\":%s}", (unsigned long long)r->id, ok ? "true" : "false");
    r->text = b.p; r->kind = K_REPLY; return; }
  if (r->kind == K_SOUND) {
    /* While the game is held its sound system does not run: it queues a play request and plays it at the release
       (aka run r3c), so a pause's cursor sounds would all burst out at the unpause. Until the runtime can mix the
       game's samples itself during a hold, a request while held is answered and dropped ("played":false). */
    int held = __atomic_load_n(&g_paused_seen, __ATOMIC_ACQUIRE), played = 1;
    if (held) { played = chk_ui_sound != NULL; if (played) chk_ui_sound(ui_sound_wave(r->page), 1); }   /* the runtime plays it */
    else if (!play_preset(r->page)) { reply_error(r, "not_ready", "no sound manager, or the game call failed"); return; }
    b_fmt(&b, "{\"type\":\"ui_sound\",\"id\":%llu,\"ok\":true,\"name\":", (unsigned long long)r->id); b_str(&b, r->name);
    b_fmt(&b, ",\"played\":%s}", played ? "true" : "false");
    r->text = b.p; r->kind = K_REPLY; return; }
  if (r->kind == K_MARK_ADD || r->kind == K_MARK_DEL) {
    uint64_t mm = minimap_mgr(), scen = mm && rdp(mm) == g_main + VT_MINIMAP ? rdp(mm + MM_SCENARIO) : 0, np = scen ? rdp(scen + 0x10) : 0; uint32_t count; char live[32] = "";
    if (!mm || !np || chk_guest_read(np, live, sizeof live - 1) != CHK_OK || !rd32(mm + MM_COUNT, &count) || count > 64) { reply_error(r, "not_ready", "no live map (title, loading or no game)"); return; }
    live[sizeof live - 1] = 0;
    if (r->kind == K_MARK_ADD) {
      if (strcmp(live, r->area)) { char m[96]; snprintf(m, sizeof m, "markers go only into the live area, %s", live); reply_error(r, "wrong_area", m); return; }
      if (count >= MARKER_LIMIT) { char m[64]; snprintf(m, sizeof m, "the area has %d markers, the game's limit", MARKER_LIMIT); reply_error(r, "limit", m); return; }
      uint64_t tab = rdp(rdp(g_main + D_STRTAB)), empty = tab ? tab + 0x10 : 0, id;
      float pos[2] = {(float)r->x, (float)r->y - 100.0f};   /* the game's add takes the box's bottom centre: y - 100 */
      uint64_t ep = empty ? put(&empty, 8) : 0, pp = put(pos, 8);
      if (!ep || !pp) { reply_error(r, "not_ready", "no string table or scratch room"); return; }
      if (!gcall(F_MARK_ADD, mm, r->has_color ? r->color : 0, pp, ep, 0, NULL, &id)) { reply_error(r, "not_ready", "the game call failed"); return; }
      uint32_t after; rd32(mm + MM_COUNT, &after);
      glog("marker %u placed in %s at %.0f, %.0f (colour %llu): %u of %d", (unsigned)id, live, r->x, r->y, (unsigned long long)(r->has_color ? r->color : 0), after, MARKER_LIMIT);
      b_fmt(&b, "{\"type\":\"place_marker\",\"id\":%llu,\"ok\":true,\"marker\":%u,\"area\":", (unsigned long long)r->id, (unsigned)id);
      b_str(&b, live); b_fmt(&b, ",\"count\":%u,\"limit\":%d}", after, MARKER_LIMIT);
    } else {
      uint64_t keys = rdp(mm + MM_MAP + 8); uint32_t ids[64]; int found = 0;
      if (count && (!keys || chk_guest_read(keys, ids, count * 4) != CHK_OK)) { reply_error(r, "not_ready", "cannot read the markers"); return; }
      for (uint32_t k = 0; k < count; k++) if (ids[k] == r->marker) found = 1;
      if (!found) { reply_error(r, "not_found", "no marker with that id in the live area"); return; }
      if (!gcall(F_MARK_DEL, mm, r->marker, 0, 0, 0, NULL, NULL)) { reply_error(r, "not_ready", "the game call failed"); return; }
      uint32_t after; rd32(mm + MM_COUNT, &after);
      glog("marker %llu removed from %s: %u left", (unsigned long long)r->marker, live, after);
      b_fmt(&b, "{\"type\":\"remove_marker\",\"id\":%llu,\"ok\":true,\"marker\":%llu,\"count\":%u}", (unsigned long long)r->id, (unsigned long long)r->marker, after);
    }
  } else {
    const char *why = NULL;
    if (!strcmp(r->name, "rumble")) {
      uint64_t in = rdp(rdp(g_main + D_INPUT)); uint8_t on = r->value != 0;
      if (!in) { reply_error(r, "not_ready", "no input manager"); return; }
      if (!gcall(F_SETVIB, in, on, 0, 0, 0, NULL, NULL)) { reply_error(r, "not_ready", "the game call failed"); return; }
      why = persist("RumbleTunable", F_TBOOL, &on, 1);
      b_fmt(&b, "{\"type\":\"set_option\",\"id\":%llu,\"ok\":true,\"name\":\"rumble\",\"value\":%s,\"saved\":%s}", (unsigned long long)r->id, on ? "true" : "false", why ? "false" : "true");
      glog("option rumble = %d (%s)", on, why ? why : "saved");
    } else {
      double v = r->value < GAMMA_MIN ? GAMMA_MIN : r->value > GAMMA_MAX ? GAMMA_MAX : r->value;
      int tenths = (int)(v * 10.0 + 0.5); float g = (float)tenths / 10.0f; uint64_t game = game_obj();
      if (!game || !rdp(rdp(g_main + D_RENDER))) { reply_error(r, "not_ready", "no game or renderer"); return; }
      if (!gcall(F_SETGAMMA, game, 0, 0, 0, 0, &g, NULL)) { reply_error(r, "not_ready", "the game call failed"); return; }
      why = persist("GammaValue", F_TFLOAT, &g, 4);
      b_fmt(&b, "{\"type\":\"set_option\",\"id\":%llu,\"ok\":true,\"name\":\"gamma\",\"value\":%d.%d,\"saved\":%s}", (unsigned long long)r->id, tenths / 10, tenths % 10, why ? "false" : "true");
      glog("option gamma = %d.%d (%s)", tenths / 10, tenths % 10, why ? why : "saved");
    }
    g_opt_force = 1;   /* chk_frame sends the options event after this answer */
  }
  r->text = b.p; r->kind = K_REPLY; }

/* The HUD and the minimap, hidden while a client is connected (g_hide_cfg), through the game's own ways (above),
   checked every frame so a new scene's HUD and minimap manager are hidden at once. On the last disconnect the forced-
   hidden byte goes back to 0 and our minimap reason is removed; at exit only the byte (no game calls outside a frame). */
static struct { int active; uint64_t hud, mm, reason; } H;
static uint64_t hud_obj(void) {   /* the HUD, when it looks like one: 0 otherwise */
  uint64_t g = game_obj(), gui = g ? rdp(g + G_GUI) : 0, ui = gui ? rdp(gui + 0x10) : 0, h = ui ? rdp(ui + GUI_HUD) : 0, vt;
  uint8_t hid; uint32_t mode;
  if (!h || !rd64(h, &vt) || vt != g_main + VT_HUD || !rd8(h + HUD_HIDDEN, &hid) || hid > 1 || !rd32(h + HUD_MODE, &mode) || mode > 16) return 0;
  return h; }
static int mm_ok(uint64_t mm, uint32_t *reasons) {   /* a minimap manager: its scenario name and a sane reason set */
  uint64_t sid = mm && rdp(mm) == g_main + VT_MINIMAP ? rdp(mm + MM_SCENARIO) : 0, np = sid ? rdp(sid + 0x10) : 0; char c[2];
  if (!np || chk_guest_read(np, c, 2) != CHK_OK || c[0] != 's' || !rd32(mm + MM_REASONS + 8, reasons) || *reasons > 64) return 0;
  return 1; }
static void hud_set(int want, int in_frame) {
  if (!g_can_act) return;
  uint64_t hud = hud_obj(), mm = minimap_mgr(); uint8_t v, one = 1, zero = 0; uint32_t n;
  if (want) {
    if (!H.active) { H.active = 1; H.hud = H.mm = 0; glog("hud: hiding the HUD and minimap while a companion is connected"); }
    if (hud && rd8(hud + HUD_HIDDEN, &v) && v != 1) {
      chk_guest_write(hud + HUD_HIDDEN, &one, 1);
      if (hud != H.hud) { uint64_t vt = rdp(hud); H.hud = hud; glog("hud: HUD 0x%llx (vtable main+0x%llx) hidden", (unsigned long long)hud, (unsigned long long)(vt - g_main)); } }
    if (in_frame && mm && mm_ok(mm, &n) && (mm != H.mm || n == 0)) {
      if (!H.reason) H.reason = cstrid("KORRI_COMPANION");
      uint64_t rp = H.reason ? put(&H.reason, 8) : 0;
      if (rp && gcall(F_MINIMAP_ENABLE, mm, 0, rp, 0, 0, NULL, NULL)) {
        if (mm != H.mm) { uint64_t vt = rdp(mm); glog("hud: minimap of manager 0x%llx (vtable main+0x%llx) hidden", (unsigned long long)mm, (unsigned long long)(vt - g_main)); }
        H.mm = mm; } }
  } else if (H.active) {
    H.active = 0;
    if (hud && rd8(hud + HUD_HIDDEN, &v) && v == 1) chk_guest_write(hud + HUD_HIDDEN, &zero, 1);
    int mm_back = 0;
    if (in_frame && mm && H.reason && mm_ok(mm, &n)) { uint64_t rp = put(&H.reason, 8); mm_back = rp && gcall(F_MINIMAP_ENABLE, mm, 1, rp, 0, 0, NULL, NULL); }
    H.hud = H.mm = 0;
    glog("hud: restored (HUD %s, minimap %s)", hud ? "shown" : "none", mm_back ? "reason removed" : in_frame ? "none" : "left (not in a frame)");
  } }

/* haptic (dualpause4): short, distinct pulses on the player's controller, also while held; nothing when the game's own
   Rumble option ([[main+0x1CBA108]]+0x2209, the flag set_option rumble sets) is off. Values (pause-hook-2's choice):
     lock    high motor 0.30, 25 ms, once              a light tick
     marker  low 0.40 + high 0.20, 50 ms, once          a firmer knock
     refuse  low motor 0.55, 45 ms, twice, 55 ms apart  a double buzz
   Answer played_to: "pad" (a pad with motors plays it), "none" (the pad has no motors: on the Thor until Korri's seat
   gets force feedback, korri-os/korri#674), "off" (the game's Rumble option or the runtime's [Input] rumble is off). */
static const char *haptic(const char *kind, int *bad) {
  static const struct { const char *k; float lo, hi; uint32_t on, gap, n; } H[] = {
    {"lock", 0.0f, 0.30f, 25, 0, 1}, {"marker", 0.40f, 0.20f, 50, 0, 1}, {"refuse", 0.55f, 0.0f, 45, 55, 2}};
  for (size_t k = 0; k < sizeof H / sizeof H[0]; k++) if (!strcmp(kind, H[k].k)) {
    *bad = 0; uint64_t in = rdp(rdp(g_main + D_INPUT)); uint8_t on = 1;
    if (in && rd8(in + 0x2209, &on) && !on) return "off";
    int rc = chk_rumble(H[k].lo, H[k].hi, H[k].on, H[k].gap, H[k].n);
    return rc == CHK_OK ? "pad" : rc == 2 ? "off" : "none"; }
  *bad = 1; return NULL; }

/* emmi_alert (dualpause5): the minimap's E.M.M.I. border alert, which the hidden minimap can no longer show. The HUD's
   own handlers of the Game signals Game+0x1F28 (alert, with a bool) and Game+0x1FA8 (back to default) are hooked
   (chk_hook: they are called through the signal, so through the dispatch table): main+0x11E7E8C(HUD, chase) plays
   OnMapBorderAlertChase when chase is true, else OnMapBorderAlertSearch; main+0x11E7ED8(HUD) plays OnMapBorderDefault
   (pause-reader-2's reading of main; the E.M.M.I. AI fires them). The callback only stores the state, on the game's
   thread; chk_frame sends the event when it changed. */
enum { EMMI_NONE, EMMI_SEARCH, EMMI_CHASE };
static int g_emmi, g_emmi_sent = -1;   /* g_emmi atomic */
static const char *const EMMI_NAME[] = {"none", "search", "chase"};   /* for the log; the event says null, "search", "chase" */
static void emmi_cb(uint64_t pc, const uint64_t *x, void *ctx) {
  (void)pc; __atomic_store_n(&g_emmi, ctx ? ((x[1] & 1) ? EMMI_CHASE : EMMI_SEARCH) : EMMI_NONE, __ATOMIC_RELEASE); }
static int emmi_event(Buf *b) {
  int e = __atomic_load_n(&g_emmi, __ATOMIC_ACQUIRE);
  if (e == EMMI_NONE) B_LIT(b, "{\"type\":\"event\",\"name\":\"emmi_alert\",\"alert\":null}");
  else b_fmt(b, "{\"type\":\"event\",\"name\":\"emmi_alert\",\"alert\":\"%s\"}", EMMI_NAME[e]);
  return 1; }

/* draft 3: one read's strided entries, [{addr, elem, count, stride, if_changed}, ...]; more than MAX_STRIDED: q->ns is
   MAX_STRIDED + 1. A missing number leaves count 0 (bad_request); a bad if_changed sets bad_if. */
static void j_strided(J *j, Req *q, int *bad_if) {
  if (!j_ch(j, '[')) { j->err = 1; return; }
  if (j_ch(j, ']')) return;
  for (;;) {
    if (q->ns >= MAX_STRIDED) { q->ns = MAX_STRIDED + 1; j_skip(j, 2); }
    else { uint32_t k = q->ns++; uint64_t addr = 0, elem = 0, count = 0, stride = 0; int ha = 0, he = 0, hc = 0, hs = 0; char key[32], hx[24] = "";
      if (!j_ch(j, '{')) { j->err = 1; return; }
      if (!j_ch(j, '}')) for (;;) {
        j_str(j, key, sizeof key); if (j->err || !j_ch(j, ':')) { j->err = 1; return; }
        if (!strcmp(key, "addr")) ha = j_u64(j, &addr);
        else if (!strcmp(key, "elem")) he = j_u64(j, &elem);
        else if (!strcmp(key, "count")) hc = j_u64(j, &count);
        else if (!strcmp(key, "stride")) hs = j_u64(j, &stride);
        else if (!strcmp(key, "if_changed")) { j_str(j, hx, sizeof hx); q->st[k].has_if = 1; q->st[k].if_hash = strtoull(hx, NULL, 16);
          if (strlen(hx) != 16 || strspn(hx, "0123456789abcdefABCDEF") != 16) *bad_if = 1; }
        else j_skip(j, 2);
        if (j_end(j, '}')) break; }
      if (j->err) return;
      q->st[k].addr = addr; q->st[k].stride = stride;
      q->st[k].elem = ha && he && hc && hs && elem <= MAX_STRIDED_ELEM ? (uint32_t)elem : 0;   /* 0: bad_request below */
      q->st[k].count = count > MAX_STRIDED_BYTES ? MAX_STRIDED_BYTES + 1 : (uint32_t)count; }
    if (j_end(j, ']')) return; } }

/* one message from client i */
static void handle(int i, const char *m, size_t n) {
  J j = {m, m + n, 0}; char type[32] = "", page[16] = "", kind[16] = ""; int has_id = 0, has_page = 0; uint64_t id = 0; int has_ranges = 0;
  char code[16] = "", token[64] = "", token_id[24] = "", client[64] = "", pnote[64] = ""; int bad_if = 0;
  Req *q = calloc(1, sizeof *q); if (!q) { send_error(i, 0, 0, "busy", "out of memory"); return; }
  if (!j_ch(&j, '{')) { send_error(i, 0, 0, "bad_json", "a message is one JSON object"); free(q); return; }
  if (!j_ch(&j, '}')) for (;;) {
    char key[32]; j_str(&j, key, sizeof key); if (j.err || !j_ch(&j, ':')) { j.err = 1; break; }
    if (!strcmp(key, "type")) j_str(&j, type, sizeof type);
    else if (!strcmp(key, "id")) { if (j_u64(&j, &id)) has_id = 1; }
    else if (!strcmp(key, "page")) { j_str(&j, page, sizeof page); has_page = 1; }
    else if (!strcmp(key, "kind")) j_str(&j, kind, sizeof kind);
    else if (!strcmp(key, "area")) j_str(&j, q->area, sizeof q->area);
    else if (!strcmp(key, "name")) j_str(&j, q->name, sizeof q->name);
    else if (!strcmp(key, "x")) q->has_x = j_num(&j, &q->x);
    else if (!strcmp(key, "y")) q->has_y = j_num(&j, &q->y);
    else if (!strcmp(key, "color")) q->has_color = j_u64(&j, &q->color);
    else if (!strcmp(key, "marker")) q->has_marker = j_u64(&j, &q->marker);
    else if (!strcmp(key, "code")) j_str(&j, code, sizeof code);
    else if (!strcmp(key, "token")) j_str(&j, token, sizeof token);
    else if (!strcmp(key, "token_id")) j_str(&j, token_id, sizeof token_id);
    else if (!strcmp(key, "client")) j_str(&j, client, sizeof client);
    else if (!strcmp(key, "note")) j_str(&j, pnote, sizeof pnote);
    else if (!strcmp(key, "strided") && g_can_stride) j_strided(&j, q, &bad_if);
    else if (!strcmp(key, "value")) {
      if (j_lit(&j, "true")) { q->value = 1; q->value_bool = 1; q->has_value = 1; }
      else if (j_lit(&j, "false")) { q->value = 0; q->value_bool = 1; q->has_value = 1; }
      else q->has_value = j_num(&j, &q->value); }
    else if (!strcmp(key, "ranges")) { has_ranges = 1;
      if (!j_ch(&j, '[')) { j.err = 1; break; }
      if (!j_ch(&j, ']')) for (;;) {
        uint64_t a, l; if (q->n >= MAX_RANGES) { q->n = MAX_RANGES + 1; j_skip(&j, 2); }
        else { if (!j_ch(&j, '[') || !j_u64(&j, &a) || !j_ch(&j, ',') || !j_u64(&j, &l) || !j_ch(&j, ']')) { j.err = 1; break; }
          q->addr[q->n] = a; q->len[q->n] = l > MAX_READ_BYTES ? MAX_READ_BYTES + 1 : (uint32_t)l; q->n++; }
        if (j.err) break;
        if (j_ch(&j, ']')) break;
        if (!j_ch(&j, ',')) { j.err = 1; break; } }
      if (j.err) break; }
    else j_skip(&j, 1);
    if (j.err) break;
    if (j_ch(&j, '}')) break;
    if (!j_ch(&j, ',')) { j.err = 1; break; } }
  j_ws(&j); if (!j.err && j.s != j.e) j.err = 1;
  if (j.err) { send_error(i, has_id, id, "bad_json", "not a JSON object of the expected shape"); free(q); return; }
  /* draft 3: pairing and auth. Before auth a TCP client may send only auth, pair and pair_begin */
  int pairing = !strcmp(type, "pair_begin") || !strcmp(type, "pair"), admin = !strcmp(type, "unpair") || !strcmp(type, "pairs");
  if (g_cl[i].tcp && !g_cl[i].authed && !pairing && strcmp(type, "auth")) {
    send_error(i, has_id, id, "unauthorized", "authenticate first: auth with a token, or pair_begin and pair with the code the game shows"); free(q); return; }
  if ((pairing && g_can_note) || admin || !strcmp(type, "auth")) {
    free(q);
    if (!has_id) { send_error(i, 0, 0, "bad_request", "a request needs an integer id"); return; }
    if (admin && g_cl[i].tcp) { send_error(i, 1, id, "unauthorized", "unpair and pairs are for the game machine's own (Unix socket) clients"); return; }
    if (!strcmp(type, "pair_begin")) {   /* note: printable ASCII, at most PAIR_NOTE_MAX characters (one cut at 63 is still too long) */
      size_t nl = strlen(pnote); int ok = nl <= PAIR_NOTE_MAX; for (size_t k = 0; ok && k < nl; k++) if (pnote[k] < 0x20 || pnote[k] > 0x7E) ok = 0;
      if (ok) pair_begin(i, id, client, pnote);
      else { char m[64]; snprintf(m, sizeof m, "note is printable ASCII, at most %d characters", PAIR_NOTE_MAX); send_error(i, 1, id, "bad_request", m); } }
    else if (!strcmp(type, "pair")) pair_try(i, id, code, client);
    else if (!strcmp(type, "auth")) { if (!token[0]) send_error(i, 1, id, "bad_request", "auth needs token"); else auth_try(i, id, token); }
    else if (!strcmp(type, "unpair")) { if (!token_id[0]) send_error(i, 1, id, "bad_request", "unpair needs token_id"); else unpair(i, id, token_id); }
    else pairs_list(i, id);
    return; }
  if (g_can_pause && (!strcmp(type, "pause") || !strcmp(type, "resume"))) {
    if (!has_id) { send_error(i, 0, 0, "bad_request", "pause and resume need an integer id"); free(q); return; }
    if (g_cl[i].pending >= MAX_PENDING) { send_error(i, 1, id, "busy", "limits.max_pending requests already wait for a frame"); free(q); return; }
    q->kind = type[0] == 'p' ? K_PAUSE : K_RESUME;
    static const char *const pages[] = {"map", "log", "samus", "options"}; const char *pg = NULL;
    for (int k = 0; k < 4; k++) if (!strcmp(page, pages[k])) pg = pages[k];
    if (q->kind == K_PAUSE && has_page && !pg) { send_error(i, 1, id, "bad_request", "page is map, log, samus or options"); free(q); return; }
    q->page = pg ? pg : "map";
    hold_page(q->kind == K_PAUSE, "request", q->kind == K_PAUSE ? q->page : NULL);
    q->hold_gen = __atomic_load_n(&g_hold_gen, __ATOMIC_ACQUIRE);
    q->client = i; q->gen = g_cl[i].gen; q->id = id; q->queued_ns = now_ns(); g_cl[i].pending++;
    pthread_mutex_lock(&g_lock); Req **t = &g_pending; while (*t) t = &(*t)->next; *t = q; pthread_mutex_unlock(&g_lock);
    return; }
  if (g_emmi_hooked && getenv("CHK_TEST_EMMI") && !strcmp(type, "test_emmi")) {   /* tests only: the game's own HUD handler, through the hook */
    if (!has_id) { send_error(i, 0, 0, "bad_request", "a request needs an integer id"); free(q); return; }
    q->kind = K_TEST_EMMI; snprintf(q->name, sizeof q->name, "%s", kind);
    q->client = i; q->gen = g_cl[i].gen; q->id = id; q->queued_ns = now_ns(); g_cl[i].pending++;
    pthread_mutex_lock(&g_lock); Req **t = &g_pending; while (*t) t = &(*t)->next; *t = q; pthread_mutex_unlock(&g_lock); return; }
  if (g_can_act && chk_rumble && !strcmp(type, "haptic")) {   /* answered at once, from this thread: no game call */
    if (!has_id) { send_error(i, 0, 0, "bad_request", "a request needs an integer id"); free(q); return; }
    int bad; const char *to = haptic(kind, &bad);
    if (bad) { send_error(i, 1, id, "bad_request", "kind is lock, marker or refuse"); free(q); return; }
    Buf b = {0}; b_fmt(&b, "{\"type\":\"haptic\",\"id\":%llu,\"ok\":true,\"kind\":", (unsigned long long)id); b_str(&b, kind);
    b_fmt(&b, ",\"played_to\":\"%s\"}", to); cl_queue(i, &b); free(b.p); free(q); return; }
  if (g_can_act && (!strcmp(type, "place_marker") || !strcmp(type, "remove_marker") || !strcmp(type, "set_option") || !strcmp(type, "ui_sound"))) {
    if (!has_id) { send_error(i, 0, 0, "bad_request", "a request needs an integer id"); free(q); return; }
    const char *bad = NULL;
    if (type[0] == 'p') { q->kind = K_MARK_ADD;
      int ok = q->area[0] != 0; for (const char *c = q->area; *c; c++) if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) ok = 0;
      if (!ok) bad = "place_marker needs area: the scenario name, like s010_cave";
      else if (!q->has_x || !q->has_y || q->x < -1e6 || q->x > 1e6 || q->y < -1e6 || q->y > 1e6) bad = "place_marker needs x and y: world units within 1e6";
      else if (q->has_color && q->color > 4) bad = "color is 0..4"; }
    else if (type[0] == 'u') { q->kind = K_SOUND;
      if (!ui_sound_preset(q->name, page)) bad = "name is page, tab, cursor, confirm, back, marker_place, marker_remove or option";
      else q->page = ui_sound_preset(q->name, page); }
    else if (type[0] == 'r') { q->kind = K_MARK_DEL; if (!q->has_marker || q->marker > 0xFFFFFFFFu) bad = "remove_marker needs marker: the marker's id"; }
    else { q->kind = K_OPTION;
      if (!strcmp(q->name, "rumble")) { if (!q->has_value || !q->value_bool) bad = "rumble's value is true or false"; }
      else if (!strcmp(q->name, "gamma")) { if (!q->has_value || q->value_bool) bad = "gamma's value is a number"; }
      else bad = "name is rumble or gamma"; }
    if (bad) { send_error(i, 1, id, "bad_request", bad); free(q); return; }
    if (g_cl[i].pending >= MAX_PENDING) { send_error(i, 1, id, "busy", "limits.max_pending requests already wait for a frame"); free(q); return; }
    snprintf(q->type, sizeof q->type, "%s", type);
    q->client = i; q->gen = g_cl[i].gen; q->id = id; q->queued_ns = now_ns(); g_cl[i].pending++;
    pthread_mutex_lock(&g_lock); Req **t = &g_pending; while (*t) t = &(*t)->next; *t = q; pthread_mutex_unlock(&g_lock);
    return; }
  if (strcmp(type, "read")) { send_error(i, has_id, id, "unknown_type", type[0] ? (g_can_pause ? "this server knows read, pause, resume, auth, pairs, unpair and (caps) place_marker, remove_marker, set_option, pair_begin, pair" : "this server knows read, auth, pairs, unpair and (caps) pair_begin, pair") : "no type"); free(q); return; }
  if (!has_id) { send_error(i, 0, 0, "bad_request", "read needs an integer id"); free(q); return; }
  if ((!has_ranges || !q->n) && !q->ns) { send_error(i, 1, id, "bad_request", q->ns || !g_can_stride ? "read needs ranges: [[addr, len], ...], at least one" : "read needs ranges ([[addr, len], ...]) or strided, at least one"); free(q); return; }
  if (q->n > MAX_RANGES) { send_error(i, 1, id, "too_large", "more ranges than limits.max_ranges"); free(q); return; }
  uint64_t total = 0; for (uint32_t k = 0; k < q->n; k++) { if (!q->len[k]) { send_error(i, 1, id, "bad_request", "a range has length 0"); free(q); return; } total += q->len[k]; }
  if (total > MAX_READ_BYTES) { send_error(i, 1, id, "too_large", "the ranges add up to more than limits.max_read_bytes"); free(q); return; }
  if (q->ns > MAX_STRIDED) { char m[64]; snprintf(m, sizeof m, "more strided entries than limits.max_strided (%u)", MAX_STRIDED); send_error(i, 1, id, "too_large", m); free(q); return; }
  if (bad_if) { send_error(i, 1, id, "bad_request", "if_changed is a hash from an earlier answer: 16 hex digits"); free(q); return; }
  uint64_t stotal = 0;
  for (uint32_t k = 0; k < q->ns; k++) {
    uint64_t el = q->st[k].elem, cn = q->st[k].count, sd = q->st[k].stride;
    if (!el || !cn || sd < el) { char m[128]; snprintf(m, sizeof m, "a strided entry needs integers addr, elem (1..%u), count (1 or more) and stride (elem or more)", MAX_STRIDED_ELEM);
      send_error(i, 1, id, "bad_request", m); free(q); return; }
    if (cn > MAX_STRIDED_COUNT) { char m[96]; snprintf(m, sizeof m, "a strided entry's count is more than limits.max_strided_count (%u)", MAX_STRIDED_COUNT); send_error(i, 1, id, "too_large", m); free(q); return; }
    if (el * cn > MAX_STRIDED_BYTES) { send_error(i, 1, id, "too_large", "a strided entry's count * elem is more than limits.max_strided_bytes"); free(q); return; }
    if ((cn - 1) * sd + el > STRIDED_SPAN) { send_error(i, 1, id, "too_large", "a strided entry spans more than limits.max_strided_span"); free(q); return; }
    stotal += el * cn; }
  if (total + stotal > MAX_READ_TOTAL) { send_error(i, 1, id, "too_large", "the ranges and strided entries add up to more than limits.max_read_total"); free(q); return; }
  if (g_cl[i].pending >= MAX_PENDING) { send_error(i, 1, id, "busy", "limits.max_pending reads already wait for a frame"); free(q); return; }
  q->data = total ? malloc(total) : NULL;
  int nomem = total && !q->data;
  for (uint32_t k = 0; k < q->ns; k++) if (!(q->st[k].data = malloc((size_t)q->st[k].elem * q->st[k].count))) nomem = 1;
  if (nomem) { send_error(i, 1, id, "busy", "out of memory"); req_free(q); return; }
  q->client = i; q->gen = g_cl[i].gen; q->id = id; q->queued_ns = now_ns(); g_cl[i].pending++;
  pthread_mutex_lock(&g_lock);
  Req **t = &g_pending; while (*t) t = &(*t)->next; *t = q;
  pthread_mutex_unlock(&g_lock); }

static void cl_read(int i) {
  Client *c = &g_cl[i];
  if (c->in_cap - c->in_n < 65536) { size_t cap = c->in_cap ? c->in_cap * 2 : 131072; if (cap > MAX_IN + 4 + 65536) cap = MAX_IN + 4 + 65536;
    if (cap > c->in_cap) { uint8_t *q = realloc(c->in, cap); if (!q) { cl_drop(i); return; } c->in = q; c->in_cap = cap; } }
  ssize_t r = recv(c->fd, c->in + c->in_n, c->in_cap - c->in_n, MSG_DONTWAIT);
  if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { cl_drop(i); return; }
  if (r < 0) return;
  c->in_n += (size_t)r;
  size_t off = 0;
  while (c->fd >= 0 && c->in_n - off >= 4) {
    uint32_t L = (uint32_t)c->in[off] | (uint32_t)c->in[off + 1] << 8 | (uint32_t)c->in[off + 2] << 16 | (uint32_t)c->in[off + 3] << 24;
    if (L > MAX_IN) { send_error(i, 0, 0, "too_large", "message longer than limits.max_message: closing"); cl_flush(i); cl_drop(i); return; }
    if (c->in_n - off - 4 < L) break;
    handle(i, (const char *)c->in + off + 4, L); off += 4 + L; }
  if (c->fd >= 0 && off) { memmove(c->in, c->in + off, c->in_n - off); c->in_n -= off; } }

/* the state at connect (Unix) or at auth (TCP): the hold, the options, the E.M.M.I. alert */
static void send_connect_events(int i) {
  if (g_can_pause) {   /* the hold state now, so a client that connects while held knows it (and its page) */
    int held = __atomic_load_n(&g_paused_seen, __ATOMIC_ACQUIRE);
    Buf b = {0}; b_fmt(&b, "{\"type\":\"event\",\"name\":\"paused\",\"paused\":%s,\"time_ns\":%llu,\"cause\":\"connect\"",
                       held ? "true" : "false", (unsigned long long)now_ns());
    if (held) b_fmt(&b, ",\"page\":\"%s\"", __atomic_load_n(&g_page, __ATOMIC_ACQUIRE));
    B_LIT(&b, "}"); cl_queue(i, &b); free(b.p); }
  if (g_can_act) { Buf b = {0}; if (options_event(&b)) cl_queue(i, &b); free(b.p); }   /* draft 2: the options now */
  if (g_emmi_hooked) { Buf b = {0}; emmi_event(&b); cl_queue(i, &b); free(b.p); } }   /* the E.M.M.I. alert now */
/* A new connection: Unix (trusted by SO_PEERCRED, in at once) or TCP from 127.0.0.1 (hello with auth_required, then
   nothing but auth and pairing until it authenticates). All full: a Unix client takes the place of the oldest TCP
   client that has not authenticated, so unauthenticated local connections cannot lock the game's own reader out. */
static void accept_one(int tcp) {
  int fd = accept4(tcp ? g_tcp_listen : g_listen, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK); if (fd < 0) return;
  if (!tcp) { struct ucred u; socklen_t ul = sizeof u;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &ul) || (u.uid != geteuid() && u.uid != 0)) { close(fd); return; } }   /* same user or root */
  else { int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); }
  int i; for (i = 0; i < MAX_CLIENTS && g_cl[i].fd >= 0; i++) {}
  if (i == MAX_CLIENTS && !tcp) { int old = -1;
    for (int k = 0; k < MAX_CLIENTS; k++) if (g_cl[k].tcp && !g_cl[k].authed && (old < 0 || g_cl[k].since_ns < g_cl[old].since_ns)) old = k;
    if (old >= 0) { glog("clients: all %d places taken: a TCP client that never authenticated makes room for a Unix one", MAX_CLIENTS); cl_drop(old); i = old; } }
  if (i == MAX_CLIENTS) { static const char m[] = "{\"type\":\"error\",\"id\":null,\"code\":\"busy\",\"message\":\"limits.max_clients are connected\"}";
    Buf b = {0}; b_add(&b, m, sizeof m - 1);
    uint8_t h[4] = {(uint8_t)b.n, (uint8_t)(b.n >> 8), 0, 0}; (void)!send(fd, h, 4, MSG_NOSIGNAL | MSG_DONTWAIT); (void)!send(fd, b.p, b.n, MSG_NOSIGNAL | MSG_DONTWAIT); free(b.p); close(fd); return; }
  Client *c = &g_cl[i]; c->fd = fd; c->tcp = tcp; c->authed = !tcp; c->counted = !tcp; c->bad_auth = 0; c->token_id[0] = 0; c->since_ns = now_ns();
  if (c->counted) __atomic_add_fetch(&g_nclients, 1, __ATOMIC_ACQ_REL);
  send_hello(i);
  if (c->authed) send_connect_events(i);
  cl_flush(i); }

/* TCP clients get g_auth_wait_ns (10 s) from connect to auth or pair; then an error and the close. Returns the poll
   time-out, ms, until the next one is due (-1: none waits) */
static int auth_wait_tick(void) {
  uint64_t t = now_ns(), next = 0;
  for (int i = 0; i < MAX_CLIENTS; i++) { Client *c = &g_cl[i]; if (c->fd < 0 || !c->tcp || c->authed) continue;
    uint64_t due = c->since_ns + g_auth_wait_ns;
    if (t >= due) { char m[96]; snprintf(m, sizeof m, "no auth or pair within %llu s of connecting: closing", (unsigned long long)(g_auth_wait_ns / 1000000000ull));
      send_error(i, 0, 0, "unauthorized", m); cl_flush(i); cl_drop(i); continue; }
    if (!next || due < next) next = due; }
  return next ? (int)((next - t) / 1000000ull) + 1 : -1; }

static void *server(void *u) {
  (void)u;
  for (;;) {
    int to = pair_tick(), tw = auth_wait_tick(); if (tw >= 0 && (to < 0 || tw < to)) to = tw;   /* before the poll set: it may close clients */
    struct pollfd p[MAX_CLIENTS + 3]; int idx[MAX_CLIENTS + 3], np = 0;
    p[np].fd = g_listen; p[np].events = POLLIN; idx[np++] = -1;
    p[np].fd = g_wake[0]; p[np].events = POLLIN; idx[np++] = -2;
    if (g_tcp_listen >= 0) { p[np].fd = g_tcp_listen; p[np].events = POLLIN; idx[np++] = -3; }
    for (int i = 0; i < MAX_CLIENTS; i++) if (g_cl[i].fd >= 0) { p[np].fd = g_cl[i].fd; p[np].events = POLLIN | (g_cl[i].out_off < g_cl[i].out_n ? POLLOUT : 0); idx[np++] = i; }
    if (poll(p, (nfds_t)np, to) < 0) { if (errno == EINTR) continue; return NULL; }   /* a time-out only while a code shows or a TCP client waits */
    for (int k = 0; k < np; k++) {
      if (!p[k].revents) continue;
      if (idx[k] == -1 || idx[k] == -3) accept_one(idx[k] == -3);
      else if (idx[k] == -2) { char t[64]; while (read(g_wake[0], t, sizeof t) > 0) {}
        pthread_mutex_lock(&g_lock); Req *d = g_done; g_done = NULL; g_done_tail = &g_done; pthread_mutex_unlock(&g_lock);
        while (d) { Req *n = d->next; send_read(d); req_free(d); d = n; }
        if (__atomic_load_n(&g_stat_ready, __ATOMIC_ACQUIRE)) { uint32_t *w = g_stat;
          for (int a = 1; a < 1000; a++) { uint32_t x = w[a]; int b = a; while (b && w[b - 1] > x) { w[b] = w[b - 1]; b--; } w[b] = x; }
          fprintf(stderr, "chk_socket: read service over 1000 frames (to frame %llu): median %.1f us, max %.1f us\n",
                  (unsigned long long)g_stat_frame, (w[499] + w[500]) / 2e3, w[999] / 1e3);
          __atomic_store_n(&g_stat_ready, 0, __ATOMIC_RELEASE); }
        for (int i = 0; i < MAX_CLIENTS; i++) if (g_cl[i].fd >= 0) cl_flush(i); }
      else { int i = idx[k];
        if (p[k].revents & (POLLERR | POLLHUP | POLLNVAL)) { if (!(p[k].revents & POLLIN)) { cl_drop(i); continue; } }
        if (p[k].revents & POLLIN) cl_read(i);
        if (g_cl[i].fd >= 0) cl_flush(i); } } } }

/* ---------------------------------------------------------------- layer 0 entry points */
static void cleanup(void) {
  if (H.active) hud_set(0, 0);   /* unload: the HUD's byte goes back (the process is ending; no game calls here) */
  if (g_listen >= 0 && g_path[0]) unlink(g_path); }
static int fail(const char *what) { fprintf(stderr, "chk_socket: %s (errno %d)\n", what, errno); return 1; }
static uint64_t env_u64(const char *name, uint64_t def, uint64_t max) {
  const char *e = getenv(name); if (!e || !*e) return def;
  char *end; unsigned long long v = strtoull(e, &end, 0); if (*end || v > max) { fprintf(stderr, "chk_socket: %s=%s ignored\n", name, e); return def; }
  return v; }
/* The trigger. tap (default): a tap of + alone (press and release within g_tap_ns, nothing else pressed) pauses; held
   longer, + goes to the game from then until release (Dread's own pause screen). hold: the chord's buttons held alone
   for g_chord_ns pause (draft 1's hold -); let go sooner, they go to the game as one 120 ms press. */
static int g_tap_mode = 1;
static uint64_t g_chord, g_resume = (1u << 1) | (1u << 10) | (1u << 11);   /* npad bits: resume with B, + or - */
static uint64_t g_chord_ns = 500000000ull, g_tap_ns = 350000000ull;
/* Draft 2: the module's own settings, chk_socket.ini in its folder (key = value lines, # comments), so the look and the
   HUD change without a build:
     overlay_dim     the PAUSE overlay's black, 0..100 % (default 58)
     overlay_image   a PAM file (P7, RGB_ALPHA, MAXVAL 255) in the folder drawn for PAUSE (default pause.pam; none:
                     the runtime's PAUSE text). Made from the player's own game files, never shipped
     overlay_height  the image's height as a fraction of the screen's (default 0: its pixels at 1080 lines)
     overlay_text    1: the runtime's PAUSE text when there is no image (default 1)
     hide_hud        1: hide the game's HUD and minimap while a client is connected (default 1)
     minus_tap       1: a tap of - alone pauses on the options page (default 1) */
static int g_minus_tap = 1;
static void config_load(const char *dir) {
  char path[4200], line[512], image[256] = "pause.pam"; double dim = 58, height = 0; int text = 1;
  snprintf(path, sizeof path, "%s/chk_socket.ini", dir);
  FILE *f = fopen(path, "r");
  if (f) {
    while (fgets(line, sizeof line, f)) {
      char *h = strchr(line, '#'); if (h) *h = 0;
      char *eq = strchr(line, '='); if (!eq) continue; *eq = 0;
      char *k = line, *v = eq + 1; while (*k == ' ' || *k == '\t') k++; while (*v == ' ' || *v == '\t') v++;
      for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\t'); ) *--e = 0;
      for (char *e = v + strlen(v); e > v && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r'); ) *--e = 0;
      char *end; double num = strtod(v, &end); int isnum = *v && !*end;
      if (!strcmp(k, "overlay_dim") && isnum && num >= 0 && num <= 100) dim = num;
      else if (!strcmp(k, "overlay_height") && isnum && num >= 0 && num <= 1) height = num;
      else if (!strcmp(k, "overlay_text") && isnum) text = num != 0;
      else if (!strcmp(k, "overlay_image") && !strchr(v, '/') && strlen(v) < sizeof image) snprintf(image, sizeof image, "%s", v);
      else if (!strcmp(k, "hide_hud") && isnum) g_hide_cfg = num != 0;
      else if (!strcmp(k, "minus_tap") && isnum) g_minus_tap = num != 0;
      else if (!strcmp(k, "tcp") && (!strcmp(v, "on") || !strcmp(v, "off") || !strcmp(v, "1") || !strcmp(v, "0"))) g_tcp_cfg = !strcmp(v, "on") || !strcmp(v, "1");
      else if (!strcmp(k, "tcp_port") && isnum && num >= 1 && num <= 65535 && num == (int)num) g_tcp_port = (int)num;
      else glog("%s: %s = %s ignored", path, k, v); }
    fclose(f); }
  if (!chk_overlay_set) return;
  struct chk_overlay o; memset(&o, 0, sizeof o); o.struct_size = sizeof o; o.dim = (uint32_t)(dim * 2.55 + 0.5); o.text = (uint32_t)text; o.height = (float)height;
  g_ovl = o;   /* the look a pairing note keeps */
  uint8_t *px = NULL;
  if (image[0]) {   /* PAM: P7, then WIDTH, HEIGHT, DEPTH 4, MAXVAL 255, TUPLTYPE RGB_ALPHA, ENDHDR */
    snprintf(path, sizeof path, "%s/%s", dir, image);
    FILE *g = fopen(path, "rb"); unsigned w = 0, hh = 0, depth = 0, maxv = 0; int ok = 0;
    if (g && fgets(line, sizeof line, g) && !strncmp(line, "P7", 2)) {
      while (fgets(line, sizeof line, g)) {
        if (!strncmp(line, "ENDHDR", 6)) { ok = 1; break; }
        sscanf(line, "WIDTH %u", &w); sscanf(line, "HEIGHT %u", &hh); sscanf(line, "DEPTH %u", &depth); sscanf(line, "MAXVAL %u", &maxv); } }
    if (ok && w && hh && w <= 4096 && hh <= 4096 && depth == 4 && maxv == 255 && (px = malloc((size_t)w * hh * 4)) && fread(px, 4, (size_t)w * hh, g) == (size_t)w * hh) {
      o.w = w; o.h = hh; o.rgba = px; }
    else if (g || strcmp(image, "pause.pam")) glog("%s: not a %s image (PAM RGB_ALPHA, MAXVAL 255): the PAUSE text instead", path, g ? "readable" : "found");
    if (g) fclose(g); }
  int rc = chk_overlay_set(&o); free(px);
  g_can_note = rc == CHK_OVERLAY_NOTE;   /* this runtime draws a note: a pairing code can show */
  glog("overlay: dim %.0f %%, %s (%d)%s", dim, o.w ? "the image" : text ? "the PAUSE text" : "no text", rc, g_can_note ? ", notes on (pairing)" : ", no notes (no pairing)"); }

/* draft 3: the TCP listener, 127.0.0.1 only (never a LAN address). A port in use (another game) or any failure: no
   TCP, the Unix socket as before. */
static void tcp_listen(void) {
  if (!g_tcp_cfg) { glog("tcp: off (chk_socket.ini)"); return; }
  int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), one = 1;
  struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons((uint16_t)g_tcp_port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) || bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 8)) {
    glog("tcp: cannot listen on 127.0.0.1:%d (errno %d): Unix socket only", g_tcp_port, errno); if (fd >= 0) close(fd); return; }
  g_tcp_listen = fd;
  glog("tcp: listening on 127.0.0.1:%d (clients authenticate: auth, or pair_begin and pair)%s", g_tcp_port, g_can_note ? "" : "; this runtime cannot show a pairing code, so only tokens paired earlier work"); }

int chk_module_load(const struct chk_runtime_info *info) {
  if (!info || info->abi_version < 1 || info->struct_size < sizeof(struct chk_runtime_info)) return 2;
  g_pair_code_ns = env_u64("CHK_PAIR_CODE_MS", PAIR_CODE_NS / 1000000ull, 3600000) * 1000000ull;   /* tests: shorter times */
  g_pair_lock_ns = env_u64("CHK_PAIR_LOCK_MS", PAIR_LOCK_NS / 1000000ull, 3600000) * 1000000ull;
  g_auth_wait_ns = env_u64("CHK_TCP_AUTH_MS", AUTH_WAIT_NS / 1000000ull, 3600000) * 1000000ull;
  g_ri = info;
  g_can_pause = info->abi_version >= 2 && chk_hold != NULL;
  for (uint32_t k = 0; k < info->module_count; k++)   /* the game guard's offsets are Metroid Dread 2.1.0's */
    if (!strcmp(info->modules[k].name, "main") && !memcmp(info->modules[k].build_id, "\x64\x67\x61\xF6\x43\xAF\xEB\xB3", 8)) g_main = info->modules[k].base;
  { const char *m = getenv("CHK_PAUSE_MODE");
    if (m && *m && strcmp(m, "tap") && strcmp(m, "hold")) fprintf(stderr, "chk_socket: CHK_PAUSE_MODE=%s ignored (tap or hold)\n", m);
    else if (m && !strcmp(m, "hold")) g_tap_mode = 0; }
  { Dl_info dl; char md[4096];   /* the module's settings, from its folder */
    if (dladdr((void *)fail, &dl) && dl.dli_fname && strchr(dl.dli_fname, '/') && strlen(dl.dli_fname) < sizeof md) {
      snprintf(md, sizeof md, "%s", dl.dli_fname); *strrchr(md, '/') = 0; snprintf(g_dir, sizeof g_dir, "%s", md); config_load(md); } }
  g_can_stride = chk_guest_gather != NULL;
  if (g_dir[0]) pairs_load();
  g_can_act = info->abi_version >= 3 && g_main && chk_guest_write && chk_guest_call && chk_guest_scratch;
  if (g_can_act && chk_hook) {   /* the E.M.M.I. alert: the HUD's two border handlers */
    int a = chk_hook(g_main + F_HUD_ALERT, emmi_cb, (void *)1), d = chk_hook(g_main + F_HUD_DEFAULT, emmi_cb, NULL);
    g_emmi_hooked = a == CHK_OK && d == CHK_OK;
    glog("emmi_alert: hooks %s (%d, %d)", g_emmi_hooked ? "on" : "off", a, d); }
  g_chord = env_u64("CHK_PAUSE_BUTTONS", g_tap_mode ? (1u << 10) | (g_minus_tap ? 1u << 11 : 0) : 1u << 11, 0xFFFF);   /* + (and -) to tap, - to hold; 0: none (requests only) */
  g_tap_ns = env_u64("CHK_PAUSE_TAP_MS", 350, 5000) * 1000000ull;
  g_chord_ns = env_u64("CHK_PAUSE_HOLD_MS", 500, 10000) * 1000000ull;
  g_resume = env_u64("CHK_RESUME_BUTTONS", g_resume, 0xFFFF);   /* 0: no button resumes */
  for (int i = 0; i < MAX_CLIENTS; i++) g_cl[i].fd = -1;
  /* Where: $XDG_RUNTIME_DIR/<runtime name>/<title id>.sock (folder 0700, socket 0600). When XDG_RUNTIME_DIR is unset
     or not writable (Korri's game sandbox mounts it read-only), the folder this module was loaded from,
     <data root>/companion/, bound by its path relative to the working folder (the absolute one can pass sun_path's 108
     bytes; still too long: through /proc/self/fd). That folder: a real folder of our user with no write bit for
     others (group write is allowed: Korri gives it 2770 and ACLs), socket 0660. SO_PEERCRED stays the gate. */
  const char *x = getenv("XDG_RUNTIME_DIR"), *where;
  char dir[4096]; mode_t sock_umask; struct stat st; int k;
  if (x && x[0] == '/' && !access(x, W_OK)) {
    where = "XDG_RUNTIME_DIR";
    k = snprintf(dir, sizeof dir, "%s/%s", x, info->runtime_name);
    if (k < 0 || (size_t)k >= sizeof dir) return 4;
    if (mkdir(dir, 0700) && errno != EEXIST) return fail("cannot make the socket folder");
    if (lstat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077)) {
      fprintf(stderr, "chk_socket: %s must be our own folder with mode 0700: no socket\n", dir); return 5; }
    sock_umask = 0177;
  } else {
    where = x && x[0] == '/' ? "the module's folder (XDG_RUNTIME_DIR is not writable)" : "the module's folder (XDG_RUNTIME_DIR is not set)";
    Dl_info dl; if (!dladdr((void *)fail, &dl) || !dl.dli_fname || !strchr(dl.dli_fname, '/')) { fprintf(stderr, "chk_socket: cannot tell the module's folder: no socket\n"); return 3; }
    /* (a static function of this module: a global like chk_module_load resolves to the runtime's own weak default,
       and dladdr would name the program) */
    k = snprintf(dir, sizeof dir, "%s", dl.dli_fname); if (k < 0 || (size_t)k >= sizeof dir) return 4;
    *strrchr(dir, '/') = 0;
    char cwd[4096]; size_t cl;   /* an absolute folder under the working folder: relative to it, shorter */
    if (dir[0] == '/' && getcwd(cwd, sizeof cwd) && (cl = strlen(cwd)) > 1 && !strncmp(dir, cwd, cl) && dir[cl] == '/') memmove(dir, dir + cl + 1, strlen(dir + cl + 1) + 1);
    if (!strncmp(dir, "./", 2)) memmove(dir, dir + 2, strlen(dir + 2) + 1);
    if (lstat(dir, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & S_IWOTH)) {
      fprintf(stderr, "chk_socket: %s must be a folder of our own user that others cannot write: no socket\n", dir); return 5; }
    sock_umask = 0117;
  }
  k = snprintf(g_path, sizeof g_path, "%s/%016llX.sock", dir, (unsigned long long)info->title_id);
  if (k < 0 || (size_t)k >= sizeof g_path) {   /* too long for sun_path: name the folder by a descriptor */
    int dfd = open(dir, O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dfd < 0) return fail("cannot open the socket folder");
    k = snprintf(g_path, sizeof g_path, "/proc/self/fd/%d/%016llX.sock", dfd, (unsigned long long)info->title_id);
    if (k < 0 || (size_t)k >= sizeof g_path) return 4; }
  struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX; memcpy(a.sun_path, g_path, strlen(g_path) + 1);
  if (!lstat(g_path, &st)) {   /* a socket from an earlier run: in use (another game) or stale */
    if (!S_ISSOCK(st.st_mode)) { fprintf(stderr, "chk_socket: %s is not a socket: no socket\n", g_path); return 6; }
    int t = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (t >= 0 && !connect(t, (struct sockaddr *)&a, sizeof a)) { close(t); fprintf(stderr, "chk_socket: %s is in use: no socket\n", g_path); return 7; }
    if (t >= 0) close(t);
    unlink(g_path); }
  g_listen = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (g_listen < 0) return fail("socket");
  mode_t old = umask(sock_umask);
  int rc = bind(g_listen, (struct sockaddr *)&a, sizeof a);
  umask(old);
  if (rc || listen(g_listen, 8)) { fail("bind/listen"); close(g_listen); g_listen = -1; return 8; }
  if (pipe2(g_wake, O_CLOEXEC | O_NONBLOCK)) { fail("pipe"); return 9; }
  tcp_listen();
  pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &at, server, NULL)) { fail("thread"); return 10; }
  atexit(cleanup);
  { char abs[4096];   /* the log names the socket, and where it is from outside when bound by a relative path */
    if (g_path[0] != '/' && realpath(dir, abs)) fprintf(stderr, "chk_socket: listening on %s = %s/%016llX.sock, in %s%s\n", g_path, abs, (unsigned long long)info->title_id, where, g_can_pause ? " (pause on)" : "");
    else fprintf(stderr, "chk_socket: listening on %s, in %s%s\n", g_path, where, g_can_pause ? " (pause on)" : ""); }
  return 0; }

/* An event for every client, made on any thread. */
static Req *event_req(Buf *b) { Req *q = calloc(1, sizeof *q); if (!q || b->bad) { free(q); free(b->p); return NULL; } q->kind = K_EVENT; q->text = b->p; return q; }

/* The game's main thread, once per frame (and about every 16.7 ms while held): run every pending read here, so its
   bytes come from one finished frame; answer pause and resume once the hold state matches (or a later ask replaced
   them); say when the hold state changed. It never waits: when the server thread holds the lock, new requests wait
   for the next call and finished ones are kept (g_hold) until a later call can hand them over. */
static Req *g_waiting;              /* game thread only: pause and resume requests not answered yet */
static void hand_over(Req *q) { if (!q) return; *g_done_tail = q; while (q->next) q = q->next; g_done_tail = &q->next; }
static void append(Req ***tail, Req *r) { r->next = NULL; **tail = r; *tail = &r->next; }
void chk_frame(const struct chk_frame_info *f) {
  uint64_t t0 = now_ns();
  Req *done = NULL, **dt = &done;
  if (g_can_pause && (int)f->paused != g_paused_seen) {   /* the hold started or ended at this call */
    __atomic_store_n(&g_paused_seen, (int)f->paused, __ATOMIC_RELEASE);
    Buf b = {0}; b_fmt(&b, "{\"type\":\"event\",\"name\":\"paused\",\"paused\":%s,\"frame\":%llu,\"time_ns\":%llu,\"cause\":", f->paused ? "true" : "false",
                       (unsigned long long)f->frame, (unsigned long long)f->time_ns);
    b_str(&b, __atomic_load_n(&g_cause, __ATOMIC_ACQUIRE));
    if (f->paused) b_fmt(&b, ",\"page\":\"%s\"", __atomic_load_n(&g_page, __ATOMIC_ACQUIRE));
    B_LIT(&b, "}");
    Req *e = event_req(&b); if (e) append(&dt, e);
    /* the game's own pause-close sound at the release; the open sound would only play at the release too (the game's
       sound system waits while held), so it waits for the runtime's own mixing */
    if (g_can_act && chk_audio_allow && !f->paused) play_preset("hud/hud_returntogame");
    if (g_can_act && chk_ui_sound && f->paused) chk_ui_sound(ui_sound_wave("hud/hud_pressstart"), 1); }   /* the open sound, by the runtime */
  Req *q = NULL; int wake = g_hold != NULL;
  if (!pthread_mutex_trylock(&g_lock)) { q = g_pending; g_pending = NULL; hand_over(g_hold); g_hold = NULL; pthread_mutex_unlock(&g_lock); }
  else wake = 0;
  { Req **t = &g_waiting; while (*t) t = &(*t)->next; *t = q; q = g_waiting; g_waiting = NULL; }   /* earlier first */
  Req **wt = &g_waiting; int reads = 0, acted = 0;
  unsigned gen = __atomic_load_n(&g_hold_gen, __ATOMIC_ACQUIRE);
  for (Req *r = q, *n; r; r = n) { n = r->next;
    if (r->kind >= K_MARK_ADD) {   /* draft 2: one game-side request per frame, the rest wait */
      if (acted) { append(&wt, r); continue; }
      acted = 1; act(r); append(&dt, r); continue; }
    if (r->kind == K_READ) { size_t off = 0; reads = 1;
      for (uint32_t k = 0; k < r->n; k++) { r->rc[k] = chk_guest_read(r->addr[k], r->data + off, r->len[k]); off += r->len[k]; }
      for (uint32_t k = 0; k < r->ns; k++) r->st[k].rc = chk_guest_gather(r->st[k].addr, r->st[k].elem, r->st[k].stride, r->st[k].count, r->st[k].data);   /* hashed by the server thread */
      append(&dt, r); continue; }
    if ((r->kind == K_PAUSE) == (f->paused != 0) || r->hold_gen != gen) { r->paused_now = f->paused != 0; append(&dt, r); }
    else append(&wt, r); }
  if (g_can_act) ui_sound_preload();
  if (g_emmi_hooked) { int e = __atomic_load_n(&g_emmi, __ATOMIC_ACQUIRE);
    if (e != g_emmi_sent) { g_emmi_sent = e; Buf b = {0}; emmi_event(&b); broadcast(&b, &dt); glog("emmi_alert: %s", EMMI_NAME[e]); } }
  if (g_can_act) { hud_set(g_hide_cfg && __atomic_load_n(&g_nclients, __ATOMIC_ACQUIRE) > 0, 1); opt_poll(&dt, g_opt_force); g_opt_force = 0; }
  uint64_t cost = now_ns() - t0;
  if (reads) {
    static int stats = -1; if (stats < 0) stats = getenv("CHK_SOCKET_STATS") != NULL;
    if (stats) {   /* CHK_SOCKET_STATS=1: the read service time per frame that had reads; the server thread logs it */
      static uint32_t v[1000]; static int n; v[n++] = cost > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)cost;
      if (n == 1000) { n = 0; if (!__atomic_load_n(&g_stat_ready, __ATOMIC_ACQUIRE)) {
        memcpy(g_stat, v, sizeof v); g_stat_frame = f->frame; __atomic_store_n(&g_stat_ready, 1, __ATOMIC_RELEASE); } } } }
  for (Req *r = done; r; r = r->next) { r->frame = f->frame; r->time_ns = f->time_ns; r->psl = f->presents_since_last; r->cost_ns = cost; }
  if (done) {
    if (!pthread_mutex_trylock(&g_lock)) { hand_over(g_hold); g_hold = NULL; hand_over(done); pthread_mutex_unlock(&g_lock); wake = 1; }
    else { Req **t = &g_hold; while (*t) t = &(*t)->next; *t = done; } }
  if (wake) (void)!write(g_wake[1], "w", 1); }

/* The runtime's input thread, at every controller poll (ABI 2). The trigger's buttons are kept from the game from their
   first press, when pressed alone with the menu closed; another button cancels and they go to the game from then.
   Tap mode: let go within g_tap_ns, they pause; held longer, they go to the game from then until release. Hold mode:
   held for g_chord_ns they pause; let go sooner, they reach the game as one 120 ms press. While held, a new press of a
   resume button (in hold mode after the buttons that paused are let go) resumes, the menu opening resumes, and pad
   events go out. What is still held when the game goes on stays hidden from it until let go. */
static void pad_event(const struct chk_input *in, uint64_t pressed, uint64_t released, const uint64_t *down_ns) {
  Buf b = {0};
  b_fmt(&b, "{\"type\":\"event\",\"name\":\"pad\",\"time_ns\":%llu,\"buttons\":%llu,\"pressed\":%llu,\"released\":%llu,\"lx\":%d,\"ly\":%d,\"rx\":%d,\"ry\":%d,\"held_ms\":[",
        (unsigned long long)in->time_ns, (unsigned long long)in->buttons, (unsigned long long)pressed, (unsigned long long)released, in->lx, in->ly, in->rx, in->ry);
  for (int k = 0; k < 16; k++) b_fmt(&b, "%s%llu", k ? "," : "", down_ns[k] ? (unsigned long long)((in->time_ns - down_ns[k]) / 1000000ull) : 0ull);
  B_LIT(&b, "]}");
  Req *e = event_req(&b); if (!e) return;
  pthread_mutex_lock(&g_lock); hand_over(e); pthread_mutex_unlock(&g_lock);
  (void)!write(g_wake[1], "w", 1); }
/* Tap mode's game guard (Metroid Dread 2.1.0 only, by its build id): + reaches the game at once while a cutscene
   plays or the game's own menus are open. Read from guest memory on the input thread at the + press: the cutscene
   manager's current cinematic, [[main+0x1CBA0F0]]+0x58 (as the companion reader), and the game's pause flag, byte
   [[main+0x1CBA088]]+0x231C (GOT 0x9CBF088, as the runtime's menu_buttons): pause menu, map, options, dialogs.
   Returns NULL when + may arm, else why not; any failed read, or another game, is a reason (fail open: + to the game). */
static const char *game_busy(void) {
  if (!g_main) return "not Metroid Dread 2.1.0 (no game guard)";
  uint64_t h = 0, m = 0, c = 0, g = 0, o = 0; uint8_t pz = 0;
  if (chk_guest_read(g_main + 0x1CBA0F0, &h, 8) || (h && chk_guest_read(h, &m, 8)) || (h && m && chk_guest_read(m + 0x58, &c, 8)))
    return "cannot read the cutscene manager";
  if (c) return "a cutscene is playing";
  if (chk_guest_read(g_main + 0x1CBA088, &g, 8) || !g || chk_guest_read(g, &o, 8) || !o || chk_guest_read(o + 0x231C, &pz, 1))
    return "cannot read the game object";
  if (pz) return "the game's own menu is open";
  return NULL; }
void chk_input(struct chk_input *in) {
  if (!g_can_pause) return;
  static uint64_t prev, down_ns[16], own_t0, tap_until, tap_bits, latch, own; static int owning, fired, handed, need_release, was_want, was_held;
  static int32_t plx, ply, prx, pry;
  uint64_t cur = in->buttons, now = in->time_ns, pressed = cur & ~prev, released = prev & ~cur;
  for (int k = 0; k < 16; k++) { if (pressed >> k & 1) down_ns[k] = now; else if (!(cur >> k & 1)) down_ns[k] = 0; }
  int want = __atomic_load_n(&g_want, __ATOMIC_ACQUIRE);
  int menu = ov_is_open ? ov_is_open() != 0 : 0;
  if (!want) {
    if (was_want) { latch |= cur; owning = 0; }   /* resumed: what is held now stays hidden until let go */
    /* a trigger arms only on a press of its button alone (tap: + or -; hold: the chord's buttons), with the menu
       closed, and when the game would get it (not a skippable cutscene's hold -) */
    uint64_t trig = pressed & g_chord;
    if (g_chord && !owning && trig && (in->game_buttons & trig)) {
      uint64_t bit = g_tap_mode ? trig & (~trig + 1) : g_chord;   /* tap: one button (the lowest when both) */
      uint64_t others = cur & ~bit & 0xFFFF;
      const char *busy = NULL;
      if (others || menu) glog("pause %s not armed: %s", g_tap_mode ? "tap" : "chord", menu ? "the menu is open" : "other buttons are held (to the game as usual)");
      else if (g_tap_mode && (busy = game_busy())) glog("pause tap not armed: %s (0x%llx to the game)", busy, (unsigned long long)bit);
      else { owning = 1; fired = 0; handed = 0; own_t0 = now; own = bit; glog("pause %s armed (buttons 0x%llx)", g_tap_mode ? "tap" : "chord", (unsigned long long)own); } }
    if (owning && !fired && !handed) {
      uint64_t ms = (now - own_t0) / 1000000ull, others = cur & ~own & 0xFFFF;   /* any other button (not the sticks) */
      if (others || menu) {   /* another button (the menu's - and + among them): not a pause; the game gets it from now */
        owning = 0;
        glog("pause %s cancelled after %llu ms: %s (buttons 0x%llx go to the game)", g_tap_mode ? "tap" : "chord", (unsigned long long)ms,
             menu ? "the menu opened" : "another button was pressed", (unsigned long long)cur);
      } else if (g_tap_mode && !(cur & own)) {
        owning = 0;
        if (now - own_t0 <= g_tap_ns) { need_release = 0; hold_page(1, "tap", own == (1u << 11) ? "options" : "map"); want = 1;
          glog("pause tap of 0x%llx (%llu ms): holding the game", (unsigned long long)own, (unsigned long long)ms); }
        else { tap_bits = own; tap_until = now + 120000000ull;   /* let go between the window's end and this poll */
          glog("pause tap: released after %llu ms, past the window: a press to the game", (unsigned long long)ms); }
      } else if (g_tap_mode && now - own_t0 > g_tap_ns) {
        handed = 1; glog("pause tap: held past %llu ms, a press to the game until release", (unsigned long long)(g_tap_ns / 1000000ull));
      } else if (!g_tap_mode && (cur & own) == own && now - own_t0 >= g_chord_ns) {
        fired = 1; need_release = 1; hold(1, "chord"); want = 1;
        glog("pause chord fired after %llu ms: holding the game", (unsigned long long)ms);
      } else if (!g_tap_mode && !(cur & own)) {
        owning = 0; tap_bits = own; tap_until = now + 120000000ull;
        glog("pause chord released after %llu ms: a press to the game", (unsigned long long)ms); } }
    if (handed && !(cur & own)) { handed = 0; owning = 0; }
    else if (owning && !(cur & own)) owning = 0;
  } else {
    if (!was_want && !owning) need_release = 0;   /* paused by a request: any new press counts */
    owning = 0;
    if (menu) { hold(0, "menu"); want = 0; latch |= cur; glog("the menu opened while the game was held: resumed"); }
    else if (need_release) { if (!(cur & (g_chord | g_resume))) need_release = 0; }
    else if (pressed & g_resume) { hold(0, "button"); want = 0; latch |= cur; glog("resume button: resumed"); } }
  was_want = want;
  uint64_t gb = in->game_buttons;
  if ((owning && !handed) || fired) gb &= ~own;   /* handed: a trigger held past the tap window goes to the game */
  if (fired && !(cur & own)) fired = 0;
  if (tap_until && now < tap_until) gb |= tap_bits; else tap_until = 0;
  latch &= cur; gb &= ~latch;
  in->game_buttons = gb;
  int held = in->held || want;
  if (held) {   /* pad events: the whole state on entry, then each change */
    int moved = abs(in->lx - plx) >= STICK_STEP || abs(in->ly - ply) >= STICK_STEP || abs(in->rx - prx) >= STICK_STEP || abs(in->ry - pry) >= STICK_STEP;
    if (!was_held || pressed || released || moved) { pad_event(in, pressed, released, down_ns); plx = in->lx; ply = in->ly; prx = in->rx; pry = in->ry; } }
  was_held = held; prev = cur; }
