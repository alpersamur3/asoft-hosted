#!/bin/bash
# Kernel for an iOS 16 userland: compile my objects (and the controls) from compile records in my overlay, relink as link3.sh "kc" does.
#   flock /root/asoft-build.lock /root/asoft-ios16/scripts/ns.sh /root/asoft-ios16/scripts/build.sh [compile|link|all]
set -uo pipefail
PHASE=${1:-all}
M=/root/asoft-ios16
SRC=/root/work/i16derive/src
SB=/root/asoft-watch/src/b
A9=/root/oneios-sync-1206/appstore-kernel
W=/root/work/oneios/out/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted
T=/root/work/oneios/out/toolchain
O=$W/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
X=$W/tree/.cache/xnu-work
LOWT=/root/asoft-kernel-nopc/orig/kernel-hosted-pc/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree
LOWO=$LOWT/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837
export UNIXNU_DEVICE=/root/work/oneios/out/hosted-device-pc CROSS_CLANG=$T/unixnu/llvm/bin/clang ONEIOS_IOS_VERSION=27.0 UNIXNU_TOOLCHAIN=$T/unixnu
export PATH=/usr/lib/llvm-23/bin:$T/unixnu/hostbin:$PATH UNIXNU_SDKROOT=$W/tree/.cache/fakeroot
# my files and where the tree has them
FILES="bsd/kern/kern_sysctl.c osfmk/kern/ipc_kobject.c osfmk/kern/ipc_tt.c osfmk/ipc/ipc_policy.c iokit/Kernel/IOUserClient.cpp iokit/Kernel/IODataQueue.cpp bsd/dev/arm/kern_machdep.c security/mac_vfs.c"
FILES_B="bsd/kern/kern_exec.c bsd/kern/oneios_hosted_root.c iokit/bsddev/IOKitBSDInit.cpp"     # sources: /root/asoft-watch/src/b (+ mine in $SRC/b)
EXTRA_B="bsd/kern/oneios_service_addon.inc"

placeset() { # WHICH=ctl|new
  local which=$1 tree=$SRC/base0
  [ "$which" = new ] && tree=$SRC/b
  for f in $FILES; do cp "$tree/$f" "$X/$f"; done
  for f in $FILES_B; do if [ "$which" = new ]; then cp "$SRC/b/$f" "$X/$f"; else cp "$SB/b/$f" "$X/$f" 2>/dev/null || cp "$SB/$f" "$X/$f"; fi; done
  for f in $EXTRA_B; do cp "$SB/b/$f" "$X/$f" 2>/dev/null || cp "$SB/$f" "$X/$f"; done
  if [ "$which" = new ]; then cp "$SRC/b/osfmk/mach/hosted_task_ios16.defs" "$X/osfmk/mach/hosted_task_ios16.defs"; cp "$SRC/b/osfmk/mach/Makefile" "$X/osfmk/mach/Makefile"; cp "$SRC/b/osfmk/conf/files" "$X/osfmk/conf/files"; fi
}
restore() {
  for f in $FILES $FILES_B osfmk/mach/Makefile osfmk/conf/files; do cp "$LOWT/.cache/xnu-work/$f" "$X/$f"; done
  rm -f "$X/osfmk/mach/hosted_task_ios16.defs" "$X/bsd/kern/oneios_service_addon.inc" "$O/osfmk/DEVELOPMENT/mach/hosted_task_ios16_server".[ch] "$O/osfmk/DEVELOPMENT/hosted_task_ios16_server.o"
}
# ---------------------------------------------------------------- MIG
mig() { # DEFS OUT_C OUT_H
  python3 -I - "$O" "$M/mig.flags" <<'PY'
import json, sys
O, out = sys.argv[1:3]
r = json.loads(open(O + '/osfmk/DEVELOPMENT/task_server.o.json').read().strip().rstrip(','))
a = r['arguments'][1:]; keep = []; i = 0
while i < len(a):
    x = a[i]
    if x in ('-xc', '-o'): i += 2; continue
    if x in ('-c', '-g') or x == 'mach/task_server.c': i += 1; continue
    if x in ('-D', '-I', '-U', '-isystem', '-include', '-iquote') and i + 1 < len(a): keep.append(x + a[i+1]); i += 2; continue
    if x == '-mllvm': i += 2; continue
    keep.append(x); i += 1
open(out, 'w').write('\n'.join(keep))
PY
  mapfile -t F < "$M/mig.flags"
  ( cd "$O/osfmk/DEVELOPMENT" && MIGCC=/usr/lib/llvm-23/bin/clang SDKROOT=$W/tree/.cache/fakeroot $T/unixnu/CommandLineTools/usr/bin/mig "${F[@]}" -DMACH_KERNEL_PRIVATE -DKERNEL_SERVER=1 -mach_msg2 -user /dev/null -header /dev/null -server "$2" -sheader "$3" "$1" )
}
compile_set() { # WHICH
  local which=$1 out=$M/$1
  rm -rf "$out"; mkdir -p "$out"
  placeset "$which"
  if [ "$which" = new ]; then
    mig "$X/osfmk/mach/hosted_task_ios16.defs" "$O/osfmk/DEVELOPMENT/mach/hosted_task_ios16_server.c" "$O/osfmk/DEVELOPMENT/mach/hosted_task_ios16_server.h" || echo "MIG FAILED"
  fi
  python3 -I - "$O" "$out" "$which" $FILES $FILES_B <<'PY'
import json, sys, os, subprocess, glob, shutil, hashlib
O, OUT, which = sys.argv[1:4]; srcs = sys.argv[4:]
recs = {}
for j in glob.glob(O + '/*/DEVELOPMENT/*.json'):
    try: r = json.loads(open(j).read().strip().rstrip(','))
    except Exception: continue
    recs.setdefault(r['file'], []).append((j, r))
def run(r, obj, rel):
    if os.path.exists(obj): os.unlink(obj)
    p = subprocess.run(r['arguments'], cwd=r['directory'], capture_output=True, text=True)
    if p.stderr.strip(): print(p.stderr[-4000:])
    if p.returncode: print('COMPILE FAILED:', rel); return
    os.makedirs(os.path.dirname(os.path.join(OUT, rel)), exist_ok=True)
    shutil.copy2(obj, os.path.join(OUT, rel))
    print('obj %-46s %s' % (rel, hashlib.sha256(open(obj, 'rb').read()).hexdigest()[:16]), flush=True)
for s in srcs:
    hits = [(j, r) for f, l in recs.items() if f.endswith('/' + s) for j, r in l]
    if len(hits) != 1: print('NO UNIQUE RECORD', s, [h[0] for h in hits]); continue
    j, r = hits[0]; obj = os.path.join(r['directory'], r['output'])
    run(r, obj, os.path.relpath(obj, O))
if which == 'new':
    j = O + '/osfmk/DEVELOPMENT/task_server.o.json'
    r = json.loads(open(j).read().strip().rstrip(','))
    r['arguments'] = [a.replace('task_server', 'hosted_task_ios16_server') for a in r['arguments']]
    r['file'] = r['file'].replace('task_server', 'hosted_task_ios16_server'); r['output'] = r['output'].replace('task_server', 'hosted_task_ios16_server')
    obj = os.path.join(r['directory'], r['output'])
    run(r, obj, os.path.relpath(obj, O))
PY
  restore
}
reference() { # REL -> path of the object the current link uses
  local o=$1 src=$LOWO/$1
  case $o in
    iokit/DEVELOPMENT/IOUserClient.cpo|security/DEVELOPMENT/mac_vfs.o|bsd/DEVELOPMENT/kern_sysctl.o) src=$A9/core9-b/$o ;;
    bsd/DEVELOPMENT/kern_exec.o|iokit/DEVELOPMENT/IOKitBSDInit.cpo|bsd/DEVELOPMENT/oneios_hosted_root.o) src=/root/asoft-watch/core-b/$o ;;
  esac
  echo "$src"
}
controls() {
  for f in $(cd $M/ctl && find . -type f | sed 's#^\./##' | sort); do
    ref=$(reference $f); cmp -s "$M/ctl/$f" "$ref" && echo "CONTROL SAME   $f" || echo "CONTROL DIFFERS $f (vs $ref)"
  done
}
# ---------------------------------------------------------------- link
link() { # WHAT=ctl|new
  local WHAT=$1 OUT=$M/link-$1 B=$W/tree/build
  local RG=/root/oneios-sms-kernel/gen-new NOPC=/root/asoft-kernel-nopc P=/root/asoft-x18 K6=/mnt/d/asoft-android/tmp-oneios-sync/kernel-kit/k6-8b7c683a/objects M9=$A9
  rm -rf "$OUT"; mkdir -p "$OUT"
  put() { [ -f "$1" ] || { echo "missing $1"; return 2; }; cp "$1" "$2"; echo "arch $(basename "$2") $(sha256sum "$2" | cut -c1-16)" | tee -a "$OUT/inputs.txt"; }
  put $NOPC/wifi-ts/patched.a "$B/oneios-net/liboneiosnet.a"; put $RG/oneios-hid/liboneioshid.a "$B/oneios-hid/liboneioshid.a"
  put $RG/oneios-hosted-storage/liboneioshostedstorage.a "$B/oneios-hosted-storage/liboneioshostedstorage.a"
  put $RG/oneios-baseband/liboneiosbaseband.a "$B/oneios-baseband/liboneiosbaseband.a"; put $RG/oneios-audio/liboneiosaudio.a "$B/oneios-audio/liboneiosaudio.a"
  local DISPA=$RG/native-legacy-display/libNativeLegacyDisplay.late.a
  [ "$WHAT" = new ] && DISPA=/root/asoft-ios16/inputs/libNativeLegacyDisplay.late.a      # 0131: the dot pitch answers asoft-display-ppi (the watch session's archive 7a6ae6a9)
  put $DISPA "$B/native-legacy-display/libNativeLegacyDisplay.late.a"
  put $RG/oneios-drivers/liboneiosdrivers.a "$B/oneios-drivers/liboneiosdrivers.a"
  local OBJS="osfmk/DEVELOPMENT/vm_map.o osfmk/DEVELOPMENT/hosted_user.o bsd/DEVELOPMENT/kern_sysctl.o iokit/DEVELOPMENT/IOPMrootDomain.cpo
 bsd/DEVELOPMENT/systemcalls.o bsd/DEVELOPMENT/kern_exec.o bsd/DEVELOPMENT/kern_mib.o bsd/DEVELOPMENT/vfs_syscalls.o
 bsd/DEVELOPMENT/vfs_vnops.o iokit/DEVELOPMENT/IORegistryEntry.cpo iokit/DEVELOPMENT/IOUserClient.cpo
 iokit/DEVELOPMENT/IOKitBSDInit.cpo libkern/DEVELOPMENT/corecrypto_aes.o
 security/DEVELOPMENT/mac_base.o bsd/DEVELOPMENT/kern_descrip.o bsd/DEVELOPMENT/kern_mman.o
 security/DEVELOPMENT/mac_vfs.o security/DEVELOPMENT/mac_file.o bsd/DEVELOPMENT/kern_exit.o
 osfmk/DEVELOPMENT/machine_routines.o osfmk/DEVELOPMENT/pcb.o bsd/DEVELOPMENT/oneios_hosted_root.o
 osfmk/DEVELOPMENT/ipc_kobject.o osfmk/DEVELOPMENT/ipc_tt.o osfmk/DEVELOPMENT/ipc_policy.o iokit/DEVELOPMENT/IODataQueue.cpo bsd/DEVELOPMENT/kern_machdep.o"
  for o in $OBJS; do
    local src=$LOWO/$o
    [ -f $K6/$o ] && src=$K6/$o
    for c in core4-b core5-b core6-b core7-b core8-b core9-b; do [ -f $M9/$c/$o ] && src=$M9/$c/$o; done
    [ -f $P/core-b/$o ] && src=$P/core-b/$o
    case $o in bsd/DEVELOPMENT/kern_exec.o|iokit/DEVELOPMENT/IOKitBSDInit.cpo|bsd/DEVELOPMENT/oneios_hosted_root.o) src=$M/ctl/$o ;; esac   # the control's, never the other agent's folder
    [ -f $M/$WHAT/$o ] && src=$M/$WHAT/$o
    cp -p "$src" "$O/$o"; echo "obj $o $(sha256sum "$O/$o" | cut -c1-16) $src" >> "$OUT/inputs.txt"
  done
  cp -p $M/new/osfmk/DEVELOPMENT/hosted_task_ios16_server.o "$O/osfmk/DEVELOPMENT/" 2>/dev/null
  FL=link.filelist
  if [ "$WHAT" = new ]; then cp "$O/link.filelist" "$O/link.filelist.i16"; echo "$O/osfmk/DEVELOPMENT/hosted_task_ios16_server.o" >> "$O/link.filelist.i16"; FL=link.filelist.i16; fi
  export LINKARCHIVES_FILE=$NOPC/work/stub1/linkarchives OUTPATH=$O/stub/mach.development.bcm2837.unstripped.noctf
  mkdir -p "$O/stub"
  local LDF=$(cat $O/.LDFLAGS) ; local LIBS=${LDF##* } HEAD=${LDF% *}
  local ARCHIVES=$(cat $LINKARCHIVES_FILE)
  export RC_ProjectSourceVersion=12377.121.6
  ( cd $O && rm -f $OUTPATH && $HEAD -filelist $FL lastkerneldataconst.o lastkernelconstructor.o nonlto.o version.o -o $OUTPATH $LIBS $ARCHIVES ) 2>&1 | grep -v '^+ ' | cut -c1-200 | tail -5
  cp "$OUTPATH" "$OUT/unstripped"
  ( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/unstripped" )
  cp "$OUT/unstripped" "$OUT/xnu.macho"
  /root/work/oneios/tools/oneios-tool/target/release/oneios-tool kernel hosted-fixup "$OUT/xnu.macho"
  ( cd "$W/tree" && UNIXNU_XNU_ARCH=arm64e python3 scripts/seal-source-crypto-kernel.py "$OUT/xnu.macho" )
  for o in $OBJS; do cp -p "$LOWO/$o" "$O/$o"; done
  rm -f "$O/osfmk/DEVELOPMENT/hosted_task_ios16_server.o" "$O/link.filelist.i16" "$OUT/unstripped"
  for a in oneios-net/liboneiosnet.a oneios-hid/liboneioshid.a oneios-hosted-storage/liboneioshostedstorage.a oneios-baseband/liboneiosbaseband.a oneios-audio/liboneiosaudio.a native-legacy-display/libNativeLegacyDisplay.late.a oneios-drivers/liboneiosdrivers.a; do cp -p "$LOWT/build/$a" "$B/$a"; done
  sha256sum "$OUT/xnu.macho"
}
case $PHASE in
  compile|all)
    echo "== controls"; compile_set ctl; controls
    echo "== new"; compile_set new ;;
esac
case $PHASE in
  link|all)
    echo "== link control (must equal link-k2/xnu.macho cfcb0d50)"; link ctl
    echo "== link new"; link new ;;
esac
echo I16BUILDDONE
