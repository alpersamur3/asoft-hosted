#!/bin/sh
# check-cachefile.sh XNUHOST KERNEL.KC MKCACHESET FIXPAGES [QEMU]: asoft-cache-file with the arm64 test kernel (tests/testkernel_cache.h) on the made-up image
# set of tests/mkcacheset.c: levels 0, 1 and 2, a full vm.max_map_count, an image cut short under a running task, and every way the table or the
# image can be wrong, where the engine must say why in one line and run as with 0. Prints one line per case.
X=$1; KC=$2; MK=$3; FP=$4; shift 4
D=$(dirname "$KC")/../testcache
rm -rf "$D"; mkdir -p "$D/set" "$D/data" && "$MK" "$D/set" && cp "$KC" "$D/set/kernel.kc" || exit 1
bad=0
# run NAME IMAGE_DIR BOOT_ARGS SETTINGS...: the engine's log in $D/NAME.log
run() {
  n=$1; i=$2; b=$3; shift 3
  rm -f "$D/data/data.img"
  timeout 180 $QEMU "$X" --mode bench --image "$i" --data "$D/data" --cpus 2 --ram 256M --display none --no-input --width 64 --height 64 \
    --set text-fixup=testcache,12cffc,1111111122222222,3333333344444444 "$@" --boot-args "testkernel-cachefile $b" > "$D/$n.log" 2>&1
}
# want NAME TEXT...: the test kernel's verdict and every TEXT (a grep pattern) are in the log
want() {
  n=$1; shift; ok=1; miss=
  grep -q 'CACHEFILE: ok' "$D/$n.log" || { ok=0; miss="the test kernel's ok"; }
  for t in "$@"; do grep -q -e "$t" "$D/$n.log" || { ok=0; miss="$miss | $t"; }; done
  if [ $ok = 1 ]; then echo "check-cachefile: $n: passed, $(grep -c 'CACHEFILE: pass' "$D/$n.log") checks"
  else echo "check-cachefile: $n: FAIL: missing: $miss"; grep -E 'CACHEFILE: FAIL|cache-file:|unasked' "$D/$n.log" | head -8 | cut -c1-260; bad=1; fi
}
QEMU="$*"
S="$D/set"
run off "$S" ""; want off 'CACHEFILE: level 0'
grep -q 'cache-file' "$D/off.log" && { echo "check-cachefile: off: FAIL: a cache-file line with the setting unset"; bad=1; }
run level0 "$S" "" --set asoft-cache-file=0; want level0 'CACHEFILE: level 0'
run level1 "$S" "" --set asoft-cache-file=1 --set unmap-skip=0; want level1 'CACHEFILE: level 1' 'cache-file: on (asoft-cache-file=1).*40 MiB, no text' 'CACHEFILE: race: .* 0 stale, 0 wrong'
run level2 "$S" "" --set asoft-cache-file=2 --set unmap-skip=0
want level2 'CACHEFILE: level 2' 'cache-file: on (asoft-cache-file=2)' '2 page(s) left out for this run' 'CACHEFILE: race: .* 0 stale, 0 wrong' 'shared region 2: slide 0x1c8c000' \
     'cache-file: since the start: .* given back to the kernel'
run level2skip "$S" "" --set asoft-cache-file=2; want level2skip 'CACHEFILE: level 2' 'CACHEFILE: race: .* 0 stale, 0 wrong'
run nodefer "$S" "" --set asoft-cache-file=2 --set unmap-skip=0 --set map-defer=0; want nodefer 'CACHEFILE: level 2' 'CACHEFILE: race: .* 0 stale, 0 wrong'
XNUHOST_TEST_CACHE_ENOMEM=1; export XNUHOST_TEST_CACHE_ENOMEM
run enomem "$S" "cachefile-enomem" --set asoft-cache-file=2; want enomem 'pass ENOMEM: all of the' 'pass ENOMEM: and both' 'all mappings dropped at ENOMEM [1-9]'
unset XNUHOST_TEST_CACHE_ENOMEM
run nopac "$S" "" --set asoft-cache-file=2 --set depac=on; want nopac 'CACHEFILE: level 1' 'text stays with the kernel'
# x1: a table made for the plain fixup gives no text; one made for the x1 fixup does; that one gives no text without x1
run x1plain "$S" "" --set asoft-cache-file=2 --set x1=on; want x1plain 'CACHEFILE: level 1' 'was made for text fixup 0, this run' '40 MiB, no text'
mkdir -p "$D/x1" && cp "$S"/* "$D/x1/" && "$MK" --fixup "$("$FP" "$KC" - x1 < /dev/null | sed -n 's/^id //p')" "$D/x1"
run x1 "$D/x1" "" --set asoft-cache-file=2 --set x1=on --set unmap-skip=0; want x1 'CACHEFILE: level 2' 'cache-file: on (asoft-cache-file=2)' 'CACHEFILE: race: .* 0 stale, 0 wrong'
run x1off "$D/x1" "" --set asoft-cache-file=2; want x1off 'CACHEFILE: level 1' 'this run.s is 0:' '40 MiB, no text'
# the image is cut to 1 MiB while a task has it mapped
mkdir -p "$D/cut" && cp "$S"/* "$D/cut/"
run cut "$D/cut" "cachefile-cut" --set asoft-cache-file=2 & pid=$!
k=0; while [ $k -lt 1700 ] && ! grep -q 'cut the image now' "$D/cut.log" 2>/dev/null; do sleep 0.1; k=$((k + 1)); done
truncate -s 1M "$D/cut/systemos.img"; wait $pid
want cut 'pass the image was cut short' 'could not read the image at .*SIGBUS' 'is 1048576 bytes'
# the kernel is a link into another directory (as in the app): the table beside its target is found
mkdir -p "$D/link" "$D/target" && cp "$S"/* "$D/link/" && mv "$D/link/kernel.kc" "$D/link/kernel.kc.cachetab" "$D/target/" && ln -s "$(cd "$D/target" && pwd)/kernel.kc" "$D/link/kernel.kc"
run link "$D/link" "" --set asoft-cache-file=2 --set unmap-skip=0; want link 'CACHEFILE: level 2' 'cache-file: the kernel is a link: table .*target/kernel.kc.cachetab' 'cache-file: on (asoft-cache-file=2)'
# what must turn it off, with the reason
off() { want "$1" 'CACHEFILE: level 0' "cache-file: off: $2"; }
mkdir -p "$D/w"
fresh() { rm -rf "$D/w"; mkdir -p "$D/w"; cp "$S"/* "$D/w/"; }
fresh; rm "$D/w/kernel.kc.cachetab"; run notable "$D/w" "" --set asoft-cache-file=2; off notable 'no table: .*No such file'
fresh; sed -i 's/^cache-uuid 0001/cache-uuid 0101/' "$D/w/kernel.kc.cachetab"; run damaged "$D/w" "" --set asoft-cache-file=2; off damaged '.*damaged'
fresh; head -c 300 "$S/kernel.kc.cachetab" > "$D/w/kernel.kc.cachetab"; run short "$D/w" "" --set asoft-cache-file=2; off short '.*\(broken line\|not complete\|cannot be read\)'
# another image: one byte differs, and its hash list and manifest are its own
fresh; "$MK" --other "$D/w" && cp "$S/kernel.kc.cachetab" "$D/w/"; run otherimage "$D/w" "" --set asoft-cache-file=2; off otherimage 'the image is not the one the table was made from'
# no manifest: nothing says which image this is
fresh; rm "$D/w/manifest.json"; run nomanifest "$D/w" "" --set asoft-cache-file=2; off nomanifest '.*no chunk hash list'
# a byte of the image changed, the hash list not: the chunk fails its check, for the guest's disk and for the tasks alike
fresh; printf 'X' | dd of="$D/w/systemos.img" bs=1 seek=11276300 conv=notrunc 2>/dev/null; run changed "$D/w" "" --set asoft-cache-file=2
if grep -q 'FAIL the guest reads the image through its disk' "$D/changed.log" && ! grep -q 'pass read-only data: served from the image' "$D/changed.log"; then
  echo "check-cachefile: changed: passed (a chunk that fails its hash is served by nobody)"
else echo "check-cachefile: changed: FAIL"; grep CACHEFILE "$D/changed.log" | head -8; bad=1; fi
grep -h 'CACHEFILE: race' "$D"/level*.log "$D/nodefer.log" | sed 's/.*guest *//'
grep -h 'cache-file: since' "$D/level2.log" | tail -1 | cut -c1-600
rm -rf "$D/w" "$D/cut"
[ $bad = 0 ] && echo "check-cachefile: all passed"
exit $bad
