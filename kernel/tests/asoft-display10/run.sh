#!/bin/bash
# Host test of 0162's 10-bit packed conversion and the refused-surface line: the two regions are cut out of OneiOSDisplay.cpp.
set -e
HERE=$(cd "$(dirname "$0")" && pwd); SRC=$HERE/../../hosted-patches/display/OneiOSDisplay.cpp; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
awk '/^\/\/ begin asoft-(refused|packed10)/{f=1} f{print} /^\/\/ end asoft-(refused|packed10)/{f=0}' "$SRC" > "$T/region.c"
cp "$HERE/t.c" "$T/t.c"
gcc -Wall -Wextra -Werror -Wno-unused-function -x c++ -I"$T" -o "$T/t" "$T/t.c"
"$T/t" | tee "$T/out.txt"
grep -qx ok "$T/out.txt"
echo "asoft-display10: ok"
