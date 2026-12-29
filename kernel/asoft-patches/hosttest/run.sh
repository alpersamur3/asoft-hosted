#!/bin/bash
# Builds and runs the host test in WSL (ASan + UBSan).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=/root/oneios-sync-1206/appstore-kernel/hosttest-bin
mkdir -p "$BIN"
cc -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-o "$BIN/test_service_addon" "$HERE/test_service_addon.c"
"$BIN/test_service_addon"
