<!-- SPDX-License-Identifier: Apache-2.0 -->
# Companion hook (draft 0: every name may change)

A small, game-agnostic way for a second-screen companion to read game state from the running game, without root,
ptrace or reading `/proc/<pid>/mem`.

| Layer | What | Where |
|---|---|---|
| 0 | In-process C ABI: `chk_frame` once per game frame on the main thread, `chk_runtime_info`, `chk_guest_read` (bounded, never faults). One module, loaded from `<data root>/companion/` only when that folder exists | `runtime/companion.h` (the contract), `runtime/companion.c` |
| 1 | A module that serves batched guest reads on a same-user Unix socket, answered at the next `chk_frame` with that frame's number | `companion/chk_socket.c` |

Use layer 1: run `companion/build.sh`, copy `chk_socket.so` into `Metroid Dread_data/companion/`, start the game. The
socket is `$XDG_RUNTIME_DIR/SwitchRecomp/<title id>.sock`. Linux only.

No writes, no guest calls, no network port. Without the folder the runtime loads nothing and logs nothing.
