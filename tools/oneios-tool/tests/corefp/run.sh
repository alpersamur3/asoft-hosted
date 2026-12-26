#!/bin/bash
# oneios-tool corefp and `image fairplay-patch`, host-tested: the extracted Apple Music lib set
# (when present locally, inputs/corefp — never in git), the synthetic aarch64 object this test
# builds with the NDK, the bootstrap under qemu-aarch64, the make-image patch of an already-built
# set, and the boot-log check.  Parts without their inputs or tools say so and jump them: the real
# logs/NDK/qemu are not part of the repo.
#
#   tools/oneios-tool/tests/corefp/run.sh       one line per check, then `ALL OK` or `FAILED: N`
#
# Needs: the oneios-tool binary; for the loader part a qemu-aarch64 and the Android NDK (docs/building.md
# section 0); unzip and zip for the synthetic XAPK. No Python, no network, no phone, no qemu boot.
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
TOOL=${TOOL:-$ROOT/tools/oneios-tool/target/release/oneios-tool}
[ -x "$TOOL" ] || { echo "run.sh: no $TOOL" >&2; exit 2; }
W=${WORK:-$ROOT/out/rustport-corefp}
NDK=${NDK:-/opt/android-sdk/ndk/28.2.13676358/toolchains/llvm/prebuilt/linux-x86_64}
CLANG=${NDK}/bin/aarch64-linux-android21-clang
REAL=$ROOT/inputs/corefp
ok=0 fail=0
check() { # check WHICH CMD...
  local what=$1; shift
  if "$@"; then echo "ok: $what"; ok=$((ok+1)); else echo "FAILED: $what"; fail=$((fail+1)); fi
}
have() { command -v "$1" >/dev/null 2>&1; }

rm -rf "$W"; mkdir -p "$W"
export HOME=$W/home ANDROID_NDK=$NDK
mkdir -p "$HOME"

# ---- the synthetic aarch64 shared object (our own, for the deterministic loader/reader checks)
if [ -x "$CLANG" ]; then
  cat > "$W/standin.c" <<'EOF'
#include <pthread.h>
#include <stdlib.h>
/* our own tiny shared object: every reloc type the loader handles, and a known
 * JNI_OnLoad return value (0x10006 = JNI_VERSION_1_6) the tests assert on. */
static int g_counter;
static void *g_ptr_arr[2];
static int init_once = 0;
static void once_body(void) { init_once = 1; }
int uncovered_only_stub() { return 0; } /* unused; kept for the table parity test */
int JNI_OnLoad(void *env) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, once_body);
  g_counter = 1;
  g_ptr_arr[0] = (void *)&g_counter;
  g_ptr_arr[1] = (void *)&init_once;
  void *p = malloc(16);
  free(p);
  return 0x00010006;
}
EOF
  # -Wall is not wanted: the compiler warns about the dead stub on purpose
  "$CLANG" -shared -fPIC -O1 "$W/standin.c" -o "$W/libstandin.so" 2>/dev/null
else
  echo "skip: NDK clang $CLANG (the synthetic object and the loader checks need it)"
fi

SYNTH=$W/libstandin.so
if [ -f "$SYNTH" ]; then
  # deps: the expected surface of the synthetic object
  "$TOOL" corefp deps "$SYNTH" > "$W/deps-synth.log" 2>&1
  check "deps synthetic: surface" bash -c \
    "grep -q 'imports (3):' '$W/deps-synth.log' && grep -q 'pthread_once' '$W/deps-synth.log'"
  check "deps --check synthetic passes" bash -c \
    "'$TOOL' corefp deps --check '$SYNTH' 2>&1 | grep -q 'every import has a binding'"
  if have qemu-aarch64; then
    "$TOOL" corefp run "$SYNTH" --stub "$W/stub" > "$W/run-synth.log" 2>/dev/null
    check "run synthetic: loads and binds" grep -q "3/3 undefined symbols bound" "$W/run-synth.log"
    check "run synthetic: JNI_OnLoad returns 0x10006" grep -q "entered and returned 65542" "$W/run-synth.log"
  else
    echo "skip: no qemu-aarch64 (the loader's run checks)"
  fi
else
  echo "skip: the synthetic object (synthetic checks need the NDK)"
fi

# ---- the real Apple lib set (local materials, git-ignored; skipped when absent)
if [ -f "$REAL/lib/arm64-v8a/libCoreFP.so" ]; then
  "$TOOL" corefp deps "$REAL/lib/arm64-v8a/libCoreFP.so" > "$W/deps-real.log" 2>&1
  check "deps real libCoreFP: 31 imports, 7 exports" bash -c \
    "grep -q '31 imports, 7 exports' '$W/deps-real.log' && grep -q 'JNI_OnLoad' '$W/deps-real.log'"
  check "deps --check real libCoreFP (all bindable)" "$TOOL" corefp deps --check "$REAL/lib/arm64-v8a/libCoreFP.so" 2>&1 | grep -q "every import has a binding (31/31)"
  check "deps --check real libCoreLSKD" "$TOOL" corefp deps --check "$REAL/lib/arm64-v8a/libCoreLSKD.so" 2>&1 | grep -q "every import has a binding"
  if have qemu-aarch64; then
    "$TOOL" corefp run "$REAL/lib/arm64-v8a/libCoreFP.so" --stub "$W/stub-real" > "$W/run-real.log" 2>/dev/null
    check "run libCoreFP: loads and binds 31/31" grep -q "31/31 undefined symbols bound" "$W/run-real.log"
    check "run libCoreFP: JNI_OnLoad returns 0x10006" grep -q "entered and returned 65542" "$W/run-real.log"
    "$TOOL" corefp run "$REAL/lib/arm64-v8a/libCoreLSKD.so" --stub "$W/stub-lskd" > "$W/run-lskd.log" 2>/dev/null
    check "run libCoreLSKD: JNI_OnLoad returns 0x10006" grep -q "entered and returned 65542" "$W/run-lskd.log"
  else
    echo "skip: no qemu-aarch64 (the real library's run checks)"
  fi
  LIBS=$REAL
else
  echo "skip: inputs/corefp has no lib/arm64-v8a/libCoreFP.so (the real-library checks; extract one first: oneios-tool corefp unpack)"
  LIBS=
fi

# ---- corefp unpack: a synthetic XAPK (a nested APK holding lib/arm64-v8a/libCoreFP.so)
UNP_SRC=""
if [ -f "$REAL/lib/arm64-v8a/libCoreFP.so" ]; then UNP_SRC="$REAL/lib/arm64-v8a/libCoreFP.so"; elif [ -f "$SYNTH" ]; then UNP_SRC="$SYNTH"; fi
if [ -n "$UNP_SRC" ] && have zip; then
  mkdir -p "$W/xpk-inner/lib/arm64-v8a" "$W/xpk-bundle"
  cp "$UNP_SRC" "$W/xpk-inner/lib/arm64-v8a/libCoreFP.so"
  (cd "$W/xpk-inner" && zip -q -r "$W/xpk-bundle/com.apple.android.music.apk" lib)
  printf '{"package_name":"com.apple.android.music","version_name":"4.9.7","version_code":"1464"}\n' > "$W/xpk-bundle/manifest.json"
  (cd "$W/xpk-bundle" && zip -q -r "$W/xpack.xapk" .)
  "$TOOL" corefp unpack "$W/xpack.xapk" "$W/unpacked" > "$W/unpack.log" 2>&1
  check "unpack: extracts from the XAPK" bash -c \
    "grep -q 'unpacked' '$W/unpack.log' && test -f '$W/unpacked/lib/arm64-v8a/libCoreFP.so'"
  check "unpack: the record holds the package and libCoreFP sha" bash -c \
    "grep -q 'com.apple.android.music' '$W/unpacked/corefp.json' && grep -q '\"libCoreFP\"' '$W/unpacked/corefp.json'"
else
  echo "skip: the synthetic XAPK unpack check (needs a lib and the zip program)"
fi

# ---- corefp boot: the Store/FairPlay chain of a boot, on a synthetic log
cat > "$W/boot.log" <<'EOF'
13:45:00 launchd: Successfully spawned fairplayd.H2
13:45:01 fairplayd: error = 3
13:45:02 Hang detected: lockdownd 42 s
13:45:03 amsengagementd: AMSErrorDomain Code=205
13:45:04 itunescloudd: AMSErrorDomain Code=205
13:45:05 oneios-jobs: 134 of 136 labels enabled in disabled.plist
EOF
: > "$W/boot.clean.log"
"$TOOL" corefp boot "$W/boot.log" > "$W/boot-report.log" 2>&1
check "boot: fairplayd spawn line counted" grep -q "fairplayd spawn line: 1" "$W/boot-report.log"
check "boot: error = 3 counted" grep -q "fairplayd error = 3: 1" "$W/boot-report.log"
check "boot: lockdownd hang counted" grep -q "hang: lockdownd/accountsd: 1" "$W/boot-report.log"
check "boot: AMSErrorDomain counted" grep -q "AMSErrorDomain: 2" "$W/boot-report.log"
check "boot: no evidence on a clean log" "$TOOL" corefp boot "$W/boot.clean.log" 2>&1 | grep -q "no Store/FairPlay evidence"
cat > "$W/boot.fairplay.log" <<'EOF'
13:45:00 launchd: Successfully spawned fairplayd.H2
13:45:01 oneios-fairplay: FairPlayIOKit started in software (device root constant fallback (the Data store's node was not in the registry)): selector 21 scoped identity sign (552-byte in-place frame), 22 device identity, 23 hardware info (24-byte kind-tagged, kinds 1..20 ours), 26 device type (16-byte frame) — recovered wire shapes, semantic assignment ours [U]; 7 keyseed, 8 verify identity (OneiOS numbers kept, uncontradicted); every other selector is a logged refusal. Not a security boundary.
13:45:02 oneios-fairplay: user client opened as com_apple_driver_FairPlayIOKitUserClient from fairplayd (registered spellings: com_apple_driver_FairPlayIOKitUserClient, AvpFairPlayUserClient, com_apple_driver_TestIOKitUserClient — all share the selector table)
13:45:03 oneios-fairplay: selector 0 (open/init handshake) from fairplayd: 0x0
13:45:04 oneios-fairplay: selector 22 (device identity) from fairplayd: 0x0
13:45:05 oneios-fairplay: selector 26 (device type) from fairplayd: 0x0
13:45:06 oneios-fairplay: selector 21 (scoped identity sign) from fairplayd: 0x0
13:45:07 oneios-fairplay: selector 23 (hardware info) from fairplayd: 0x0
13:45:08 oneios-fairplay: selector 7 (keyseed) from securityd: 0x0
13:45:08 oneios-fairplay: selector 100 (provisioning (adid)) from adid: 0x0
13:45:09 oneios-fairplay: selector 17 (unimplemented) from fairplayd: 0xe00002c7 (not answered by this service)
13:45:10 oneios-fairplay: selector 6 (unimplemented) from fairplayd: 0xe00002c7 (not answered by this service)
13:45:11 oneios-fairplay: user client opened as AvpFairPlayUserClient from fairplaydeviceidentityd (registered spellings: com_apple_driver_FairPlayIOKitUserClient, AvpFairPlayUserClient, com_apple_driver_TestIOKitUserClient — all share the selector table)
EOF
"$TOOL" corefp boot "$W/boot.fairplay.log" > "$W/boot-fairplay-report.log" 2>&1
check "boot: the fairplay bridge start line is counted" grep -q "FairPlayIOKit bridge active: 1" "$W/boot-fairplay-report.log"
check "boot: the bridge's selector map is named" grep -q "sel 22 from fairplayd: 0x0 (device identity)" "$W/boot-fairplay-report.log"
check "boot: the handshake is named" grep -q "sel 0 from fairplayd: 0x0 (open/init handshake)" "$W/boot-fairplay-report.log"
check "boot: the recovered workhorse selector is named" grep -q "sel 21 from fairplayd: 0x0 (scoped identity sign)" "$W/boot-fairplay-report.log"
check "boot: the hardware-info selector is named" grep -q "sel 23 from fairplayd: 0x0 (hardware info)" "$W/boot-fairplay-report.log"
check "boot: the recovered control selector is named" grep -q "sel 26 from fairplayd: 0x0 (device type)" "$W/boot-fairplay-report.log"
check "boot: the kept keyseed selector is named" grep -q "sel 7 from securityd: 0x0 (keyseed)" "$W/boot-fairplay-report.log"
check "boot: adid's provisioning selector 100 is named" grep -q "sel 100 from adid: 0x0 (provisioning (adid))" "$W/boot-fairplay-report.log"
check "boot: an unimplemented selector is refused and unannotated" grep -q "sel 17 from fairplayd: 0xe00002c7 (not answered by this service)" "$W/boot-fairplay-report.log"
check "boot: a retired provisional number is refused and unannotated" grep -q "sel 6 from fairplayd: 0xe00002c7 (not answered by this service)" "$W/boot-fairplay-report.log"

# ---- image fairplay-patch: patch an already-built set, local materials only
PAT=$W/set; SEED=$W/seed
mkdir -p "$PAT/overlay/userland" "$SEED/oneios"
check "fairplay-patch exit 1 without local inputs" bash -c \
  "cd '$W' && '$TOOL' image fairplay-patch out/none --libs out/none >/dev/null 2>&1; test \$? = 1"
if [ -n "$LIBS" ]; then
  SRC="$LIBS"
elif [ -f "$SYNTH" ]; then
  mkdir -p "$W/synth-libs/lib/arm64-v8a"
  cp "$SYNTH" "$W/synth-libs/lib/arm64-v8a/libCoreFP.so"
  SRC="$W/synth-libs"
else
  SRC=""
fi
if [ -n "$SRC" ]; then
  check "fairplay-patch: stages and verifies" bash -c \
    "'$TOOL' image fairplay-patch '$PAT' --libs '$SRC' --seed-tree '$SEED' 2>&1 | grep -q 'deps --check ok'"
  check "fairplay-patch: the overlay holds libCoreFP.so" test -f "$PAT/overlay/userland/corefp/lib/arm64-v8a/libCoreFP.so"
  check "fairplay-patch: the seed tree holds it under oneios/corefp" test -f "$SEED/oneios/corefp/lib/arm64-v8a/libCoreFP.so"
  check "fairplay-patch: STAGED.txt names the FairPlayIOKit bridge" grep -q "FairPlayIOKit bridge" "$PAT/overlay/userland/corefp/STAGED.txt"
  # --kernel: a local fairplay kernel.kc + .hashes are verified, staged beside the set, and the swap commands printed
  printf '%s\n' "kernel.kc hashes for 24A446" > "$W/kernel.kc.hashes"
  cp "$SYNTH" "$W/kernel.kc"   # a stand-in kernel for the shape check
  check "fairplay-patch --kernel: stages the kernel beside the set" bash -c \
    "'$TOOL' image fairplay-patch '$PAT' --libs '$SRC' --kernel '$W/kernel.kc' --kernel-out '$W/fairplay-kernel' 2>/dev/null | grep -q 'fairplay kernel verified'"
  check "fairplay-patch --kernel: kernel.kc and .hashes copied" bash -c \
    "test -f '$W/fairplay-kernel/kernel.kc' && test -f '$W/fairplay-kernel/kernel.kc.hashes'"
  check "fairplay-patch --kernel: unverified kernel refused" bash -c \
    "rm -f '$W/kernel.kc.hashes'; '$TOOL' image fairplay-patch '$PAT' --libs '$SRC' --kernel '$W/kernel.kc' >/dev/null 2>&1; test \$? = 1"
else
  echo "skip: no libs for the patch checks"
fi

echo
if [ "$fail" = 0 ]; then echo "ALL OK ($ok checks)"; exit 0; else echo "FAILED: $fail (ok $ok)"; exit 1; fi