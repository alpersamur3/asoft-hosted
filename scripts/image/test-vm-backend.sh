#!/bin/bash
# Fast host test for kernel/build-native-vm.sh and the direct-Rust `oneios-tool build image --vm-backend` path.
# Uses generated stand-in APFS images and custom mounted roots: no Apple files, mounts, qemu or Python.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
TOOL=${ONEIOS_TOOL:-$ROOT/tools/oneios-tool/target/debug/oneios-tool}
# Test-only override for a launcher of the same imagebuild::main entry point; normal runs use oneios-tool for both.
BUILD_TOOL=${ONEIOS_IMAGE_BUILD:-$TOOL}
if [ ! -x "$TOOL" ]; then
  cargo build --manifest-path "$ROOT/tools/oneios-tool/Cargo.toml" -p oneios-tool
fi
[ -x "$TOOL" ] || { echo "FAIL: no oneios-tool at $TOOL" >&2; exit 1; }

TMP=$(mktemp -d "${TMPDIR:-/tmp}/oneios-vm-backend-test.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
pass=0
fail() { echo "FAIL: $*" >&2; exit 1; }
ok() { pass=$((pass + 1)); echo "ok $pass: $*"; }

bash -n "$ROOT/kernel/build-native-vm.sh" "$ROOT/scripts/image/test-vm-backend.sh"
ok "bash syntax checks"

help_out=$("$BUILD_TOOL" build image --help)
printf '%s\n' "$help_out" | grep -q -- '--vm-backend' || fail "build image --help did not mention --vm-backend"
printf '%s\n' "$help_out" | grep -q -- '--allow-hosted-kernel' || fail "build image --help did not mention --allow-hosted-kernel"
printf '%s\n' "$help_out" | grep -q -- '--os-root' || fail "build image --help did not mention custom roots"
printf '%s\n' "$help_out" | grep -q -- '--seed tar|apfs' || fail "build image --help did not mention APFS seeds"
ok "Rust build image help documents VM, roots and seed options"

if err=$("$BUILD_TOOL" build image --vm-backend bogus 2>&1); then
  fail "build image --vm-backend bogus unexpectedly succeeded"
fi
printf '%s\n' "$err" | grep -q "invalid --vm-backend 'bogus'" || fail "unexpected invalid-backend error: $err"
ok "Rust CLI rejects an invalid VM backend"

nv_help=$("$ROOT/kernel/build-native-vm.sh" --help)
printf '%s\n' "$nv_help" | grep -q -- '--check' || fail "build-native-vm.sh --help did not mention --check"
nv_check=$("$ROOT/kernel/build-native-vm.sh" --check)
printf '%s\n' "$nv_check" | grep -q 'no CONFIG_XNU_HOSTED=y' || fail "native VM check did not confirm non-hosted defconfig: $nv_check"
printf '%s\n' "$nv_check" | grep -q 'out/kernel-native-vm' || fail "native VM check did not report isolated output: $nv_check"
ok "native VM kernel script checks oneios_defconfig"
if err=$(KERNEL_DEFCONFIG=oneios_hosted_defconfig "$ROOT/kernel/build-native-vm.sh" --check 2>&1); then
  fail "build-native-vm.sh --check accepted oneios_hosted_defconfig"
fi
printf '%s\n' "$err" | grep -q 'CONFIG_XNU_HOSTED=y' || fail "unexpected hosted-defconfig error: $err"
ok "native VM kernel script refuses hosted defconfig"

PROFILE=$TMP/mock.toml
cat > "$PROFILE" <<'EOF'
schema = 1
[os]
name = "ios-0.0.1-MOCK24-MockDevice1,1"
version = "0.0.1"
build = "MOCK24"
device = "MockDevice1,1"
board = "mockap"
chip_id = 0x1234
board_id = 2
arch = "arm64e"
[ipsw]
url = "https://example.invalid/Mock.ipsw"
size = 1
sha256 = "0000000000000000000000000000000000000000000000000000000000000000"
need_gib = 0
[image]
format = 1
id = "mock-image"
stage = "/data/local/tmp/oneios/image"
archive = "OneiOS_mock.tar.zst"
chunk = 4096
seed = "data.seed"
kernel = "kernel.kc"
[image.files]
os = "os.img"
systemos = "systemos.img"
app = "app.img"
trust-static = "trust/static.trustcache"
trust-system = "trust/system.trustcache"
trust-app = "trust/app.trustcache"
roothash-os = "trust/os.root_hash"
roothash-system = "trust/system.root_hash"
roothash-app = "trust/app.root_hash"
[data]
volume_uuid = "11111111-2222-3333-4444-555555555555"
volume_name = "Data"
epoch = 1700000000
source = "private/var"
EOF
member() {
  local role=$1 path=$2
  cat >> "$PROFILE" <<EOF
[[member]]
role = "$role"
path = "$path"
size = 1
crc32 = "00000000"
EOF
}
member os os.dmg
member systemos systemos.dmg
member app app.dmg
member trust-static static.trustcache
member trust-system system.trustcache
member trust-app app.trustcache
member roothash-os os.root_hash
member roothash-system system.root_hash
member roothash-app app.root_hash
member kernelcache kernelcache.im4p
member devicetree devicetree.im4p
member buildmanifest BuildManifest.plist
member restore Restore.plist

IN_DIR=$TMP/inputs
mkdir -p "$IN_DIR" "$TMP/empty" "$TMP/osroot/private/var" "$TMP/sysroot" "$TMP/approot"
printf 'seed payload\n' > "$TMP/osroot/private/var/hello.txt"
"$TOOL" debug mkapfs "$IN_DIR/os.dmg" FakeOS="$TMP/empty" >/dev/null
"$TOOL" debug mkapfs "$IN_DIR/systemos.dmg" FakeSystemOS="$TMP/empty" >/dev/null
"$TOOL" debug mkapfs "$IN_DIR/app.dmg" AppCryptex="$TMP/empty" >/dev/null
for name in static.trustcache system.trustcache app.trustcache os.root_hash system.root_hash app.root_hash; do
  printf 'stand-in %s\n' "$name" > "$IN_DIR/$name"
done

run_build() {
  local out_dir=$1
  shift
  local pack=--no-pack
  [ "${PACK:-0}" = 0 ] || pack=--pack
  "$BUILD_TOOL" build image "$PROFILE" --indir "$IN_DIR" --out "$out_dir/MOCK24" --work "$out_dir/work" \
    --os-root "$TMP/osroot" --systemos-root "$TMP/sysroot" --app-root "$TMP/approot" --no-fetch "$pack" "$@"
}

K_HOSTED=$TMP/k-hosted
mkdir -p "$K_HOSTED"
printf 'FAKEKC' > "$K_HOSTED/kernel.kc"
printf '{"config":"oneios_hosted_defconfig"}\n' > "$K_HOSTED/xnu.macho.build.json"
for mode in kvm auto gunyah; do
  if err=$(run_build "$TMP/out-refuse-$mode" --no-hook --kernel-kc "$K_HOSTED/kernel.kc" --vm-backend "$mode" 2>&1); then
    fail "hosted kernel was unexpectedly accepted for --vm-backend $mode"
  fi
  printf '%s\n' "$err" | grep -q 'kernel/build-native-vm.sh' || fail "missing native-kernel guidance for $mode: $err"
  printf '%s\n' "$err" | grep -q 'oneios_defconfig' || fail "missing defconfig guidance for $mode: $err"
done
ok "hosted config record refused for auto, kvm and gunyah before image writes"

K_HOSTED_REAL=$TMP/k-hosted-real
mkdir -p "$K_HOSTED_REAL"
printf 'FAKEKC' > "$K_HOSTED_REAL/kernel.kc"
cat > "$K_HOSTED_REAL/xnu.macho.build.json" <<'EOF'
{"defconfig":"oneios_hosted_defconfig","config":{"XNU_HOSTED":"y"},"hosted":true}
EOF
if err=$(run_build "$TMP/out-refuse-real" --no-hook --kernel-kc "$K_HOSTED_REAL/kernel.kc" --vm-backend kvm 2>&1); then
  fail "real hosted build record was accepted"
fi
printf '%s\n' "$err" | grep -q 'CONFIG_XNU_HOSTED=y\|defconfig=oneios_hosted_defconfig' || fail "unexpected real-record error: $err"
ok "defconfig/CONFIG_XNU_HOSTED/hosted record shape refused"

K_HOSTED_SIB=$TMP/k-hosted-sib
mkdir -p "$K_HOSTED_SIB"
printf 'FAKEKC' > "$K_HOSTED_SIB/custom.kc"
printf '{"config":"oneios_hosted_defconfig"}\n' > "$K_HOSTED_SIB/custom.build.json"
if err=$(run_build "$TMP/out-refuse-sib" --no-hook --kernel-kc "$K_HOSTED_SIB/custom.kc" --vm-backend kvm 2>&1); then
  fail "hosted sibling record was accepted"
fi
ok "hosted sibling custom.build.json refused"

run_build "$TMP/out-xnuhost" --no-hook --kernel-kc "$K_HOSTED/kernel.kc" > "$TMP/xnuhost.log"
[ ! -e "$TMP/out-xnuhost/MOCK24/overlay/userland/xnuhost.conf" ] || fail "default xnuhost build wrote a VM config"
if grep -q '^vm-backend:' "$TMP/xnuhost.log"; then
  fail "default xnuhost build printed a VM status line"
fi
"$TOOL" image verify "$TMP/out-xnuhost/MOCK24" >/dev/null
ok "default xnuhost accepts hosted kernel and leaves config unchanged"

run_build "$TMP/out-override" --no-hook --kernel-kc "$K_HOSTED/kernel.kc" --vm-backend kvm --allow-hosted-kernel > "$TMP/override.log"
grep -q '^vm-backend: kvm ' "$TMP/override.log" || fail "override did not report kvm"
conf=$TMP/out-override/MOCK24/overlay/userland/xnuhost.conf
grep -qx 'vm-backend=kvm' "$conf" || fail "override did not write vm-backend=kvm"
grep -qx 'hw-backend=auto' "$conf" || fail "override did not write hw-backend=auto"
ok "explicit hosted-kernel override writes kvm config"

K_NATIVE=$TMP/k-native
mkdir -p "$K_NATIVE"
printf 'FAKEKC' > "$K_NATIVE/kernel.kc"
printf '{"config":"oneios_defconfig"}\n' > "$K_NATIVE/xnu.macho.build.json"
PACK=1 run_build "$TMP/out-native" --no-hook --kernel-kc "$K_NATIVE/kernel.kc" --vm-backend kvm > "$TMP/native.log"
conf=$TMP/out-native/MOCK24/overlay/userland/xnuhost.conf
grep -qx 'vm-backend=kvm' "$conf" || fail "native build did not write vm-backend=kvm"
grep -qx 'hw-backend=auto' "$conf" || fail "native build did not write hw-backend=auto"
archive=$TMP/out-native/OneiOS_mock.tar.zst
[ -f "$archive" ] && [ -f "$archive.sha256" ] || fail "integrated --pack did not write archive and sidecar"
"$TOOL" image verify "$archive" >/dev/null
ok "native kernel build packs and verifies its archive"

MOCK_HOOK=$TMP/mock-hook.sh
cat > "$MOCK_HOOK" <<'EOF'
#!/bin/bash
set -euo pipefail
[ "$ONEIOS_HOOK_API" = 1 ]
[ -f "$ONEIOS_OS_ROOT/private/var/hello.txt" ]
[ -d "$ONEIOS_SYSTEMOS_ROOT" ]
[ -d "$ONEIOS_APP_ROOT" ]
mkdir -p "$ONEIOS_OVERLAY/userland"
cat > "$ONEIOS_OVERLAY/userland/xnuhost.conf" <<'CONF'
# hook comment
ram=auto
hw-backend=samsung
CONF
printf '{"custom":true}\n' > "$ONEIOS_INFO"
EOF
chmod +x "$MOCK_HOOK"
run_build "$TMP/out-hook" --hook "$MOCK_HOOK" --kernel-kc "$K_NATIVE/kernel.kc" --vm-backend gunyah > "$TMP/hook.log"
conf=$TMP/out-hook/MOCK24/overlay/userland/xnuhost.conf
grep -qx 'ram=auto' "$conf" || fail "custom hook setting was lost"
grep -qx 'vm-backend=gunyah' "$conf" || fail "custom hook build did not write gunyah"
grep -qx 'hw-backend=auto' "$conf" || fail "custom hook build did not write hw-backend=auto"
[ "$(grep -c '^hw-backend=' "$conf")" = 1 ] || fail "duplicate hw-backend keys"
[ "$(grep -c '^vm-backend=' "$conf")" = 1 ] || fail "duplicate vm-backend keys"
"$TOOL" image verify "$TMP/out-hook/MOCK24" >/dev/null
ok "external Hook API 1 roots, info record and config merge work"

if err=$(run_build "$TMP/out-apfs" --no-hook --kernel-kc "$K_NATIVE/kernel.kc" --seed apfs 2>&1); then
  [ "$(uname -s)" = Darwin ] || fail "Linux APFS seed unexpectedly succeeded"
else
  if [ "$(uname -s)" != Darwin ]; then
    printf '%s\n' "$err" | grep -q 'needs macOS' || fail "unexpected Linux APFS refusal: $err"
  fi
fi
ok "APFS seed platform/root gate is explicit (creation requires macOS)"

echo "test-vm-backend: all $pass checks passed"
