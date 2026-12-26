#!/bin/bash
# Builds asoft_timezone() (0160) out of the patch with stub kernel calls and checks what it links, for good and bad zone ids.
set -e
HERE=$(cd "$(dirname "$0")" && pwd); P=$HERE/../../asoft-patches/0160-timezone-link.patch; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
awk '/^\+static void$/{f=1} f&&/^\+/{print substr($0,2)} /^\+asoft_timezone/{seen=1} /^\+}$/{if(f&&seen){exit}}' "$P" > "$T/fn.c"
cp "$HERE/t.c" "$T/t.c"
gcc -Wall -Wextra -Wno-unused-parameter -o "$T/t" "$T/t.c" -I"$T"
"$T/t" > "$T/out.txt"
check() { grep -qF -- "$1" "$T/out.txt" || { echo "FAIL: $1"; cat "$T/out.txt"; exit 1; }; }
check "[Europe/Istanbul] asoft-timezone: Europe/Istanbul linked"
check "target=/var/db/timezone/zoneinfo/America/Argentina/Buenos_Aires"
check "[Etc/GMT+3] asoft-timezone: Etc/GMT+3 linked"
[ "$(grep -c 'not changed (a bad id)' "$T/out.txt")" = 5 ] || { echo "FAIL: five bad ids expected"; cat "$T/out.txt"; exit 1; }
check "not changed (16 at unlink)"
check "not changed (17 at symlink)"
grep -A1 '^\[(none)\]' "$T/out.txt" | grep -q 'calls=0' || { echo "FAIL: no boot argument must touch nothing"; exit 1; }
echo "asoft-timezone: ok"
