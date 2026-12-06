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

No writes to guest memory, no guest calls, no network port. Without the folder the runtime loads nothing, logs
nothing, and none of the hold's code runs.
