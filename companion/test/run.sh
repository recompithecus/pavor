#!/usr/bin/env bash
# chk_socket's test without the game: builds the module and the stand-in runtime, runs it in a fresh folder.
#   companion/test/run.sh            (needs cc; on NixOS: nix-shell -p gcc --run companion/test/run.sh)
# Draft 3: TCP on a free 127.0.0.1 port (never the default 47213, which a running game may hold), and short pairing
# times (code 3 s, lock 1.5 s) so the expiry and the lockout run in seconds.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
d=$(mktemp -d); trap 'rm -rf "$d"' EXIT
chmod 0750 "$d"
cc -O2 -Wall -Wextra -Werror -shared -fPIC -pthread "$here/../chk_socket.c" -o "$d/chk_socket.so"
cc -O2 -Wall -rdynamic "$here/chk_socket_test.c" -ldl -lpthread -o "$d/chk_socket_test"
port=$(( 20000 + RANDOM % 20000 ))
printf 'overlay_dim = 60   # %% black\noverlay_image = none.pam\nhide_hud = 1\ntcp = on\ntcp_port = %d\n' "$port" > "$d/chk_socket.ini"
env -u XDG_RUNTIME_DIR CHK_TEST_TCP_PORT="$port" CHK_PAIR_CODE_MS=3000 CHK_PAIR_LOCK_MS=1500 "$d/chk_socket_test" "$d"
