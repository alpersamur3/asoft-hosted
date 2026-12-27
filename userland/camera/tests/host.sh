#!/bin/bash
# Host tests of the capture plug-in (CI runs every executable */tests/host.sh): the reader, run against stand-ins
# for /dev/oneios-camera; the picture's turn, crop and scale; who holds the camera and when; and on a Mac the device
# itself against macOS's CMCapture (tests/host-mac.sh). The iOS build is build.sh.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
out=$(mktemp)
trap 'rm -f "$out"' EXIT
cc=("${CC:-cc}" -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -I. -I../../drivers/camera)
"${cc[@]}" -fsanitize=address,undefined oneios_camera_reader.c tests/test_reader.c -o "$out"
"$out"
"${cc[@]}" -fsanitize=address,undefined oneios_camera_picture.c tests/test_picture.c -o "$out"
"$out"
"${cc[@]}" -fsanitize=thread -pthread -DFEED_QUIET_MS=60 -DFEED_BLACK_MS=20 -DFEED_RETRY_MS=50 oneios_camera_feed.c tests/test_feed.c -o "$out"
fixed=(setarch "$(uname -m)" -R)                                # ThreadSanitizer wants the usual addresses
"${fixed[@]}" true 2>/dev/null || fixed=()
${fixed[@]+"${fixed[@]}"} "$out"
tests/host-mac.sh 2>/dev/null | tail -1
