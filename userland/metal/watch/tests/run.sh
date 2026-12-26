#!/bin/sh
# Host test of WatchVirtgpu.inc (and of stage-watch.py's two edits of the plug-in's failure lines against a sample).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${TMPDIR:-/tmp}/watch_virtgpu_test.$$
${CXX:-clang++} -std=c++17 -Wall -Wextra -Werror -o "$OUT" "$HERE/watch_virtgpu_test.cc" -ldl
"$OUT"; rm -f "$OUT"
