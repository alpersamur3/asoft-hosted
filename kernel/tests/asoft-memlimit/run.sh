#!/bin/bash
# Host test of 0161's argument reader and limit floor: the two pieces are cut out of the patch and built with stubs.
set -e
HERE=$(cd "$(dirname "$0")" && pwd); P=$HERE/../../asoft-patches/0161-asoft-memlimit.patch; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
awk '/^\+#define ASOFT_MEMLIMIT_ENTRIES/{f=1} /^\+#define ASOFT_MEMTRACK_ENTRIES/{f=0} f&&/^\+/{print substr($0,2)}' "$P" > "$T/region.c"
awk '/^\+asoft_memlimit_raise\(/{f=1; print "static void"} f&&/^\+/{print substr($0,2)} f&&/^\+}$/{exit}' "$P" > "$T/raise.c"
# 0165's wildcard floor: the function's new text, its first lines (before the patch's hunk) written here
P5=$HERE/../../asoft-patches/0165-asoft-memlimit-all.patch
{ printf 'static void\nasoft_memlimit_floor_locked(proc_t p)\n{\n\tasoft_memlimit_load();\n\tif (asoft_memlimit_count == 0) {\n'
  awk '/^@@ -434/{f=1; next} f&&!/^-/{print substr($0,2)} f&&/^[ +]}$/{exit}' "$P5"; } > "$T/floor.c"
cp "$HERE/t.c" "$T/t.c"
gcc -Wall -Wextra -Werror -Wno-unused-function -I"$T" -o "$T/t" "$T/t.c"
"$T/t" > "$T/out.txt"
need() { grep -qF -- "$1" "$T/out.txt" || { echo "FAIL: $1"; cat "$T/out.txt"; exit 1; }; }
need '<backboardd:900> -> 1: backboardd=900'
need '<backboardd:900,ClockFace:400> -> 2: backboardd=900 ClockFace=400'
need '<> -> 0:'
need '<a:5,,b:6> -> 2: a=5 b=6'
need '<a:5,bad,b:6> -> 2: a=5 b=6'
need '<a:65536> -> 1: a=65536'
need '<a:65537> -> 0:'
need '<a:0> -> 0:'
need '<a:99999999999999999999> -> 0:'
need '<averyveryverylongprocessname:5> -> 0:'
need '<a:1,b:2,c:3,d:4,e:5,f:6,g:7,h:8,i:9> -> 8:'
need 'limit 300 floor 900 -> 900'
need 'limit 1000 floor 900 -> 1000'
need 'limit -1 floor 900 -> -1'
need 'limit 0 floor 900 -> 0'
need 'limit 1 floor 900 -> 900'
need '<*:96,backboardd:900> -> 2: *=96 backboardd=900'
need 'floor for a daemon with *:96 and backboardd:900: active 7 -> 96 inactive 7 -> 96'
need 'floor for backboardd with *:96 and backboardd:900: active 300 -> 900 inactive 5000 -> 5000'
need 'floor for a widget with *:96 only: active 30 -> 96 inactive -1 -> -1'
need 'floor for no argument: active 7 -> 7 inactive 7 -> 7'
need 'tracked: backboardd'
[ "$(grep -c 'ignored' "$T/out.txt")" -ge 11 ] || { echo "FAIL: malformed entries must each say so"; cat "$T/out.txt"; exit 1; }
echo "asoft-memlimit: ok"
