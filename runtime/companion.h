/* SPDX-License-Identifier: Apache-2.0
   Copyright 2026 Simon W. Jackson

   Companion hook, layer 0 (draft 0: every name may change). A small, game-agnostic C ABI between the runtime and one
   optional companion module (a shared library in <data root>/companion/). The runtime calls chk_frame once per game
   frame; the module may read guest memory with chk_guest_read and learn what it runs in with chk_runtime_info.
   ABI 2 adds the hold: the module may ask the runtime to hold the game (chk_hold) and may see and filter the
   controller (chk_input). ABI 3 adds bounded writes (chk_guest_write), calls of game functions on the main thread
   inside chk_frame (chk_guest_call, chk_guest_scratch) and the overlay's look (chk_overlay_set). No drawing of its
   own, no network port.

   A build without a module behaves as if the hook were absent: chk_frame has an empty weak default, and the runtime
   loads nothing unless <data root>/companion/ exists.

   This header is the whole contract. It includes only <stdint.h> and <stddef.h>, so a module can be built without
   the runtime's sources. */
#ifndef CHK_COMPANION_H
#define CHK_COMPANION_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The ABI version. Structs carry struct_size and only grow at the end; a field is never removed or reused. A module
   that needs a newer ABI refuses to load (chk_module_load). */
#define CHK_ABI_VERSION 3

struct chk_runtime_info;

/* ---------------------------------------------------------------- the runtime calls these (a module defines them) */

struct chk_frame_info {
  uint32_t struct_size;          /* sizeof(struct chk_frame_info) of the runtime */
  uint32_t paused;               /* 1 while the runtime holds the game (chk_hold): the call comes from the hold loop,
                                    about every 16.7 ms, frame does not move and presents_since_last is 0. 0 otherwise.
                                    (The game's own pause menu is game state, not a runtime fact.) */
  uint64_t frame;                /* the runtime's count of presented images, this one included. Counts every present,
                                    so it jumps where other threads presented (see presents_since_last) */
  uint64_t time_ns;              /* monotonic clock (CLOCK_MONOTONIC on Linux) when chk_frame was called */
  uint64_t presents_since_last;  /* images presented since the previous chk_frame call, this one included: 1 in steady
                                    play. Above 1: other threads presented in between (loading screens), so the game's
                                    main loop did not run its frame; 0 only on the first call. A long time_ns gap with
                                    presents_since_last == 1 is a stall, not a load */
};

/* Called once per game frame on the game's main thread, at the end of its present: after the game's update and
   render for this frame, after the frame pacing wait, before the next frame's update. At that point the main thread
   writes no guest memory. Other guest threads and the runtime's own threads still run (see the contract for the list
   in this runtime); data they write is not consistent here.
   Not called for images that another thread presents (Metroid Dread's loading screens).
   Budget: the game waits for it. Keep it under 1 ms. A module that blocks stalls the game. */
void chk_frame(const struct chk_frame_info *info);

/* Optional. Called once on the runtime's start-up thread, after the module is loaded and before the game starts.
   Return 0 to stay loaded; anything else unloads the module (for example, info->abi_version is too old, or the game
   is not one the module knows). */
int chk_module_load(const struct chk_runtime_info *info);

/* ABI 2. The controller, as the player holds it, and what the game gets. */
struct chk_input {
  uint32_t struct_size;          /* sizeof(struct chk_input) of the runtime */
  uint32_t held;                 /* 1 while the runtime holds the game, or a hold is asked for (the game gets neutral
                                    input only once it is held) */
  uint64_t time_ns;              /* monotonic clock of this poll */
  uint64_t buttons;              /* the physical controller, Switch npad bits: 0 A, 1 B, 2 X, 3 Y, 4 L stick, 5 R stick,
                                    6 L, 7 R, 8 ZL, 9 ZR, 10 +, 11 -, 12 left, 13 up, 14 right, 15 down. Before the
                                    player's button remap; no keyboard; never Home */
  int32_t lx, ly, rx, ry;        /* the sticks, -32768..32767, y up */
  uint64_t game_buttons;         /* in/out: what the game gets this poll (after remap and the runtime's own filters).
                                    The module may clear or set bits */
  int32_t game_lx, game_ly, game_rx, game_ry;   /* in/out: the game's sticks */
};
/* Optional (ABI 2). Called on the runtime's input thread at every controller poll (60 Hz, up to ~250 Hz above a
   60 FPS cap), from load to exit. Fast and non-blocking. While held, the runtime gives the game neutral input
   whatever the module sets. */
void chk_input(struct chk_input *in);

/* ---------------------------------------------------------------- the runtime offers these */

struct chk_module_base {
  const char *name;              /* "rtld", "main", "subsdk0", "sdk", ... */
  uint64_t base;                 /* guest address of the module's start */
  uint64_t size;                 /* bytes */
  uint8_t build_id[32];          /* the module's build id (the first 8 bytes are the usual short form) */
};

struct chk_runtime_info {
  uint32_t struct_size;          /* sizeof(struct chk_runtime_info) of the runtime */
  uint32_t abi_version;          /* CHK_ABI_VERSION of the runtime */
  const char *runtime_name;      /* "SwitchRecomp" */
  const char *runtime_version;   /* the build's version string, or "unknown" */
  const char *game_title;        /* the game's name as the runtime knows it, or "" */
  uint64_t title_id;             /* the guest title id, e.g. 0x010093801237C000 */
  uint8_t build_id[32];          /* the main module's build id; all zero when there is none */
  uint64_t guest_base;           /* host address of guest address 0 (guest address a is host guest_base + a). Reading
                                    through it can fault: use chk_guest_read */
  uint64_t guest_size;           /* size of the guest address space in bytes */
  uint32_t module_count;
  const struct chk_module_base *modules;   /* module_count entries, in load order */
};

/* The runtime's description of itself and the game. Valid from chk_module_load on, for the life of the process. Any
   thread. */
const struct chk_runtime_info *chk_runtime_info(void);

#define CHK_READ_MAX (16u << 20)   /* the largest single chk_guest_read, in bytes */
enum {
  CHK_OK = 0,
  CHK_ERR_ARGS = -1,             /* buf is NULL, or n > CHK_READ_MAX */
  CHK_ERR_UNMAPPED = -2,         /* some byte of [addr, addr+n) is not readable guest memory; buf is unspecified */
  CHK_ERR_PLATFORM = -3,         /* the platform cannot read safely (draft 0: only Linux can) */
  CHK_ERR_STATE = -4,            /* ABI 3: not allowed here (chk_guest_call outside chk_frame, or not the main thread) */
};

/* Copies n bytes of guest memory at guest address addr into buf. Never faults: the runtime checks the range against
   its mapped guest memory and copies with a call that reports a bad address instead of crashing. Any thread; only
   reads made inside chk_frame are frame-consistent. Returns CHK_OK or a CHK_ERR_* value. */
int chk_guest_read(uint64_t addr, void *buf, size_t n);

/* ABI 2. Asks the runtime to hold the game (on = 1) or let it go on (on = 0). Any thread; returns at once.
   The hold starts at the end of the main thread's next frame (that frame is presented with the runtime's PAUSE
   overlay, so the picture that stays on screen is the held one) and from then on: the main thread waits at frame
   end, the guest clock stops, the audio fades out over 5 ms and the voices stop, the game gets neutral input.
   chk_frame keeps being called with paused = 1. On release the clock runs on from where it stopped. */
void chk_hold(int on);

/* ---------------------------------------------------------------- ABI 3: writes, game calls, the overlay's look */

/* Copies n bytes from buf into guest memory at guest address addr. Never faults: every byte must be in guest memory
   the runtime has mapped readable and writable, else nothing is written (CHK_ERR_UNMAPPED). Any thread, but only
   writes made inside chk_frame (the main thread at frame end) are safe from tearing against the game's main loop.
   Returns CHK_OK or a CHK_ERR_* value. */
int chk_guest_write(uint64_t addr, const void *buf, size_t n);

/* A call of a guest function on the game's main thread. */
struct chk_call {
  uint32_t struct_size;          /* sizeof(struct chk_call) of the module */
  uint32_t reserved;
  uint64_t fn;                   /* guest address of the function */
  uint64_t x[8];                 /* x0..x7, the integer and pointer arguments (AAPCS64) */
  uint64_t v[8];                 /* v0..v7 low 64 bits, the float arguments: a float is its 32 bits in the low half */
  uint64_t ret_x0;               /* out: x0 after the return */
  uint64_t ret_v0;               /* out: v0's low 64 bits after the return */
};
/* Runs the guest function c->fn to its return, on the game's main thread, inside chk_frame only (CHK_ERR_STATE
   elsewhere). The thread's registers, its IPC message buffer and its stack above the call are as they were after
   the return; the call's stack lies below chk_guest_scratch's area. The function runs like game code: it may take
   locks, wait, or never return, and what it changes is the game's state. A module calls only functions it knows. */
int chk_guest_call(struct chk_call *c);

/* n bytes of guest memory on the main thread's stack (16-byte aligned), for a chk_guest_call's in and out data.
   Inside chk_frame only; valid until chk_frame returns. 0 when outside chk_frame or the 16 KiB area is used up. */
uint64_t chk_guest_scratch(size_t n);

/* The PAUSE overlay's look (ABI 2 draws it with fixed values). Any thread; the runtime copies what it needs. */
struct chk_overlay {
  uint32_t struct_size;          /* sizeof(struct chk_overlay) of the module */
  uint32_t dim;                  /* black over the held frame, alpha 0..255 (ABI 2: 89, about 35 %) */
  uint32_t text;                 /* 1: draw the runtime's PAUSE text when there is no image */
  uint32_t w, h;                 /* the image's size in pixels; 0 = no image */
  const uint8_t *rgba;           /* w*h*4 bytes, straight (not premultiplied) alpha, top row first; drawn from the menu's font atlas */
  float height;                  /* the image's height as a fraction of the window's height; 0 = h * window/1080 */
  /* ABI 3, added with any-screen (2026-12-07): a short note, drawn from the menu's font atlas (never a texture of its
     own): while held, centred under PAUSE; otherwise in a box in the window's bottom-right corner, over the game.
     UTF-8, lines split by '\n', at most CHK_OVERLAY_NOTE_MAX bytes (longer is cut). NULL or "" = no note. Every
     call sets it, so a call without one clears it. A module uses it for a pairing code */
  const char *note;
};
#define CHK_OVERLAY_NOTE_MAX 160
#define CHK_OVERLAY_NOTE 1       /* chk_overlay_set's answer when the runtime reads note (any-screen and later) */
/* Sets the overlay's look for every later hold. The first image set stays for the process (a later image is
   ignored); dim, text and note change at any time. Returns CHK_OVERLAY_NOTE when the runtime draws note (a runtime
   before any-screen ignores the field and returns CHK_OK), or CHK_ERR_ARGS for a bad size. A struct of the size
   before note (struct_size up to height) is still taken. */
int chk_overlay_set(const struct chk_overlay *o);

/* ABI 3, added with any-screen (2026-12-07): a strided gather. Copies count elements of elem bytes, the k-th from
   guest address addr + k * stride, into out back to back (count * elem bytes). Every byte from addr to the last
   element's end must be guest memory mapped readable, else nothing is copied (CHK_ERR_UNMAPPED). The runtime holds
   its memory-map lock while it copies, so the range cannot be unmapped meanwhile; it copies with plain loads, which
   is why it is much faster than chk_guest_read of the span (the minimap grid, 195,000 cells 72 bytes apart: about
   0.5 ms cold on aka against 2.6 ms). elem 1..16, count 1..CHK_GATHER_MAX_COUNT, stride >= elem, the span at most
   CHK_READ_MAX bytes, else CHK_ERR_ARGS. The count limit bounds how long one call holds the lock: 65,000 cells 72 bytes
   apart took about 215 us median, 255 us p95 cold on aka; a module splits larger gathers. Any thread; only gathers
   made inside chk_frame are frame-consistent. */
#define CHK_GATHER_MAX_COUNT 65000u
int chk_guest_gather(uint64_t addr, uint32_t elem, uint64_t stride, uint32_t count, void *out);

/* ABI 3 (added with dualpause3): during a hold the game's audio stops, except voices that start within ms (at most
   2000) after this call: the module calls it right before it asks the game to play a sound of its own (a UI sound).
   Any thread. Without a hold it has no effect. */
void chk_audio_allow(uint32_t ms);

/* ABI 3 (added with dualpause4): one of the game's own sounds, played by the runtime during a hold (the game's sound
   system waits while held). name: a wave sound of the game's sound archive, e.g. "hud_hud_select_wav"; the runtime
   loads and decodes it from the game's files on a thread of its own the first time. play = 0 only loads it. A play
   asked when the game is not held, or more than 250 ms before the sound is loaded, is dropped. Any thread. */
void chk_ui_sound(const char *name, int play);

/* ABI 3 (added with dualpause4): a short rumble pulse of the module's own on the player's controller, on top of the
   game's rumble, also while the game is held: count pulses of on_ms (at most 500) at low/high motor amplitude 0..1,
   gap_ms apart (count 1..4), scaled by the runtime's [Input] rumble. Returns CHK_OK when a pad with motors plays it,
   1 when the pad has none (it is not played), 2 when [Input] rumble is 0, CHK_ERR_ARGS for bad values. Any thread.
   The module checks the game's own rumble option itself. */
int chk_rumble(float low, float high, uint32_t on_ms, uint32_t gap_ms, uint32_t count);

/* ABI 3 (added with dualpause5): cb(pc, x0..x3, ctx) runs before the guest function at pc each time it is called
   through the dispatch table (indirect calls: function pointers, virtual calls, signals), on the caller's thread; then
   the function runs unchanged. Direct calls from generated code are not seen. Keep cb tiny: it is on the game's path.
   Up to 8 hooks, set at load (chk_module_load) or later. CHK_OK, CHK_ERR_ARGS (no recompiled function at pc),
   CHK_ERR_STATE (no room). */
int chk_hook(uint64_t pc, void (*cb)(uint64_t pc, const uint64_t *x, void *ctx), void *ctx);

#ifdef __cplusplus
}
#endif
#endif
