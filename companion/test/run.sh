#!/usr/bin/env bash
# chk_socket's test without the game: builds the module and the stand-in runtime, runs it in a fresh folder.
#   companion/test/run.sh            (needs cc; on NixOS: nix-shell -p gcc --run companion/test/run.sh)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
d=$(mktemp -d); trap 'rm -rf "$d"' EXIT
chmod 0750 "$d"
cc -O2 -Wall -Wextra -Werror -shared -fPIC -pthread "$here/../chk_socket.c" -o "$d/chk_socket.so"
cc -O2 -Wall -rdynamic "$here/chk_socket_test.c" -ldl -lpthread -o "$d/chk_socket_test"
printf 'overlay_dim = 60   # %% black\noverlay_image = none.pam\nhide_hud = 1\n' > "$d/chk_socket.ini"
env -u XDG_RUNTIME_DIR "$d/chk_socket_test" "$d"
