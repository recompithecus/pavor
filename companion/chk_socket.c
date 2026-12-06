/* SPDX-License-Identifier: Apache-2.0
   Copyright 2026 Simon W. Jackson

   Companion hook, layer 1 (draft 0: every name may change): a game-agnostic companion module that serves guest
   memory reads on a local Unix socket. It uses only layer 0 (runtime/companion.h) and knows nothing about any game.

   Install: build it (companion/build.sh) and copy chk_socket.so into <data root>/companion/. The runtime loads it
   only when that folder exists. The wire contract is in the companion-hook contract (draft 0).

   - Socket: $XDG_RUNTIME_DIR/<runtime name>/<title id>.sock, folder 0700, socket 0600. When XDG_RUNTIME_DIR is unset
     or not writable (Korri's sandbox): <data root>/companion/<title id>.sock, bound relative to the working folder,
     socket 0660. No TCP, no /tmp fallback.
   - Same user or root only: every connection's SO_PEERCRED uid must be ours or 0, or it is closed at once (root can
     read all of the game's memory through /proc already).
   - The pause (draft 1, caps "pause"; ABI 2 runtimes only): requests pause and resume, a controller chord (default:
     a tap of + alone; CHK_PAUSE_MODE=tap|hold, CHK_PAUSE_BUTTONS, CHK_PAUSE_TAP_MS, CHK_PAUSE_HOLD_MS) the game never
     sees, and while held +, B or - (after the
     press that paused it is released; CHK_RESUME_BUTTONS) resumes. Events to every client: paused on each change,
     pad on each controller change while held.
   - Framing: a 4-byte little-endian length, then that many bytes of UTF-8 JSON. Bytes travel as base64.
   - The server thread does all socket I/O and JSON. chk_frame (the game's main thread) only copies the bytes each
     pending read asks for, and never waits for a lock: when the server thread holds it, the reads run next frame. */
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define PROTO 0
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

static const struct chk_runtime_info *g_ri;
static char g_path[108];
static int g_listen = -1, g_wake[2] = {-1, -1};

/* ---------------------------------------------------------------- reads waiting for a frame, and done ones */
enum { K_READ, K_PAUSE, K_RESUME, K_EVENT };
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
  uint64_t frame, time_ns, psl, cost_ns, queued_ns;
  int paused_now;                   /* K_PAUSE/K_RESUME: the hold state when answered */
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
static void hold(int on, const char *cause) {
  if (!g_can_pause) return;
  __atomic_store_n(&g_cause, cause, __ATOMIC_RELEASE); __atomic_store_n(&g_want, on, __ATOMIC_RELEASE); __atomic_add_fetch(&g_hold_gen, 1, __ATOMIC_ACQ_REL);
  chk_hold(on); }

/* ---------------------------------------------------------------- clients (server thread only) */
typedef struct {
  int fd; unsigned gen;
  uint8_t *in; size_t in_n, in_cap;
  uint8_t *out; size_t out_n, out_off, out_cap;
  int pending;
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
  close(c->fd); c->fd = -1; c->gen++; free(c->in); free(c->out); c->in = c->out = NULL;
  c->in_n = c->in_cap = c->out_n = c->out_off = c->out_cap = 0; c->pending = 0; }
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
static void send_error(int i, int has_id, uint64_t id, const char *code, const char *msg) {
  Buf b = {0}; B_LIT(&b, "{\"type\":\"error\",\"id\":");
  if (has_id) b_fmt(&b, "%llu", (unsigned long long)id); else B_LIT(&b, "null");
  B_LIT(&b, ",\"code\":"); b_str(&b, code); B_LIT(&b, ",\"message\":"); b_str(&b, msg); B_LIT(&b, "}");
  cl_queue(i, &b); free(b.p); }
static void send_hello(int i) {
  const struct chk_runtime_info *r = g_ri; Buf b = {0};
  b_fmt(&b, "{\"type\":\"hello\",\"proto\":%d,\"runtime\":{\"name\":", PROTO); b_str(&b, r->runtime_name);
  B_LIT(&b, ",\"version\":"); b_str(&b, r->runtime_version); b_fmt(&b, ",\"abi\":%u}", r->abi_version);
  B_LIT(&b, ",\"game\":{\"title\":"); b_str(&b, r->game_title);
  b_fmt(&b, ",\"title_id\":\"%016llX\",\"build_id\":", (unsigned long long)r->title_id); b_hex(&b, r->build_id, 32);
  B_LIT(&b, "},\"modules\":[");
  for (uint32_t k = 0; k < r->module_count; k++) { const struct chk_module_base *m = &r->modules[k];
    if (k) B_LIT(&b, ",");
    B_LIT(&b, "{\"name\":"); b_str(&b, m->name);
    b_fmt(&b, ",\"base\":%llu,\"size\":%llu,\"build_id\":", (unsigned long long)m->base, (unsigned long long)m->size); b_hex(&b, m->build_id, 32); B_LIT(&b, "}"); }
  b_fmt(&b, "],\"guest_size\":%llu,\"caps\":[\"read\"%s],\"limits\":{\"max_message\":%u,\"max_ranges\":%u,\"max_read_bytes\":%u,\"max_pending\":%u,\"max_clients\":%u}}",
        (unsigned long long)r->guest_size, g_can_pause ? ",\"pause\"" : "", MAX_IN, MAX_RANGES, MAX_READ_BYTES, MAX_PENDING, MAX_CLIENTS);
  cl_queue(i, &b); free(b.p); }
static void send_read(Req *q) {
  if (q->kind == K_EVENT) { Buf b = {0}; b_add(&b, q->text, strlen(q->text));
    for (int i = 0; i < MAX_CLIENTS; i++) if (g_cl[i].fd >= 0) cl_queue(i, &b);
    free(b.p); return; }
  int i = q->client; if (g_cl[i].fd < 0 || g_cl[i].gen != q->gen) return;
  g_cl[i].pending--;
  Buf b = {0};
  if (q->kind != K_READ) {
    b_fmt(&b, "{\"type\":\"%s\",\"id\":%llu,\"ok\":true,\"paused\":%s,\"frame\":%llu,\"time_ns\":%llu}", q->kind == K_PAUSE ? "pause" : "resume",
          (unsigned long long)q->id, q->paused_now ? "true" : "false", (unsigned long long)q->frame, (unsigned long long)q->time_ns);
    cl_queue(i, &b); free(b.p); return; }
  b_fmt(&b, "{\"type\":\"read\",\"id\":%llu,\"frame\":%llu,\"time_ns\":%llu,\"presents_since_last\":%llu,\"frame_cost_ns\":%llu,\"wait_ns\":%llu,\"results\":[",
        (unsigned long long)q->id, (unsigned long long)q->frame, (unsigned long long)q->time_ns, (unsigned long long)q->psl,
        (unsigned long long)q->cost_ns, (unsigned long long)(q->time_ns - q->queued_ns));
  size_t off = 0;
  for (uint32_t k = 0; k < q->n; k++) {
    if (k) B_LIT(&b, ",");
    if (q->rc[k] == CHK_OK) { B_LIT(&b, "{\"ok\":true,\"data\":"); b_b64(&b, q->data + off, q->len[k]); B_LIT(&b, "}"); }
    else b_fmt(&b, "{\"ok\":false,\"error\":\"%s\"}", q->rc[k] == CHK_ERR_UNMAPPED ? "unmapped" : q->rc[k] == CHK_ERR_ARGS ? "bad_range" : "platform");
    off += q->len[k]; }
  B_LIT(&b, "]}"); cl_queue(i, &b); free(b.p); }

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

/* one message from client i */
static void handle(int i, const char *m, size_t n) {
  J j = {m, m + n, 0}; char type[32] = ""; int has_id = 0; uint64_t id = 0; int has_ranges = 0;
  Req *q = calloc(1, sizeof *q); if (!q) { send_error(i, 0, 0, "busy", "out of memory"); return; }
  if (!j_ch(&j, '{')) { send_error(i, 0, 0, "bad_json", "a message is one JSON object"); free(q); return; }
  if (!j_ch(&j, '}')) for (;;) {
    char key[32]; j_str(&j, key, sizeof key); if (j.err || !j_ch(&j, ':')) { j.err = 1; break; }
    if (!strcmp(key, "type")) j_str(&j, type, sizeof type);
    else if (!strcmp(key, "id")) { if (j_u64(&j, &id)) has_id = 1; }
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
  if (g_can_pause && (!strcmp(type, "pause") || !strcmp(type, "resume"))) {
    if (!has_id) { send_error(i, 0, 0, "bad_request", "pause and resume need an integer id"); free(q); return; }
    if (g_cl[i].pending >= MAX_PENDING) { send_error(i, 1, id, "busy", "limits.max_pending requests already wait for a frame"); free(q); return; }
    q->kind = type[0] == 'p' ? K_PAUSE : K_RESUME;
    hold(q->kind == K_PAUSE, "request");
    q->hold_gen = __atomic_load_n(&g_hold_gen, __ATOMIC_ACQUIRE);
    q->client = i; q->gen = g_cl[i].gen; q->id = id; q->queued_ns = now_ns(); g_cl[i].pending++;
    pthread_mutex_lock(&g_lock); Req **t = &g_pending; while (*t) t = &(*t)->next; *t = q; pthread_mutex_unlock(&g_lock);
    return; }
  if (strcmp(type, "read")) { send_error(i, has_id, id, "unknown_type", type[0] ? (g_can_pause ? "this server knows read, pause and resume" : "this server knows only read") : "no type"); free(q); return; }
  if (!has_id) { send_error(i, 0, 0, "bad_request", "read needs an integer id"); free(q); return; }
  if (!has_ranges || !q->n) { send_error(i, 1, id, "bad_request", "read needs ranges: [[addr, len], ...], at least one"); free(q); return; }
  if (q->n > MAX_RANGES) { send_error(i, 1, id, "too_large", "more ranges than limits.max_ranges"); free(q); return; }
  uint64_t total = 0; for (uint32_t k = 0; k < q->n; k++) { if (!q->len[k]) { send_error(i, 1, id, "bad_request", "a range has length 0"); free(q); return; } total += q->len[k]; }
  if (total > MAX_READ_BYTES) { send_error(i, 1, id, "too_large", "the ranges add up to more than limits.max_read_bytes"); free(q); return; }
  if (g_cl[i].pending >= MAX_PENDING) { send_error(i, 1, id, "busy", "limits.max_pending reads already wait for a frame"); free(q); return; }
  q->data = malloc(total); if (!q->data) { send_error(i, 1, id, "busy", "out of memory"); free(q); return; }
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

static void accept_one(void) {
  int fd = accept4(g_listen, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK); if (fd < 0) return;
  struct ucred u; socklen_t ul = sizeof u;
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &ul) || (u.uid != geteuid() && u.uid != 0)) { close(fd); return; }   /* same user or root */
  int i; for (i = 0; i < MAX_CLIENTS && g_cl[i].fd >= 0; i++) {}
  if (i == MAX_CLIENTS) { static const char m[] = "{\"type\":\"error\",\"id\":null,\"code\":\"busy\",\"message\":\"limits.max_clients are connected\"}";
    Buf b = {0}; b_add(&b, m, sizeof m - 1);
    uint8_t h[4] = {(uint8_t)b.n, (uint8_t)(b.n >> 8), 0, 0}; (void)!send(fd, h, 4, MSG_NOSIGNAL | MSG_DONTWAIT); (void)!send(fd, b.p, b.n, MSG_NOSIGNAL | MSG_DONTWAIT); free(b.p); close(fd); return; }
  g_cl[i].fd = fd; send_hello(i);
  if (g_can_pause) {   /* the hold state now, so a client that connects while held knows it */
    Buf b = {0}; b_fmt(&b, "{\"type\":\"event\",\"name\":\"paused\",\"paused\":%s,\"time_ns\":%llu,\"cause\":\"connect\"}",
                       __atomic_load_n(&g_paused_seen, __ATOMIC_ACQUIRE) ? "true" : "false", (unsigned long long)now_ns());
    cl_queue(i, &b); free(b.p); }
  cl_flush(i); }

static void *server(void *u) {
  (void)u;
  for (;;) {
    struct pollfd p[MAX_CLIENTS + 2]; int idx[MAX_CLIENTS + 2], np = 0;
    p[np].fd = g_listen; p[np].events = POLLIN; idx[np++] = -1;
    p[np].fd = g_wake[0]; p[np].events = POLLIN; idx[np++] = -2;
    for (int i = 0; i < MAX_CLIENTS; i++) if (g_cl[i].fd >= 0) { p[np].fd = g_cl[i].fd; p[np].events = POLLIN | (g_cl[i].out_off < g_cl[i].out_n ? POLLOUT : 0); idx[np++] = i; }
    if (poll(p, (nfds_t)np, -1) < 0) { if (errno == EINTR) continue; return NULL; }
    for (int k = 0; k < np; k++) {
      if (!p[k].revents) continue;
      if (idx[k] == -1) accept_one();
      else if (idx[k] == -2) { char t[64]; while (read(g_wake[0], t, sizeof t) > 0) {}
        pthread_mutex_lock(&g_lock); Req *d = g_done; g_done = NULL; g_done_tail = &g_done; pthread_mutex_unlock(&g_lock);
        while (d) { Req *n = d->next; send_read(d); free(d->data); free(d->text); free(d); d = n; }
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
static void cleanup(void) { if (g_listen >= 0 && g_path[0]) unlink(g_path); }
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
int chk_module_load(const struct chk_runtime_info *info) {
  if (!info || info->abi_version < 1 || info->struct_size < sizeof(struct chk_runtime_info)) return 2;
  g_ri = info;
  g_can_pause = info->abi_version >= 2 && chk_hold != NULL;
  for (uint32_t k = 0; k < info->module_count; k++)   /* the game guard's offsets are Metroid Dread 2.1.0's */
    if (!strcmp(info->modules[k].name, "main") && !memcmp(info->modules[k].build_id, "\x64\x67\x61\xF6\x43\xAF\xEB\xB3", 8)) g_main = info->modules[k].base;
  { const char *m = getenv("CHK_PAUSE_MODE");
    if (m && *m && strcmp(m, "tap") && strcmp(m, "hold")) fprintf(stderr, "chk_socket: CHK_PAUSE_MODE=%s ignored (tap or hold)\n", m);
    else if (m && !strcmp(m, "hold")) g_tap_mode = 0; }
  g_chord = env_u64("CHK_PAUSE_BUTTONS", g_tap_mode ? 1u << 10 : 1u << 11, 0xFFFF);   /* + to tap, - to hold; 0: none (requests only) */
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
    b_str(&b, __atomic_load_n(&g_cause, __ATOMIC_ACQUIRE)); B_LIT(&b, "}");
    Req *e = event_req(&b); if (e) append(&dt, e); }
  Req *q = NULL; int wake = g_hold != NULL;
  if (!pthread_mutex_trylock(&g_lock)) { q = g_pending; g_pending = NULL; hand_over(g_hold); g_hold = NULL; pthread_mutex_unlock(&g_lock); }
  else wake = 0;
  { Req **t = &g_waiting; while (*t) t = &(*t)->next; *t = q; q = g_waiting; g_waiting = NULL; }   /* earlier first */
  Req **wt = &g_waiting; int reads = 0;
  unsigned gen = __atomic_load_n(&g_hold_gen, __ATOMIC_ACQUIRE);
  for (Req *r = q, *n; r; r = n) { n = r->next;
    if (r->kind == K_READ) { size_t off = 0; reads = 1;
      for (uint32_t k = 0; k < r->n; k++) { r->rc[k] = chk_guest_read(r->addr[k], r->data + off, r->len[k]); off += r->len[k]; }
      append(&dt, r); continue; }
    if ((r->kind == K_PAUSE) == (f->paused != 0) || r->hold_gen != gen) { r->paused_now = f->paused != 0; append(&dt, r); }
    else append(&wt, r); }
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
  static uint64_t prev, down_ns[16], own_t0, tap_until, tap_bits, latch; static int owning, fired, handed, need_release, was_want, was_held;
  static int32_t plx, ply, prx, pry;
  uint64_t cur = in->buttons, now = in->time_ns, pressed = cur & ~prev, released = prev & ~cur;
  for (int k = 0; k < 16; k++) { if (pressed >> k & 1) down_ns[k] = now; else if (!(cur >> k & 1)) down_ns[k] = 0; }
  int want = __atomic_load_n(&g_want, __ATOMIC_ACQUIRE);
  int menu = ov_is_open ? ov_is_open() != 0 : 0;
  uint64_t others = cur & ~g_chord & 0xFFFF;   /* any other button (the sticks do not count) */
  if (!want) {
    if (was_want) { latch |= cur; owning = 0; }   /* resumed: what is held now stays hidden until let go */
    /* the chord arms only on a press of its buttons alone, with the menu closed, and when the game would get it
       (not a skippable cutscene's hold -) */
    if (g_chord && !owning && (pressed & g_chord) && (in->game_buttons & pressed & g_chord)) {
      const char *busy = NULL;
      if (others || menu) glog("pause %s not armed: %s", g_tap_mode ? "tap" : "chord", menu ? "the menu is open" : "other buttons are held (to the game as usual)");
      else if (g_tap_mode && (busy = game_busy())) glog("pause tap not armed: %s (+ to the game)", busy);
      else { owning = 1; fired = 0; handed = 0; own_t0 = now; glog("pause %s armed (buttons 0x%llx)", g_tap_mode ? "tap" : "chord", (unsigned long long)g_chord); } }
    if (owning && !fired && !handed) {
      uint64_t ms = (now - own_t0) / 1000000ull;
      if (others || menu) {   /* another button (the menu's - and + among them): not a pause; the game gets it from now */
        owning = 0;
        glog("pause %s cancelled after %llu ms: %s (buttons 0x%llx go to the game)", g_tap_mode ? "tap" : "chord", (unsigned long long)ms,
             menu ? "the menu opened" : "another button was pressed", (unsigned long long)cur);
      } else if (g_tap_mode && !(cur & g_chord)) {
        owning = 0;
        if (now - own_t0 <= g_tap_ns) { need_release = 0; hold(1, "tap"); want = 1; glog("pause tap (%llu ms): holding the game", (unsigned long long)ms); }
        else { tap_bits = g_chord; tap_until = now + 120000000ull;   /* let go between the window's end and this poll */
          glog("pause tap: released after %llu ms, past the window: a press to the game", (unsigned long long)ms); }
      } else if (g_tap_mode && now - own_t0 > g_tap_ns) {
        handed = 1; glog("pause tap: held past %llu ms, a press to the game until release", (unsigned long long)(g_tap_ns / 1000000ull));
      } else if (!g_tap_mode && (cur & g_chord) == g_chord && now - own_t0 >= g_chord_ns) {
        fired = 1; need_release = 1; hold(1, "chord"); want = 1;
        glog("pause chord fired after %llu ms: holding the game", (unsigned long long)ms);
      } else if (!g_tap_mode && !(cur & g_chord)) {
        owning = 0; tap_bits = g_chord; tap_until = now + 120000000ull;
        glog("pause chord released after %llu ms: a press to the game", (unsigned long long)ms); } }
    if (handed && !(cur & g_chord)) { handed = 0; owning = 0; }
    else if (owning && !(cur & g_chord)) owning = 0;
  } else {
    if (!was_want && !owning) need_release = 0;   /* paused by a request: any new press counts */
    owning = 0;
    if (menu) { hold(0, "menu"); want = 0; latch |= cur; glog("the menu opened while the game was held: resumed"); }
    else if (need_release) { if (!(cur & (g_chord | g_resume))) need_release = 0; }
    else if (pressed & g_resume) { hold(0, "button"); want = 0; latch |= cur; glog("resume button: resumed"); } }
  was_want = want;
  uint64_t gb = in->game_buttons;
  if ((owning && !handed) || fired) gb &= ~g_chord;   /* handed: + held past the tap window goes to the game */
  if (fired && !(cur & g_chord)) fired = 0;
  if (tap_until && now < tap_until) gb |= tap_bits; else tap_until = 0;
  latch &= cur; gb &= ~latch;
  in->game_buttons = gb;
  int held = in->held || want;
  if (held) {   /* pad events: the whole state on entry, then each change */
    int moved = abs(in->lx - plx) >= STICK_STEP || abs(in->ly - ply) >= STICK_STEP || abs(in->rx - prx) >= STICK_STEP || abs(in->ry - pry) >= STICK_STEP;
    if (!was_held || pressed || released || moved) { pad_event(in, pressed, released, down_ns); plx = in->lx; ply = in->ly; prx = in->rx; pry = in->ry; } }
  was_held = held; prev = cur; }
