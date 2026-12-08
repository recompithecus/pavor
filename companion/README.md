<!-- SPDX-License-Identifier: Apache-2.0 -->
# Companion hook (draft 1: every name may change)

A small, game-agnostic way for a second-screen companion to read game state from the running game, without root,
ptrace or reading `/proc/<pid>/mem`, and (draft 1) to pause the game for a second screen.

| Layer | What | Where |
|---|---|---|
| 0 | In-process C ABI: `chk_frame` once per game frame on the main thread, `chk_runtime_info`, `chk_guest_read` (bounded, never faults). ABI 2: `chk_hold` (hold the game at frame end) and the optional `chk_input` (see and filter the controller). One module, loaded from `<data root>/companion/` only when that folder exists | `runtime/companion.h` (the contract), `runtime/companion.c` |
| 1 | A module that serves batched guest reads on a Unix socket of the same user (and root), answered at the next `chk_frame` with that frame's number. Draft 1: `pause` and `resume` requests, a controller chord, `paused` and `pad` events | `companion/chk_socket.c` |

Use layer 1: run `companion/build.sh`, copy `chk_socket.so` into `Metroid Dread_data/companion/`, start the game. The
socket is `$XDG_RUNTIME_DIR/SwitchRecomp/<title id>.sock`. Linux only.

## The hold (draft 1)

While a module holds the game, the main thread waits at the end of its frame, the guest clock stops, the audio fades
out over 5 ms and its voices stop, the game gets neutral input, and the last frame stays on screen, dimmed a little
with PAUSE in the middle (the in-game menu's ImGui pass). On release the clock runs on from where it stopped.

`chk_socket` holds the game on a `pause` request or when − is held for 0.5 s (the game never sees that −; a shorter
press reaches it on release as a 120 ms press). While held, B or − resumes (a new press, after the − that paused is
let go), and so does a `resume` request. Environment: `CHK_PAUSE_BUTTONS` (npad bit mask, default `0x800` = −; `0`
turns the chord off), `CHK_PAUSE_HOLD_MS` (default 500), `CHK_RESUME_BUTTONS` (default `0x802` = B or −; `0` = only
requests resume).

Draft 1 itself writes no guest memory and calls no game code; draft 2 adds both (runtime ABI 3: options, markers, the
HUD). Draft 3 adds a TCP port on 127.0.0.1 only (never a LAN address; `tcp = off` turns it off), below. Without the
folder the runtime loads nothing, logs nothing, and none of the hold's code runs.

## Draft 3: any screen (proto 0, `proto_minor` 3)

Additive: a draft-0/1/2 client on the Unix socket works unchanged (its `hello` gains `proto_minor`, `auth_required:
false` and caps; it never sees the rest).

| What | How |
|---|---|
| TCP | the same framing and messages on `127.0.0.1` only, port `tcp_port` (default 47213), `tcp = on`/`off` in `chk_socket.ini`. Never a LAN address. A port in use: no TCP, the Unix socket as before. Caps `tcp` |
| Auth | a TCP client's `hello` says `auth_required: true`; until it authenticates it may send only `auth`, `pair_begin` and `pair` (anything else: error `unauthorized`, the connection stays open), and gets no events. 5 bad tokens on one TCP connection close it, and so do 10 s from connect without a successful `auth` or `pair` (error `unauthorized`, then the close). Unix clients stay trusted by `SO_PEERCRED` |
| Pairing (caps `pairing`) | the module is the authority. `pair_begin` shows a 6-digit code in the game's overlay for 120 s, with a second line: its optional `note` (printable ASCII, at most 40 characters; the bridge sends `cert` and its certificate fingerprint's first 16 hex digits), else the client's name (`chk_overlay_set`'s `note`, drawn from the font atlas: under PAUSE while held, a box in the bottom-right corner otherwise); `pair` with it answers a token (32 random bytes, base64url, sent once) and its `token_id`. `pairs.json` beside the module keeps only `sha256(token)`, the `token_id`, the client's name and the times (mode 0600, written to a temporary file and renamed). 5 wrong codes (counted across codes) void the code and lock `pair` and `pair_begin` for 60 s. `unpair` (revokes, and closes that token's TCP sessions) and `pairs` (lists) are for Unix clients only. Errors `unauthorized`, `locked` (with `retry_in`, seconds), `bad_code` (with `tries_left`; the last one also `retry_in`), `expired`. Pairing needs a runtime whose `chk_overlay_set` answers `CHK_OVERLAY_NOTE`; without one, tokens paired earlier still `auth` |
| Strided reads (caps `strided`) | a `read` may carry `strided: [{addr, elem, count, stride, if_changed?}]`, gathered in the same frame as its ranges by the runtime's `chk_guest_gather`, answered as `strided: [{ok, hash, data}]` with the xxh64 (seed 0, 16 hex digits) of the gathered bytes; with `if_changed` equal to it, `{ok, hash, unchanged: true}` and no data. Each entry's `count` is at most 65,000 (`limits.max_strided_count`, enforced; `limits.strided_hint_count` has the same value): the largest count whose gather stayed under about 300 µs cold on aka, so one gather holds the runtime's memory-map lock no longer; a client splits the fog grid into 3 entries, or 3 reads on consecutive frames. Other limits (also in `hello.limits`): elem 1–16, `count × elem` ≤ 1 MiB, span ≤ 16 MiB, 8 entries, ranges and entries ≤ 2 MiB together. The game thread only gathers; the server thread hashes and encodes |
| Test-only environment | `CHK_PAIR_CODE_MS`, `CHK_PAIR_LOCK_MS`, `CHK_TCP_AUTH_MS` (other times). A test build (`-DCHK_SOCKET_TEST`, never shipped) also prints each pairing code to stderr |
