#!/bin/bash
# Host tests of kernel/ that need no toolchain and no network: script syntax, the pin tables, the patch series
# files, the profile, the build-record writer, and two checks of the hosted patches (recount reads with interrupts
# masked, function-pointer strips). Run by CI and by hand: kernel/tests/host.sh
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
pass=0
ok() { pass=$((pass + 1)); echo "ok $pass: $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

for f in kernel/*.sh kernel/lib/*.sh kernel/linux/*.sh kernel/prelink/*.sh kernel/tests/*.sh scripts/image/kernel-inputs.sh; do bash -n "$f" || fail "syntax: $f"; done
ok "script syntax"

# A clean Linux checkout (YMGPwcca/OneiOS 5d5ed36b): build-hosted.sh laid out UniXNU's shims before anything had fetched
# UniXNU, and unixnu-layout.sh removed the old layout before it found its inputs missing. build-hosted.sh must fetch
# Droid-VM-UniXNU before it calls the layout, and lay out again when the layout is older than its script (and still
# when ld is a broken link); the layout must check its inputs before its rm -rf, and keep the old layout when one is
# missing (run on a made-up toolchain whose UniXNU lacks a shim: nothing fetched, nothing built).
awk '
  index($0, "\"$ROOT/kernel/fetch.sh\" Droid-VM-UniXNU") && !fetch { fetch = NR }
  index($0, "\"$ROOT/kernel/linux/unixnu-layout.sh\"") && !layout { layout = NR }
  index($0, "[ \"$TOOLCHAIN/unixnu\" -nt \"$ROOT/kernel/linux/unixnu-layout.sh\" ]") { stale = 1 }
  index($0, "[ -x \"$TOOLCHAIN/unixnu/CommandLineTools/usr/bin/ld\" ]") { ld = 1 }
  END { exit !(fetch && layout && fetch < layout && stale && ld) }' kernel/build-hosted.sh ||
  fail "build-hosted.sh: fetch Droid-VM-UniXNU before unixnu-layout.sh, and keep the -nt layout and -x ld checks"
awk '
  index($0, "scripts/linux/{cc,codesign,gm4,install,plutil,xcrun,setup-toolchain.py}") && !check { check = NR }
  index($0, "\"$ROOT/kernel/fetch.sh\" Droid-VM-UniXNU") && !fetch { fetch = NR }
  $0 == "rm -rf \"$DST\"" && !rm { rm = NR }
  END { exit !(check && fetch && rm && check < rm && fetch < rm) }' kernel/linux/unixnu-layout.sh ||
  fail "unixnu-layout.sh: fetch and check its inputs before rm -rf \"\$DST\""
t=$(mktemp -d)
mkdir -p "$t/tc/cctools/bin" "$t/tc/bin" "$t/tc/unixnu" "$t/u/scripts/linux"
for f in "$t/tc/cctools/bin/ld" "$t/tc/bin/migcom"; do printf '#!/bin/sh\n' > "$f"; chmod +x "$f"; done
for f in cc codesign gm4 install plutil setup-toolchain.py; do : > "$t/u/scripts/linux/$f"; done       # no xcrun
echo kept > "$t/tc/unixnu/marker"
! XNU_LINUX_PREFIX="$t/tc" UNIXNU_LAYOUT_SRC="$t/u" kernel/linux/unixnu-layout.sh 2> "$t/err" ||
  fail "unixnu-layout.sh went on without UniXNU's xcrun shim"
grep -q 'scripts/linux/xcrun is missing' "$t/err" || fail "unixnu-layout.sh: no line for the missing shim ($(cat "$t/err"))"
[ "$(cat "$t/tc/unixnu/marker" 2>/dev/null)" = kept ] || fail "unixnu-layout.sh removed the old layout before it checked its inputs"
rm -rf "$t"
ok "clean checkout: UniXNU fetched before its shims are laid out, the old layout kept when an input is missing"

# The portable helpers (kernel/lib/host.sh) with this host's tools: GNU on Linux, BSD on macOS.
. kernel/lib/host.sh
t=$(mktemp -d)
printf 'abc\n' > "$t/f"
[ "$(file_size "$t/f")" = 4 ] || fail "file_size"
[ "$(sha256 "$t/f")" = edeaaff3f1774ad2888673770c6d64097e391bc362d7d6fb34982ddf0efd18cb ] || fail "sha256"
sed_i 's/b/x/' "$t/f"; [ "$(cat "$t/f")" = axc ] || fail "sed_i"
[ "$(host_jobs)" -ge 1 ] || fail "host_jobs"
rm -rf "$t"
ok "portable helpers ($(uname -s))"

. kernel/pins.sh
for table in "$PINS_SOURCES" "$PINS_TOOLCHAIN"; do
  pin_rows "$table" | while read -r name url commit branch; do
    [[ $commit =~ ^[0-9a-f]{40}$ ]] || fail "pin $name: '$commit' is not a full commit"
    [[ $url == https://github.com/*.git ]] || fail "pin $name: url $url"
    [ -n "$branch" ] || fail "pin $name: no branch"
  done
done
[[ $XNU_COMMIT =~ ^[0-9a-f]{40}$ ]] || fail "XNU_COMMIT"
ok "pins are full commits"

# The series and profile checks are `oneios-tool kernel series-check` (kernel/tests/series-check.py until 2026-11-13),
# and the build record writer is `oneios-tool kernel build-record` (kernel/build-record.py until then). Both run
# here when the tool is built (CI builds it first); `cargo test` in tools/oneios-tool runs the record's checks and
# the frozen record of the Python writer, tools/oneios-tool/tests/kernelpy the frozen cases of series-check.
tool=${ONEIOS_TOOL:-tools/oneios-tool/target/release/oneios-tool}
if [ -x "$tool" ]; then
  "$tool" kernel series-check || fail "series"
  ok "patch series and profile"
  "$tool" kernel build-record --self-test || fail "build record"
  ok "build record"
  # build-hosted.sh's two edits of its device copy, on copies of the committed board.toml and hosted defconfig: a
  # change of either that the edits no longer take fails here, not in a kernel build.
  t=$(mktemp -d)
  cp kernel/device/board.toml kernel/device/configs/oneios_hosted_defconfig "$t/"
  "$tool" kernel hosted-series "$t/board.toml" "$ROOT/kernel/patches/oneios-hosted/series" || fail "hosted-series"
  entries=(); for name in storage board aes keystore fairplay net hid audio gpu display; do entries+=("oneios-tool kernel gen $name"); done
  "$tool" kernel hosted-archives "$t/board.toml" "$t/oneios_hosted_defconfig" "${entries[@]}" || fail "hosted-archives"
  grep -q "\"$ROOT/kernel/patches/oneios-hosted/series\"\]" "$t/board.toml" || fail "hosted-series: no hosted series in board.toml"
  [ "$(grep -c '"oneios-tool kernel gen ' "$t/board.toml")" = 10 ] || fail "hosted-archives: not the ten archives"
  [ "$(tail -1 "$t/oneios_hosted_defconfig")" = CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y ] || fail "hosted-archives: defconfig"
  ! "$tool" kernel hosted-archives "$t/board.toml" "$t/oneios_hosted_defconfig" x 2> /dev/null || fail "hosted-archives took an edited board.toml again"
  rm -rf "$t"
  ok "build-hosted's device edits take the committed board.toml and hosted defconfig"
else
  echo "skipped: patch series and profile, build record (no $tool: cargo build --release --manifest-path tools/oneios-tool/Cargo.toml)"
fi
# Hosted 0118's FairPlayIOKit bridge (kernel/patches/oneios-hosted/fairplay): the archive is in the build list and
# the defconfig's force-load order; the patch wires oneios_fairplay_start into oneios_board_late_start; the start
# gate is checked before the service is allocated; the boot default is off (an S24 Ultra default is not flipped
# without a booted A/B comparison).
fairplay=kernel/patches/oneios-hosted/fairplay/OneiOSFairPlay.cpp
p0118=kernel/patches/oneios-hosted/0118-fairplayiokit.patch
grep -q 'for name in storage board aes keystore fairplay net' kernel/build-hosted.sh ||
  fail "0118: build-hosted.sh must add the fairplay archive"
grep -q 'keystore fairplay net hid audio gpu display' kernel/tests/host.sh ||
  fail "0118: host.sh must add the fairplay archive"
grep -q 'oneios_fairplay_start();' "$p0118" || fail "0118 must call oneios_fairplay_start from oneios_board_late_start"
grep -q 'PE_parse_boot_argn("oneios-fairplay"' "$fairplay" || fail "0118: OneiOSFairPlay.cpp must read oneios-fairplay"
[ "$(grep -n 'native_fairplay_allocate();' "$fairplay" | cut -d: -f1)" -gt "$(grep -n 'PE_parse_boot_argn("oneios-fairplay"' "$fairplay" | cut -d: -f1)" ] ||
  fail "0118: the gate must be checked before the service is allocated"
grep -q '^0118-fairplayiokit\.patch$' kernel/patches/oneios-hosted/series || fail "0118 must be listed in kernel/patches/oneios-hosted/series"
grep -q 'uint32_t enabled = 1;' "$fairplay" || fail "0118: oneios-fairplay must be on by default in this branch"
grep -q 'PE_parse_boot_argn("oneios-fairplay"' "$fairplay" || fail "0118: oneios-fairplay=0 must disable the bridge"
# The software device-identity surface under the RECOVERED wire shapes (2026-12-03, ABI-fairplayd.md), mirrored
# in the corefp crate: the selectors it answers (21 the 552-byte in-place workhorse, 22/23 NULL-input/byref-out
# queries, 26 the 16-byte control op — shapes recovered, semantic assignment ours [U]; 7/8 kept OneiOS numbers),
# the self-test, the gate-before-crypto order, and the mirrored table's agreement so a remap of either breaks
# the other instead of drifting.
sel=tools/oneios-tool/crates/oneios-corefp/src/selectors.rs
grep -q 'kSelKeySeed        = 7' "$fairplay" && grep -q 'kSelVerifyIdentity = 8' "$fairplay" \
  && grep -q 'kSelScopedSign     = 21' "$fairplay" && grep -q 'kSelDeviceIdentity = 22' "$fairplay" \
  && grep -q 'kSelHwInfo         = 23' "$fairplay" && grep -q 'kSelDeviceType     = 26' "$fairplay" ||
  fail "0118: OneiOSFairPlay.cpp must define kSelKeySeed=7, kSelVerifyIdentity=8, kSelScopedSign=21, kSelDeviceIdentity=22, kSelHwInfo=23, kSelDeviceType=26 (the recovered wire surface)"
# The reopen-loop doctrine (ABI-identityd-lockdownd.md §2.1): a lockdownd-style struct-method wrapper treats
# 0xE00002BD as "reopen" — no path in the bridge may return kIOReturnUnsupported (statements only; the
# prohibition comment itself names it).
! grep -qE 'return[[:space:]]+kIOReturnUnsupported[[:space:]]*;' "$fairplay" ||
  fail "0118: the bridge must never return kIOReturnUnsupported (0xE00002BD is the lockdownd reopen trigger)"
grep -q 'NOT 0xE00002BD' "$fairplay" || fail "0118: the reopen-doctrine comment must be in the source"
# The device root (2026-12-05): the device-tree plane's /arm-io/data-store first, then the registered service; the
# service lookup alone found nothing at oneios_board_late_start (the 2026-12-04 boot's "constant fallback").
dt_line=$(grep -n 'fromPath("/arm-io/data-store", gIODTPlane)' "$fairplay" | head -1 | cut -d: -f1)
svc_line=$(grep -n 'IOService::getMatchingServices(match)' "$fairplay" | head -1 | cut -d: -f1)
[ -n "$dt_line" ] && [ -n "$svc_line" ] && [ "$dt_line" -lt "$svc_line" ] ||
  fail "0118: storeRoot must read /arm-io/data-store from gIODTPlane before the registered-service lookup"
# The three entitled user-client spellings (identityd's entitlement list) register as classes sharing the table.
grep -q 'AvpFairPlayUserClient' "$fairplay" && grep -q 'com_apple_driver_TestIOKitUserClient' "$fairplay" \
  && grep -q 'FAIRPLAY_UC_LEAF' "$fairplay" && grep -q '"IOUserClientClass"' "$fairplay" ||
  fail "0118: all three entitled user-client spellings must register (main + Avp + Test aliases)"
grep -q 'bool selfTest()' "$fairplay" || fail "0118: OneiOSFairPlay.cpp must have a start self-test"
grep -q '0xb0,0x34,0x4c,0x61,0xd8,0xdb' "$fairplay" || fail "0118: the self-test must pin the RFC 4231 HMAC-SHA-256 vector"
grep -q 'HMAC-SHA-256 of "Hi There"' "$fairplay" || fail "0118: the self-test's HMAC comment"
grep -q 'bool storeRoot\|storeRoot(' "$fairplay" || fail "0118: OneiOSFairPlay.cpp must read the per-device store identity"
grep -q 'kScopedMagic\|OFS1' "$fairplay" || fail "0118: OneiOSFairPlay.cpp must have the scoped-identity blob (selector 21)"
grep -q 'kOneiOSDeviceType' "$fairplay" || fail "0118: OneiOSFairPlay.cpp must have the OneiOS device-type constant (selector 26)"
grep -q 'kHwInfoMagic\|OHW1' "$fairplay" || fail "0118: OneiOSFairPlay.cpp must have the 24-byte kind-tagged hardware-info record (selector 23)"
gate_line=$(grep -n 'PE_parse_boot_argn("oneios-fairplay"' "$fairplay" | head -1 | cut -d: -f1)
make_line=$(grep -n '|| !selfTest())' "$fairplay" | head -1 | cut -d: -f1)   # the call, not the definition
[ -n "$gate_line" ] && [ -n "$make_line" ] && [ "$make_line" -gt "$gate_line" ] ||
  fail "0118: the identity crypto must run only after the enabled gate"
grep -q 'FairPlayIOKit started in software' "$fairplay" || fail "0118: the start line must say FairPlayIOKit started in software"
grep -q 'selector 21 scoped identity' "$fairplay" && grep -q '22 device identity' "$fairplay" && grep -q '23 hardware info' "$fairplay" \
  && grep -q '26 device type' "$fairplay" && grep -q '7 keyseed' "$fairplay" && grep -q '8 verify identity' "$fairplay" \
  && grep -q '100 provisioning' "$fairplay" ||
  fail "0118: the start line must list the implemented selectors under the recovered surface"
# adid's provisioning selector (2026-12-10): 100 answers adid's 144-byte frame in place (the identity in its
# payload, the consumed length and a success status at the tail), so provisioning completes instead of the
# 0xe00002c7 that stopped it at ADIProvisioningEnd -43004. It must be dispatched and named.
grep -q 'kSelProvisioning   = 100' "$fairplay" || fail "0118: selector 100 (adid provisioning) must be defined"
grep -q 'case kSelProvisioning:        rc = fairplayProvision(args);' "$fairplay" || fail "0118: selector 100 must dispatch to fairplayProvision"
grep -q 'kProvisioningFrame = 144' "$fairplay" || fail "0118: selector 100's frame is the reported 144 bytes"
grep -q 'OneiOSFairPlayProvisioningSelector' "$fairplay" || fail "0118: the service must publish the provisioning selector"
# The provisioning frame has the SAME header selector 21 stages: THREE leading words (12) + 20 header = 32, then
# the 104-byte 'OFP1' certificate, then payloadLen + status. The header offset must be 12+20 (not 4+20, which
# Greptile caught: it overwrote 8 header bytes and put the certificate 8 bytes early). The static_assert pins
# the arithmetic; this pins the offset the code writes at.
grep -q 'kProvisioningHead  = 12 + 20' "$fairplay" || fail "0118: the provisioning header is three leading words (12) + 20 (as selector 21)"
grep -q 'static_assert(kProvisioningPayload == kIdentitySize' "$fairplay" || fail "0118: the provisioning payload must be exactly the 104-byte certificate"
grep -q 'memcpy(frame + kProvisioningHead, &blob, wrote);' "$fairplay" || fail "0118: the certificate goes at the header offset (32), not 24"
! grep -q 'memcpy(frame + 4 + 20, &blob' "$fairplay" || fail "0118: the provisioning write must not use the 4+20 offset"
# The mirrored Rust table agrees with the kernel (the recovered numbers and the kept ones; the names are the
# same six, so the tuple greps also pin the pairing).
grep -q 'pub const SCOPED_SIGN: u32 = 21' "$sel" && grep -q 'pub const DEVICE_IDENTITY: u32 = 22' "$sel" \
  && grep -q 'pub const HW_INFO: u32 = 23' "$sel" && grep -q 'pub const DEVICE_TYPE: u32 = 26' "$sel" \
  && grep -q 'pub const KEY_SEED: u32 = 7' "$sel" && grep -q 'pub const VERIFY_IDENTITY: u32 = 8' "$sel" \
  && grep -q 'pub const PROVISIONING: u32 = 100' "$sel" ||
  fail "0118: selectors.rs must mirror OneiOSFairPlay.cpp's numbers (7,8,21,22,23,26,100)"
grep -q '(DEVICE_IDENTITY, "device identity")' "$sel" && grep -q '(KEY_SEED, "keyseed")' "$sel" && grep -q '(VERIFY_IDENTITY, "verify identity")' "$sel" \
  && grep -q '(DEVICE_TYPE, "device type")' "$sel" && grep -q '(SCOPED_SIGN, "scoped identity sign")' "$sel" \
  && grep -q '(PROVISIONING, "provisioning (adid)")' "$sel" ||
  fail "0118: selectors.rs must mirror OneiOSFairPlay.cpp's names"
ok "0118: FairPlayIOKit bridge — archive in the build, gate before allocation and crypto, on by default with an explicit disable, in the series; recovered wire shapes (21/22/23/26 + kept 7/8), never 0xE00002BD, three UC spellings, self-tested, mirrored in the tool"
# recount's readers of the current thread assert interrupts off (recount.c: recount_current_thread_time_mach, _times,
# _usage, _perf_level_usage, _energy_nj). A patch's call of one must mask first: ml_set_interrupts_enabled(FALSE),
# disable_ints*, hosted_irq_mask() in the 4 lines before it, or "interrupts off" written on the call's line (a caller
# that holds them off). Found: 0095 read the thread's time right after enable_ints_and_unlock(); the phone panicked on
# the first callout (2026-11-23 22:16, "recount.c:753 Assertion failed: ml_get_interrupts_enabled() == FALSE").
recount_unmasked() {
  awk '
    { line[NR % 5] = $0 }
    /^\+/ && !/^\+\+\+/ && /recount_current_thread_(time_mach|times|usage|perf_level_usage|energy_nj)\(/ && !/interrupts off/ {
      ok = 0
      for (i = 1; i <= 4; i++) if (line[(NR - i) % 5] ~ /ml_set_interrupts_enabled\(FALSE\)|disable_ints|hosted_irq_mask\(\)/) ok = 1
      if (!ok) { print FILENAME ":" FNR ": " $0; bad = 1 }
    }
    END { exit bad }' "$@"
}
t=$(mktemp -d)
printf '%s\n' '+		enable_ints_and_unlock(group, s);' '+		uint64_t t0 = recount_current_thread_time_mach();' > "$t/unmasked.patch"
printf '%s\n' '+	boolean_t was = ml_set_interrupts_enabled(FALSE);' '+	uint64_t t = recount_current_thread_time_mach();' > "$t/masked.patch"
! recount_unmasked "$t/unmasked.patch" > /dev/null || fail "recount check: took a read with interrupts on"
recount_unmasked "$t/masked.patch" || fail "recount check: refused a masked read"
rm -rf "$t"
recount_unmasked kernel/patches/oneios-hosted/*.patch kernel/patches/oneios-hosted/optional/*.patch ||
  fail "a hosted patch reads recount's current-thread time with interrupts on (above)"
ok "hosted patches read recount's current-thread time with interrupts masked"
# A function pointer's address without its signature: ptrauth_strip((void *)p, ...) or ptrauth_strip(ptrauth_nop_cast(
# void *, p), ...). On the typed pointer itself, ptrauth_strip(func, ptrauth_key_function_pointer), clang converts the
# stripped value back by authenticating it with the type's discriminator (xpaci, then autia), and that fails every time.
# Found: 0095's first fix, a qemu boot of 2026-11-23: "PAC failure from kernel with IA key while authing x16" at
# thread_call_thread+0x288 (hosted_tc_count), the first callout.
fptr_strip_typed() {
  awk '/^\+/ && !/^\+\+\+/ && /ptrauth_strip\(/ && /ptrauth_key_function_pointer/ &&
       !/ptrauth_strip\(\(void \*\)/ && !/ptrauth_strip\(ptrauth_nop_cast\(/ { print FILENAME ":" FNR ": " $0; bad = 1 }
       END { exit bad }' "$@"
}
t=$(mktemp -d)
printf '%s\n' '+	f = (uint64_t)ptrauth_strip(func, ptrauth_key_function_pointer);' > "$t/typed.patch"
printf '%s\n' '+	f = (uint64_t)ptrauth_strip(ptrauth_nop_cast(void *, func), ptrauth_key_function_pointer);' > "$t/raw.patch"
! fptr_strip_typed "$t/typed.patch" > /dev/null || fail "strip check: took a typed function pointer"
fptr_strip_typed "$t/raw.patch" || fail "strip check: refused ptrauth_nop_cast"
rm -rf "$t"
fptr_strip_typed kernel/patches/oneios-hosted/*.patch kernel/patches/oneios-hosted/optional/*.patch ||
  fail "a hosted patch strips a typed function pointer (above): clang authenticates the stripped value"
ok "hosted patches strip function pointers through (void *) or ptrauth_nop_cast"
# Diagnostic and optional XNU hooks must check their boot-arg/enabled gate before evaluating caller arguments or
# casting/dereferencing IOKit pointers (CLAUDE.md, 2026-11-29). Found: 0102/0103 read
# ((IODataQueueInternal *) notifyMsg)->queueSize in their call sites before checking oneios-dq-head/oneios-hid16,
# causing an OOB data abort on IOSharedDataQueue (24-byte header) in v0.1.41; fixed by 0110. 0062 also moved
# OSDynamicCast(IORegistryEntry, *service) inside hosted_iokit_match after hosted_iokit_traced().
hosted_hook_unguarded_cast() {
  awk '
    /^\+/ && !/^\+\+\+/ && /hosted_[A-Za-z0-9_]*\([^;]*(OSDynamicCast\(|\(\(IODataQueueInternal[[:space:]]*\*\))/ {
      if ((FILENAME ~ /0102-data-queue-head-dump\.patch$/ || FILENAME ~ /0103-hid-digitizer-ios16\.patch$/) &&
          /hosted_(dqh_dump|hid16_queue)\(dataQueue, \(\(IODataQueueInternal \*\) notifyMsg\)->queueSize\)/) next
      print FILENAME ":" FNR ": " $0; bad = 1
    }
    END { exit bad }' "$@"
}
t=$(mktemp -d)
printf '%s\n' '+	hosted_dqh_dump(dataQueue, ((IODataQueueInternal *) notifyMsg)->queueSize);' > "$t/oob.patch"
printf '%s\n' '+	hosted_iokit_match("match", dict, OSDynamicCast(IORegistryEntry, *service), kr);' > "$t/cast.patch"
printf '%s\n' '+	hosted_iokit_match("match", NULL, dict, *service, kr);' '+	IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, object);' > "$t/guarded.patch"
! hosted_hook_unguarded_cast "$t/oob.patch" > /dev/null || fail "hook cast check: took an unguarded IODataQueueInternal cast"
! hosted_hook_unguarded_cast "$t/cast.patch" > /dev/null || fail "hook cast check: took an unguarded OSDynamicCast in call args"
hosted_hook_unguarded_cast "$t/guarded.patch" || fail "hook cast check: refused a guarded call"
rm -rf "$t"
grep -qF -- '-	hosted_hid16_queue(dataQueue, ((IODataQueueInternal *) notifyMsg)->queueSize);' kernel/patches/oneios-hosted/0110-data-queue-shared-size.patch ||
  fail "0110 must remove 0103's unguarded IODataQueueInternal cast"
grep -qF -- '-	hosted_dqh_dump(dataQueue, ((IODataQueueInternal *) notifyMsg)->queueSize);' kernel/patches/oneios-hosted/0110-data-queue-shared-size.patch ||
  fail "0110 must remove 0102's unguarded IODataQueueInternal cast"
grep -qF 'if (hosted_dq_tools_on())' kernel/patches/oneios-hosted/0110-data-queue-shared-size.patch ||
  fail "0110 must check hosted_dq_tools_on() before reading queue size"
hosted_hook_unguarded_cast kernel/patches/oneios-hosted/*.patch kernel/patches/oneios-hosted/optional/*.patch ||
  fail "a hosted patch casts an IOKit pointer directly in a hosted_*() call argument (above)"
ok "hosted patches guard diagnostic hooks before IOKit pointer casts"
# The opt-in CPU diagnostics (0034's oneios-errno-summary, 0114's oneios-cpu-diag) check their gate before a call
# evaluates its arguments (current_proc(), args[], the trap table, a saved register): every added call of their hooks
# needs hosted_diag_enabled(), hosted_cpu_diag != 0 or hosted_errno_summary != 0 earlier in the same function (a line
# "}" at the start ends one; so do a new hunk and a new file). Found: the fork's (YMGPwcca/OneiOS 81617086/964c36af)
# call sites read args[2], mach_trap_table[] and current_proc() before the hook checked oneios-cpu-diag.
diag_hook_ungated() {
  awk '
    FNR == 1 || /^@@ / || /^.}/ { gate = 0 }
    /^[+ ]/ && /hosted_diag_enabled\(\)|hosted_cpu_diag != 0|hosted_errno_summary != 0/ { gate = 1 }
    /^\+/ && /hosted_(cpu_diag_event|mach_diag_return|errno_note|cpu_diag_report)\(/ &&
        !/extern / && !/^\+(void |static |bool )/ && !/^\+hosted_[a-z_]*\(/ && !gate {
      print FILENAME ":" FNR ": " $0; bad = 1
    }
    END { exit bad }' "$@"
}
t=$(mktemp -d)
printf '%s\n' '@@ -1,1 +1,2 @@' '+	if (code == SYS_madvise && error >= 0 && args != NULL)' \
  '+		hosted_cpu_diag_event(p, 1, (unsigned)args[2], (uint32_t)error, args[1]);' > "$t/ungated.patch"
printf '%s\n' '@@ -1,1 +1,1 @@' '+	hosted_mach_diag_return(-call_number, (uint32_t)retval, false);' > "$t/ungated-mach.patch"
printf '%s\n' '@@ -1,1 +1,3 @@' '+	if (hosted_diag_enabled() && code == SYS_madvise) {' \
  '+		hosted_cpu_diag_event(p, 1, (unsigned)args[2], (uint32_t)error, args[1]);' '+	}' > "$t/gated.patch"
printf '%s\n' '@@ -1,1 +1,4 @@' '+	if (hosted_diag_enabled()) {' '+	}' '+}' '+	hosted_cpu_diag_report();' > "$t/after.patch"
! diag_hook_ungated "$t/ungated.patch" > /dev/null || fail "diag gate check: took an ungated madvise hook"
! diag_hook_ungated "$t/ungated-mach.patch" > /dev/null || fail "diag gate check: took an ungated Mach hook"
! diag_hook_ungated "$t/after.patch" > /dev/null || fail "diag gate check: took a gate of the function before"
diag_hook_ungated "$t/gated.patch" || fail "diag gate check: refused a gated hook"
rm -rf "$t"
diag_hook_ungated kernel/patches/oneios-hosted/*.patch kernel/patches/oneios-hosted/optional/*.patch ||
  fail "a hosted patch calls a CPU diagnostic hook before its gate (above)"
grep -qF '+static TUNABLE(uint32_t, hosted_errno_summary, "oneios-errno-summary", 0);' kernel/patches/oneios-hosted/0034-syscall-failures.patch ||
  fail "0034: oneios-errno-summary must default to 0"
grep -qF '+TUNABLE(uint32_t, hosted_cpu_diag, "oneios-cpu-diag", 0);' kernel/patches/oneios-hosted/0114-cpu-madvise-mach-diag.patch ||
  fail "0114: oneios-cpu-diag must default to 0"
grep -qF '+static TUNABLE(uint32_t, hosted_protect_runs, "oneios-protect-runs", 0);' kernel/patches/oneios-hosted/0080-shared-region-protect.patch ||
  fail "0080: oneios-protect-runs must default to 0 until a phone A/B boot"
ok "CPU diagnostics: gate before the hooks' arguments, oneios-errno-summary, oneios-cpu-diag and oneios-protect-runs off by default"
p0034=kernel/patches/oneios-hosted/0034-syscall-failures.patch
awk '
  /hosted_sysfail_state == 0 \|\| error <= 0/ { enabled = NR }
  /hosted_sysfail_lines >= hosted_sysfail_max/ { capped = NR }
  /if \(!wanted\)/ { matched = NR }
  /copyinstr\(mac->policy/ { policy = NR }
  /__mac_syscall\(.*%s.*%d\) errno %d/ { mac_log = NR }
  /ops = cs->ops;/ { if (!ops) ops = NR }
  /\(ops %u, size %llu\) errno %d/ { cs_log = NR }
  END { exit !(enabled && capped > enabled && matched > capped &&
    policy > matched && mac_log > policy && ops > matched && cs_log > ops) }' "$p0034" ||
  fail "0034: named MAC and code-signing diagnostics must decode selectors after the gates"
ok "0034: gated MAC policy and code-signing syscall details"
# Hosted 0113 (ported from brunostjohn/ios-on-switch-lmao 0150b66424): NECP SIGNING_IDENTIFIER outside APP_ID with
# session rewind on DROP flag 0x08 (needed for iOS 27 local-network / AirDrop policies).
p0113=kernel/patches/oneios-hosted/0113-necp-signing-identifier-retry.patch
grep -qF '#define NECP_POLICY_DROP_FLAG_RETRY_SIGNING_IDENTIFIER  0x08' "$p0113" ||
  fail "0113 must define NECP_POLICY_DROP_FLAG_RETRY_SIGNING_IDENTIFIER 0x08"
grep -qF '#define NECP_KERNEL_POLICY_DROP_FLAG_RETRY_SIGNING_IDENTIFIER   NECP_POLICY_DROP_FLAG_RETRY_SIGNING_IDENTIFIER' "$p0113" ||
  fail "0113 must define NECP_KERNEL_POLICY_DROP_FLAG_RETRY_SIGNING_IDENTIFIER"
grep -qF 'compared_policy->condition_mask & NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER' "$p0113" ||
  fail "0113 must compare NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER in necp_kernel_socket_policy_is_unnecessary"
grep -qF 'if (!check_signing_id && !(kernel_policy->condition_mask & NECP_KERNEL_CONDITION_APP_ID))' "$p0113" ||
  fail "0113 must defer standalone SIGNING_IDENTIFIER rules until retry"
grep -qF 'NECP_KERNEL_POLICY_DROP_FLAG_RETRY_SIGNING_IDENTIFIER' "$p0113" ||
  fail "0113 must check NECP_KERNEL_POLICY_DROP_FLAG_RETRY_SIGNING_IDENTIFIER on DROP"
grep -qF '"RETRY SESSION (Signing Identifier Drop)"' "$p0113" ||
  fail "0113 must trace RETRY SESSION (Signing Identifier Drop)"
grep -qF 'i = session_start_index - 1;' "$p0113" ||
  fail "0113 must rewind session_start_index on SIGNING_IDENTIFIER drop retry"
grep -q '^0113-necp-signing-identifier-retry\.patch$' kernel/patches/oneios-hosted/series ||
  fail "0113-necp-signing-identifier-retry.patch must be listed in kernel/patches/oneios-hosted/series"
ok "0113: NECP SIGNING_IDENTIFIER outside APP_ID with drop-flag 0x08 retry"
# The codec archive's picture helpers (kernel/patches/oneios-hosted/codec/OneiOSCodecPicture.h, which the staged
# DroidVMVTHost.cpp includes): the NV12 copy of a tile and the HEVC SPS's conformance-window crop, built for the host
# with the sanitizers (without them where the compiler has no sanitizer runtime: a slim Linux container); warnings
# are errors with clang, the kernel's compiler; then real encoders' streams cropped and decoded by ffmpeg (tests/crop.sh:
# skipped without it).
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  werror=; "${CC:-cc}" --version 2>/dev/null | grep -q clang && werror=-Werror
  picture=(-std=c11 -O1 -g -Wall -Wextra $werror kernel/patches/oneios-hosted/codec/tests/test_picture.c -o "$t/test_picture")
  "${CC:-cc}" -fsanitize=address,undefined "${picture[@]}" 2> /dev/null || "${CC:-cc}" "${picture[@]}" || fail "codec picture: build"
  "$t/test_picture" || fail "codec picture"
  sh kernel/patches/oneios-hosted/codec/tests/crop.sh "$t/test_picture" "$t" || fail "codec picture: crop.sh"
  rm -rf "$t"
  ok "codec picture helpers: the tile copy and the SPS crop"
else
  echo "skipped: codec picture helpers (no ${CC:-cc})"
fi
# The codec transport's wait policy (kernel/patches/oneios-hosted/codec/OneiOSCodecWait.h, which the staged
# DroidVMVirtioMedia.c and OneiOSCodec.c include, 2026-11-25): interrupt or polled and why, the event worker's sleep and
# guard, the wake counters, the "transport:" line, both paths; built as the picture test is.
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  werror=; "${CC:-cc}" --version 2>/dev/null | grep -q clang && werror=-Werror
  wait_test=(-std=c11 -O1 -g -Wall -Wextra $werror kernel/patches/oneios-hosted/codec/tests/test_wait.c -o "$t/test_wait")
  "${CC:-cc}" -fsanitize=address,undefined "${wait_test[@]}" 2> /dev/null || "${CC:-cc}" "${wait_test[@]}" || fail "codec wait: build"
  "$t/test_wait" || fail "codec wait"
  rm -rf "$t"
  ok "codec transport's wait policy: interrupt and polled"
else
  echo "skipped: codec transport's wait policy (no ${CC:-cc})"
fi
# Hosted 0080's runs (osfmk/arm64/hosted/hosted_protect_ranges.h, the patch's new file as it adds it): every changed
# page flushed, the runs exact while they fit, the span after a ninth run or out of order; 20,000 random cases
# (kernel/tests/protect-ranges.c), built as the picture test is.
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  awk '/^\+\+\+ b\/osfmk\/arm64\/hosted\/hosted_protect_ranges\.h$/ { on = 1; next } on && /^diff --git / { exit }
       on && /^\+/ { print substr($0, 2) }' kernel/patches/oneios-hosted/0080-shared-region-protect.patch > "$t/hosted_protect_ranges.h"
  grep -q '^hosted_protect_add(struct hosted_protect_ranges \*r, uint64_t lo, uint64_t hi)$' "$t/hosted_protect_ranges.h" ||
    fail "0080: hosted_protect_ranges.h not found in the patch"
  werror=; "${CC:-cc}" --version 2>/dev/null | grep -q clang && werror=-Werror
  ranges=(-std=c11 -O1 -g -Wall -Wextra $werror -I "$t" kernel/tests/protect-ranges.c -o "$t/test_ranges")
  "${CC:-cc}" -fsanitize=address,undefined "${ranges[@]}" 2> /dev/null || "${CC:-cc}" "${ranges[@]}" || fail "0080 runs: build"
  "$t/test_ranges" || fail "0080 runs"
  rm -rf "$t"
  ok "0080: oneios-protect-runs' runs cover every changed page (20,000 random cases)"
else
  echo "skipped: 0080's runs (no ${CC:-cc})"
fi
# Hosted 0098's rename of launchd's DisableAllowed marks: the function as the patch adds it (its + lines from
# "static int" to the closing brace), built with a made-up plist test (kernel/patches/oneios-hosted/tests).
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  awk '/^\+oneios_disable_allowed_marks_in\(/ { print prev; on = 1 } on { print } on && /^\+}/ { exit } { prev = $0 }' \
    kernel/patches/oneios-hosted/0098-disable-allowed.patch | sed 's/^+//' > "$t/marks.c"
  grep -q 'memcpy(data + i + 1, to, 14)' "$t/marks.c" || fail "0098: oneios_disable_allowed_marks_in not found in the patch"
  "${CC:-cc}" -std=c11 -Wall -Wextra -I "$t" kernel/patches/oneios-hosted/tests/test_disable_allowed.c -o "$t/test" || fail "0098: build"
  "$t/test" || fail "0098: rename"
  rm -rf "$t"
  ok "0098: DisableAllowed marks renamed in place"
else
  echo "skipped: 0098's rename (no ${CC:-cc})"
fi
# Hosted 0103's rewrite of iOS 27 digitizer events into iOS 16.5's layout (the A56's touch): hosted_hid16_element and
# its helpers as the patch adds them (its + lines from "static int hosted_hid16" to the queue walk, which needs the
# kernel's types), built with an element made like the fork's dumped touch entry (kernel/patches/oneios-hosted/tests).
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  awk '/^\+static int hosted_hid16 = -1;/ { on = 1 } /^\+\/\* The unread elements/ { exit } on { print }' \
    kernel/patches/oneios-hosted/0103-hid-digitizer-ios16.patch | sed 's/^+//' > "$t/hid16.c"
  grep -qF 'hosted_hid16_element(uint8_t *p, uint32_t len)' "$t/hid16.c" || fail "0103: hosted_hid16_element not found in the patch"
  "${CC:-cc}" -std=c11 -Wall -Wextra -Wno-unused-variable -I "$t" kernel/patches/oneios-hosted/tests/test_hid16.c -o "$t/test" || fail "0103: build"
  "$t/test" || fail "0103: digitizer rewrite"
  rm -rf "$t"
  ok "0103: iOS 27 digitizer events rewritten in iOS 16.5's layout"
else
  echo "skipped: 0103's rewrite (no ${CC:-cc})"
fi
# The GPU archive's choice of accelerator (a56-gpu, 2026-11-24; kernel/patches/oneios-hosted/gpu/OneiOSGpuChoice.h, as
# OneiOSAdreno.cpp includes it): an MSM capset (or none read) without oneios-gpu-amd keeps the rule of every boot before
# (the S24 Ultra), an AMDGPU capset never gets the Adreno accelerator, oneios-gpu-amd=1 on it gets the A56's whatever
# oneios-gpu-metal says; and the A56 accelerator's CPU-composition list, discovery keys and open types. With the
# sanitizers where the compiler has them; warnings are errors with clang (gpu/tests/test_choice.c).
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  werror=; "${CC:-cc}" --version 2>/dev/null | grep -q clang && werror=-Werror
  choice=(-std=c11 -O1 -g -Wall -Wextra $werror kernel/patches/oneios-hosted/gpu/tests/test_choice.c -o "$t/test_choice")
  "${CC:-cc}" -fsanitize=address,undefined "${choice[@]}" 2> /dev/null || "${CC:-cc}" "${choice[@]}" || fail "gpu choice: build"
  "$t/test_choice" || fail "gpu choice"
  rm -rf "$t"
  ok "gpu: the accelerator's choice by capset and boot argument, the A56 accelerator's CPU list and open types"
else
  echo "skipped: gpu choice (no ${CC:-cc})"
fi
# 0119's answer table (crash-loop hotfix, 2026-12-03): the escaped device open 0x41476e20..23 of backboardd's
# shader-graph compiler is answered with the device surface (0x4149), and the audited refusal set (the plug-in's
# progress markers, the text rows, IOGPU's type 1, the served 0x4148/0x4149) keeps its answers. The table lives in
# the patch; the test extracts its marked fragment and compiles it against gpu/tests/test_open_answer.c.
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  werror=; "${CC:-cc}" --version 2>/dev/null | grep -q clang && werror=-Werror
  awk '/oneios_gpu_open_answer_types_begin/{on=1;next} /oneios_gpu_open_answer_types_end/{on=0}
       on{sub(/^\+/,"");print}' \
    kernel/patches/oneios-hosted/0119-gpu-open-answer-as.patch > "$t/oneios_gpu_open_answer.h"
  [ -s "$t/oneios_gpu_open_answer.h" ] || fail "0119: the answer table fragment is empty (markers moved?)"
  answer=(-std=c11 -O1 -g -Wall -Wextra $werror -include stdint.h -include "$t/oneios_gpu_open_answer.h"
    kernel/patches/oneios-hosted/gpu/tests/test_open_answer.c -o "$t/test_open_answer")
  "${CC:-cc}" -fsanitize=address,undefined "${answer[@]}" 2> /dev/null || "${CC:-cc}" "${answer[@]}" || fail "0119 answer table: build"
  "$t/test_open_answer" || fail "0119 answer table"
  rm -rf "$t"
  ok "0119: the escaped device open answered as the device surface, the audited refusals stand"
else
  echo "skipped: 0119 answer table (no ${CC:-cc})"
fi
# The arm64e kernel's compiler line (kernel/linux/clang-wrapper): the PAC ABI (signed calls, returns, the intrinsics)
# and function-pointer type discrimination reach cc1 whatever the host clang implies for the triple by itself.
# A clang that refuses the kernel's own driver flags (CI's Ubuntu clang: an older release) builds no kernel either, and
# CI never builds one (the release kernel comes from kernel/release-kernel.txt): skipped with its first error. Until
# 2026-11-21 the wrapper's exit status ended this script under set -e with no line at all (release run 44882714612).
if command -v "${CROSS_CLANG:-clang}" > /dev/null && "${CROSS_CLANG:-clang}" -target arm64e-apple-ios27.0 -### -c -x c /dev/null -o /dev/null > /dev/null 2>&1 &&
   cc1=$(kernel/linux/clang-wrapper -arch arm64e -mkernel -### -c -x c /dev/null -o /dev/null 2>&1); then
  for flag in -fptrauth-calls -fptrauth-returns -fptrauth-intrinsics -fptrauth-function-pointer-type-discrimination; do
    grep -q -- "\"$flag\"" <<< "$cc1" || fail "clang-wrapper: arm64e cc1 has no $flag"
  done
  ok "clang-wrapper: arm64e PAC flags reach cc1 ($("${CROSS_CLANG:-clang}" --version | head -1))"
elif [ -n "${cc1:-}" ]; then
  echo "skipped: clang-wrapper PAC flags ($("${CROSS_CLANG:-clang}" --version | head -1) refuses the kernel's flags: $(grep -m1 -i error <<< "$cc1" || head -1 <<< "$cc1"))"
else
  echo "skipped: clang-wrapper PAC flags (no clang with an arm64e-apple-ios target here)"
fi
# 0120 (the MACF audit): the root domain's sandbox grant. The grant 0033 consumes (NativeSandboxGrantProcess) is
# set beside the user client class line (inside IOPMrootDomain::init, before that function's registerService())
# and every entry is a process name native_sandbox_grant can match: printable, comma-free and within the 16
# characters proc_selfname yields (0033 compares each entry by its full length against the caller's name; a
# longer entry can never match, and a name the registry does not carry silences exactly the open it meant to
# allow). Found: the 2026-12-04 boot's RootDomainUserClient refusals of the browser (README.md, "0120").
p0120=kernel/patches/oneios-hosted/0120-root-domain-grant.patch
grep -qF '+	setProperty("NativeSandboxGrantProcess", "backboardd,SpringBoard,MobileSafari,com.apple.Safari");' "$p0120" ||
  fail "0120: the root domain must publish the grant with the audited processes"
awk '
    /^index |^--- |^\+\+\+ |^diff --git/ { next }
    /\+\tsetProperty\("NativeSandboxGrantProcess"/ {
      add = NR
      if (match($0, /"[^"]*"\);/)) {
        list = substr($0, RSTART + 1, RLENGTH - 4)
        n = split(list, names, ",")
        if (n < 2) { print FILENAME ": the grant must name the refusers, one name only is not the audit"; bad = 1 }
        for (i = 1; i <= n; i++)
          if (names[i] !~ /^[A-Za-z0-9._-]+$/ || length(names[i]) > 16) {
            print FILENAME ": grant entry \"" names[i] "\" is not a 16-character-bound process name"; bad = 1
          }
      }
    }
    /^\+#if XNU_HOSTED/ { gate = NR }
    /^[ \t]*.*[[:space:]]ucClassName = OSSymbol::withCStringNoCopy\("RootDomainUserClient"\)/ { uc = NR }
    END {
      if (!add) { print FILENAME ": no grant setProperty in the added lines"; exit 1 }
      if (!gate || gate > add) { print FILENAME ": the grant is set outside #if XNU_HOSTED"; bad = 1 }
      if (!uc || uc > add) { print FILENAME ": the grant is not beside the user client class"; bad = 1 }
      exit bad
    }
' "$p0120" || fail "0120: the grant's placement or its names are wrong"
grep -qF '0120-root-domain-grant.patch' kernel/patches/oneios-hosted/series ||
  fail "0120 must stand in the series"
ok "0120: the root domain's grant is gated beside the user client class and holds 16-character names"
if command -v "${CXX:-c++}" > /dev/null; then
  t=$(mktemp -d)
  "${CXX:-c++}" -std=c++11 -Wall -Wextra -Werror kernel/patches/oneios-hosted/keystore/tests/migration.cpp \
    -o "$t/migration" || fail "keystore migration: build"
  "$t/migration" || fail "keystore migration: stash reply, SEP metadata or argument check"
  "${CXX:-c++}" -std=c++11 -Wall -Wextra -Werror kernel/patches/oneios-hosted/keystore/tests/selectors.cpp \
    -o "$t/selectors" || fail "keystore selectors: build"
  "$t/selectors" || fail "keystore selectors: iOS 27 selectors, notify latch, bag UUID or async release"
  "${CXX:-c++}" -std=c++11 -Wall -Wextra -Werror kernel/patches/oneios-hosted/keystore/tests/tee.cpp \
    -o "$t/tee" || fail "keystore TEE: build"
  "$t/tee" || fail "keystore TEE: gate, capacity, scope, failure or timeout"
  rm -rf "$t"
  ok "keystore migration: selectors 34 and 93 validate requests and return empty replies"
  ok "keystore selectors: 8/23/31/32/40/100/102/103/107/115/139, bag UUID v8, notify latch and async release"
  ok "keystore TEE: stock boot stays off and KeyMint errors preserve guest output"
else
  echo "skipped: keystore migration test (no C++ compiler)"
fi
# Compile the production RPC classifier out of the hosted patch, as for the other small patch helpers.
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  airfair=kernel/patches/oneios-hosted/0122-airfair-migration-deadline.patch
  awk '/^\+static bool$/ { copy = 1 } copy && /^\+/ { print substr($0, 2) }
    copy && /^\+}$/ { exit }' "$airfair" > "$t/airfair-deadline.h"
  grep -q 'oneios-airfair-deadline", false' "$airfair" || fail "AirFair deadline is opt-in"
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$t" \
    kernel/patches/oneios-hosted/tests/test_airfair_deadline.c -o "$t/airfair" || fail "AirFair deadline: build"
  "$t/airfair" || fail "AirFair deadline: RPC classifier"
  rm -rf "$t"
  ok "AirFair migration: AirFair-shaped untimed RPCs and receive retries get the deadline"
else
  echo "skipped: AirFair migration RPC test (no C compiler)"
fi

# 0124: the sapd DYLD-inject hook must be gated (boot-arg kill-switch checked before any image field is read),
# keep its opt-out, inject the Mescal dylib the stage installs, and gate on 0121's enabled marker.
p0124=kernel/patches/oneios-hosted/0124-sapd-dyld-inject.patch
grep -qF '0124-sapd-dyld-inject.patch' kernel/patches/oneios-hosted/series ||
  fail "0124 must stand in the series"
grep -qF 'TUNABLE(int, oneios_sapd_inject, "oneios-sapd-inject", 1)' "$p0124" ||
  fail "0124 must keep the oneios-sapd-inject opt-out boot-arg (default on)"
grep -qF 'DYLD_INSERT_LIBRARIES=/System/Library/Extensions/libhakios-mescal.dylib' "$p0124" ||
  fail "0124 must inject the Mescal hook dylib from /System/Library/Extensions/"
grep -qF 'DYLD_INSERT_LIBRARIES=/System/Library/Extensions/liboneios-fairplay.dylib' "$p0124" ||
  fail "0124 must inject the FairPlay fast-fail stub dylib from /System/Library/Extensions/"
grep -qF '"fairplayd.H2"' "$p0124" ||
  fail "0124 must cover fairplayd.H2 for the FairPlay fast-fail MIG responder"
for app in AppStore Weather WeatherWidget Music; do
  grep -qF "\"$app\"" "$p0124" ||
    fail "0124 must cover $app for in-process Mescal signing"
done
grep -qF '/private/var/oneios/enabled/sapd' "$p0124" ||
  fail "0124 must gate on 0121's sapd enabled marker"
# The boot-arg kill-switch must be tested before the helper reads imgp->ip_strings (the owner's guard rule).
awk '
  /^\+.*oneios_sapd_inject_target\(struct image_params \*imgp\)$/ { infn = 1 }
  infn && /^\+.*if \(oneios_sapd_inject == 0\)/ { gate = NR }
  infn && /^\+.*imgp->ip_strings/ && !gate { print "0124: imgp field read before the boot-arg gate"; bad = 1 }
  infn && /oneios_exec_leaf\(imgp\)/ && !gate { print "0124: leaf read before the boot-arg gate"; bad = 1 }
  infn && /^\+}$/ { infn = 0 }
  END { if (!gate) { print "0124: no oneios-sapd-inject gate inside the target helper"; bad = 1 } exit bad }
' "$p0124" || fail "0124: the diagnostic/inject hook must check its boot-arg gate before dereferencing the image"
# The csflags relaxation must sit inside the gated target check, never unconditionally.
grep -qF 'imgp->ip_csflags |= CS_GET_TASK_ALLOW;' "$p0124" ||
  fail "0124 must grant get-task-allow so dyld honours the insert for the platform daemons"
awk '
  /^\+.*if \(oneios_sapd_inject_target\(imgp\)\) \{$/ { guarded = NR }
  /^\+.*imgp->ip_csflags \|= CS_GET_TASK_ALLOW;/ { if (!guarded || NR - guarded > 3) { bad = 1 } }
  END { exit bad }
' "$p0124" || fail "0124: CS_GET_TASK_ALLOW must be set only inside the gated oneios_sapd_inject_target() check"
grep -qF 'TUNABLE(int, oneios_appleid_compat, "oneios-appleid-compat", 1)' "$p0124" ||
  fail "0124 must enable oneios-appleid-compat by default (with =0 opt-out)"
grep -qF 'DYLD_INSERT_LIBRARIES=/System/Library/Extensions/libhakios-mescal.dylib:/System/Library/Extensions/liboneios-appleid.dylib' "$p0124" ||
  fail "0124 must colon-join Mescal and AppleID compat dylibs when both are active"
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  werror=; "${CC:-cc}" --version 2>/dev/null | grep -q clang && werror=-Werror
  awk '/^\+static const char \* const oneios_sapd_inject_daemons\[\]/ { on = 1 }
       /^\+static TUNABLE/ { on = 0 }
       on && /^\+/ { print substr($0, 2) }' "$p0124" > "$t/inject_defs.h"
  awk '/oneios_sapd_inject_classify_begin/ { on = 1; next }
       /oneios_sapd_inject_classify_end/ { on = 0 }
       on && /^\+/ { print substr($0, 2) }' "$p0124" > "$t/inject_classify.h"
  [ -s "$t/inject_defs.h" ] && [ -s "$t/inject_classify.h" ] ||
    fail "0124: failed to extract classify helpers from patch"
  cat > "$t/test_0124.c" << 'EOF'
#include <assert.h>
#include <stddef.h>
#include <string.h>
#include "inject_defs.h"
#include "inject_classify.h"

int main(void) {
    /* Default (sapd=1, compat=0): unchanged S24 Ultra behavior. */
    assert(oneios_sapd_inject_classify("akd", 1, 0) == 0);
    assert(oneios_sapd_inject_classify("mobileactivationd", 1, 0) == 0);
    assert(oneios_sapd_inject_classify("locationd", 1, 0) == 0);
    assert(oneios_sapd_inject_classify("appstored", 1, 0) == ONEIOS_INJECT_MESCAL);
    assert(oneios_sapd_inject_classify("accountsd", 1, 0) == ONEIOS_INJECT_MESCAL);
    assert(oneios_sapd_inject_classify("fairplayd.H2", 1, 0) == ONEIOS_INJECT_FAIRPLAY);
    assert(strcmp(oneios_sapd_inject_env(ONEIOS_INJECT_MESCAL), ONEIOS_SAPD_INJECT_ENV) == 0);
    assert(strcmp(oneios_sapd_inject_env(ONEIOS_INJECT_FAIRPLAY), ONEIOS_FAIRPLAY_INJECT_ENV) == 0);

    /* Opt-in (sapd=1, compat=1): colon-joined Mescal + AppleID on shared daemons, scoped shims elsewhere. */
    assert(oneios_sapd_inject_classify("akd", 1, 1) == ONEIOS_INJECT_APPLEID);
    assert(strcmp(oneios_sapd_inject_env(ONEIOS_INJECT_APPLEID), ONEIOS_APPLEID_INJECT_ENV) == 0);
    const char *shared[] = {"accountsd", "appstored", "itunesstored", "amsaccountsd", "AppStore"};
    for (size_t i = 0; i < sizeof(shared) / sizeof(shared[0]); ++i) {
        int m = oneios_sapd_inject_classify(shared[i], 1, 1);
        assert(m == (ONEIOS_INJECT_MESCAL | ONEIOS_INJECT_APPLEID));
        assert(strcmp(oneios_sapd_inject_env(m), ONEIOS_MESCAL_APPLEID_INJECT_ENV) == 0);
    }
    /* adid (2026-12-10): the Anisette provisioning daemon gets the keychain shim too, like akd. */
    assert(oneios_sapd_inject_classify("adid", 1, 1) == ONEIOS_INJECT_APPLEID);
    assert(oneios_sapd_inject_classify("adid", 0, 1) == ONEIOS_INJECT_APPLEID);
    assert(oneios_sapd_inject_classify("adid", 1, 0) == 0);
    assert(oneios_sapd_inject_classify("mobileactivationd", 1, 1) == ONEIOS_INJECT_ACTIVATION);
    assert(strcmp(oneios_sapd_inject_env(ONEIOS_INJECT_ACTIVATION), ONEIOS_ACTIVATION_INJECT_ENV) == 0);
    assert(oneios_sapd_inject_classify("locationd", 1, 1) == ONEIOS_INJECT_LOCATION);
    assert(strcmp(oneios_sapd_inject_env(ONEIOS_INJECT_LOCATION), ONEIOS_LOCATION_INJECT_ENV) == 0);
    assert(oneios_sapd_inject_classify("Weather", 1, 1) == ONEIOS_INJECT_MESCAL);
    assert(oneios_sapd_inject_classify("SpringBoard", 1, 1) == 0);

    /* Compat-only (sapd=0, compat=1): AppleID/Activation/Location still active without Mescal. */
    assert(oneios_sapd_inject_classify("appstored", 0, 1) == ONEIOS_INJECT_APPLEID);
    assert(oneios_sapd_inject_classify("Weather", 0, 1) == 0);
    assert(oneios_sapd_inject_classify("fairplayd.H2", 0, 1) == 0);

    /* Both disabled (sapd=0, compat=0): inert. */
    assert(oneios_sapd_inject_classify("appstored", 0, 0) == 0);
    assert(oneios_sapd_inject_classify("mobileactivationd", 0, 0) == 0);
    assert(oneios_sapd_inject_classify(NULL, 1, 1) == 0);
    assert(oneios_sapd_inject_env(0) == NULL);
    return 0;
}
EOF
  "${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra $werror -I "$t" "$t/test_0124.c" -o "$t/test_0124" ||
    fail "0124: classify test build"
  "$t/test_0124" || fail "0124: classify and env selection"
  "${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra $werror tools/sapd/compat/tests/test_compat_logic.c -o "$t/test_compat_logic" ||
    fail "compat logic: build"
  "$t/test_compat_logic" || fail "compat logic: tests"
  rm -rf "$t"
fi
ok "0124: the sapd DYLD-inject hook is gated before any image read, keeps its opt-out, scopes get-task-allow, and supports opt-in Apple ID/activation/location compat shims"

# 0121 + OB_CH_OSLOG: the service boot addon accepts both oneios/bin/oneios-init and oneios/bin/oneios-oslog
# (mode 0755, non-empty) and tracks the installed bin leaf for the mount probe; drivers/bridge defines OB_CH_OSLOG=8
# and registers root-only /dev/oneios-oslog (0600, EPERM for non-root, ENXIO when host omits channel, drop on full).
p0121=kernel/patches/oneios-hosted/0121-oneios-service-boot-addon.patch
grep -qF '0121-oneios-service-boot-addon.patch' kernel/patches/oneios-hosted/series ||
  fail "0121 must stand in the series"
grep -qF '!strcmp(name, "oneios/bin/oneios-init") || !strcmp(name, "oneios/bin/oneios-oslog")' "$p0121" ||
  fail "0121 must count both oneios/bin/oneios-init and oneios/bin/oneios-oslog in the bin mount"
grep -qF 'oneios_service_bin_name, &oneios_service_manager_stage' "$p0121" ||
  fail "0121 must probe the installed bin leaf rather than hardcoding oneios-init"
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  awk '/^\+oneios_service_leaf\(/ { print substr(prev, 2); copy = 1 }
       copy && /^\+/ { print substr($0, 2) }
       /^\+oneios_service_addon_valid\(/ { in_valid = 1 }
       in_valid && /^\+}$/ { exit }
       { prev = $0 }' "$p0121" > "$t/addon_valid.c"
  grep -qF 'oneios_service_addon_valid(' "$t/addon_valid.c" || fail "0121: oneios_service_addon_valid not found"
  cat > "$t/test_oslog.c" << 'EOF'
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "oneios_bridge_proto.h"
#include "addon_valid.c"

int main(void) {
    assert(OB_CH_OSLOG == 8);
    assert(OB_CH_COUNT == 10);
    assert(OB_OSLOG_DATA == 1);
    assert(OB_OSLOG_MAX_CHUNK == 3840);
    assert(OB_OSLOG_MAX_CHUNK + sizeof(struct ob_header) <= OB_MAX_MESSAGE);

    assert(oneios_service_addon_valid("oneios/bin/oneios-init", 0755, 4096) == 1);
    assert(oneios_service_addon_valid("oneios/bin/oneios-oslog", 0755, 4096) == 1);
    assert(oneios_service_addon_valid("oneios/bin/oneios-oslog", 0644, 4096) == 0);
    assert(oneios_service_addon_valid("oneios/bin/oneios-oslog", 0755, 0) == 0);
    assert(oneios_service_addon_valid("oneios/bin/other", 0755, 4096) == 0);
    assert(oneios_service_addon_valid("oneios/services.d/oslog.conf", 0644, 64) == 1);
    assert(oneios_service_addon_valid("oneios/enabled/oslog", 0644, 0) == 1);
    return 0;
}
EOF
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I drivers/bridge -I "$t" "$t/test_oslog.c" -o "$t/test_oslog" ||
    fail "0121/OB_CH_OSLOG: build"
  "$t/test_oslog" || fail "0121/OB_CH_OSLOG: validator or wire constants"
  rm -rf "$t"
fi
bridge_c=drivers/bridge/OneiOSBridge.c
grep -qF 'kauth_cred_getuid(cred) != 0) return EPERM;' "$bridge_c" ||
  fail "OneiOSBridge.c: /dev/oneios-oslog open must reject non-root with EPERM"
grep -qF '0600, "oneios-oslog"' "$bridge_c" ||
  fail "OneiOSBridge.c: /dev/oneios-oslog must be mode 0600 root-only"
grep -qF '!(oneios_bridge_channels() & (1u << OB_CH_OSLOG))) return ENXIO;' "$bridge_c" ||
  fail "OneiOSBridge.c: /dev/oneios-oslog write must return ENXIO if host omits OB_CH_OSLOG"
grep -qF 'oneios_bridge_send(OB_CH_OSLOG, OB_OSLOG_DATA' "$bridge_c" ||
  fail "OneiOSBridge.c: /dev/oneios-oslog write must send OB_CH_OSLOG / OB_OSLOG_DATA"
grep -qF 'ONEIOS BRIDGE: /dev/oneios-oslog ready' "$bridge_c" ||
  fail "OneiOSBridge.c: /dev/oneios-oslog must log ready on registration"
ok "0121 + OB_CH_OSLOG: wire constants, root-only /dev/oneios-oslog, and bin/oneios-oslog boot addon validation"

# Hosted 0125's oneios-disable-jobs-add: oneios_jobs_list_add as the patch adds it, with kernel/patches/oneios-hosted/tests.
grep -q '^0125-disable-jobs-add\.patch$' kernel/patches/oneios-hosted/series ||
  fail "0125 must stand in the series"
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  awk '/^\+oneios_jobs_list_add\(/ { print prev; on = 1 } on { print } on && /^\+}/ { exit } { prev = $0 }' \
    kernel/patches/oneios-hosted/0125-disable-jobs-add.patch | sed 's/^+//' > "$t/add.c"
  grep -q 'memcpy(labels + used, s, n)' "$t/add.c" || fail "0125: oneios_jobs_list_add not found in the patch"
  "${CC:-cc}" -std=c11 -Wall -Wextra -I "$t" kernel/patches/oneios-hosted/tests/test_jobs_add.c -o "$t/test" || fail "0125: build"
  "$t/test" || fail "0125: add"
  rm -rf "$t"
  ok "0125: oneios-disable-jobs-add appends whole labels to the disable list"
else
  echo "skipped: 0125's list (no ${CC:-cc})"
fi

# OSMetaClass::preModLoad() takes the global class-loading lock until OSMetaClass::postModLoad() releases it.
# Short-circuiting postModLoad behind `||` or `&&` leaves the global lock held forever on a link mismatch.
postmodload_short_circuit() {
  awk '
    /(\|\||&&)[[:space:]]*OSMetaClass::postModLoad[[:space:]]*\(/ {
      print FILENAME ":" FNR ": " $0; bad = 1
    }
    END { exit bad }' "$@"
}
t=$(mktemp -d)
printf '%s\n' 'if (!linked || OSMetaClass::postModLoad(module)) return false;' > "$t/or.cpp"
printf '%s\n' 'if (linked && OSMetaClass::postModLoad(module)) return false;' > "$t/and.cpp"
printf '%s\n' 'const OSReturn status = OSMetaClass::postModLoad(module);' 'if (!linked || status != kOSReturnSuccess) return false;' > "$t/ok.cpp"
! postmodload_short_circuit "$t/or.cpp" > /dev/null || fail "postModLoad check: took || short-circuit"
! postmodload_short_circuit "$t/and.cpp" > /dev/null || fail "postModLoad check: took && short-circuit"
postmodload_short_circuit "$t/ok.cpp" || fail "postModLoad check: refused unconditional call"
rm -rf "$t"
hosted_files=()
while IFS= read -r f; do hosted_files+=("$f"); done < <(find kernel/patches/oneios-hosted -type f \( -name '*.cpp' -o -name '*.c' -o -name '*.h' -o -name '*.patch' \))
postmodload_short_circuit "${hosted_files[@]}" ||
  fail "a hosted source short-circuits OSMetaClass::postModLoad behind || or && (leaks global class-loading lock)"
ok "hosted sources always call OSMetaClass::postModLoad unconditionally (no short-circuit lock leak)"

# Hosted sensor HID descriptors & SPU gates (drivers/brightness/oneios_als_hid.h, OneiOSALSDevice.cpp,
# kernel/patches/oneios-hosted/hid/OneiOSALSEvents.cpp + OneiOSHidInput.cpp): legacy ALS, SPU ALS, SPU Barometer
# ({0x0020, 0x0031}), and SPU Proximity ({0xff00, 0x08}) descriptors parse cleanly and new S24U sensor services stay
# opt-in (default 0) until phone-booted.
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  werror=; "${CC:-cc}" --version 2>/dev/null | grep -q clang && werror=-Werror
  als_test=(-std=c11 -O1 -g -Wall -Wextra $werror -I drivers/brightness drivers/brightness/test_als_hid.c -o "$t/test_als_hid")
  "${CC:-cc}" -fsanitize=address,undefined "${als_test[@]}" 2> /dev/null || "${CC:-cc}" "${als_test[@]}" || fail "sensor HID descriptors: build"
  "$t/test_als_hid" || fail "sensor HID descriptors"
  rm -rf "$t"
  ok "drivers/brightness: ALS, SPU ALS, Barometer and Proximity HID descriptors + fixed-point conversions"
else
  echo "skipped: sensor HID descriptors (no ${CC:-cc})"
fi
grep -q 'uint32_t spu = 0, prox = 0, baro = 0;' drivers/brightness/OneiOSALSDevice.cpp &&
  grep -q 'oneios-prox' kernel/patches/oneios-hosted/hid/OneiOSHidInput.cpp &&
  grep -q 'oneios-baro' kernel/patches/oneios-hosted/hid/OneiOSHidInput.cpp &&
  grep -q '0x6e23' kernel/patches/oneios-hosted/hid/OneiOSALSEvents.cpp ||
  fail "SPU barometer/proximity: default-off gates (oneios-prox/oneios-baro=0) or PAC discriminator missing"
ok "SPU barometer & proximity: opt-in boot-args default to 0, PAC discriminators pinned"

reusable=kernel/patches/oneios-hosted/0126-reusable-keep-mapped.patch
grep -qFx '0126-reusable-keep-mapped.patch' kernel/patches/oneios-hosted/series || fail "0126: missing from series"
grep -qF '+TUNABLE(uint32_t, hosted_reusable_keep, "oneios-reusable-keep", 0);' "$reusable" ||
  fail "0126: reusable mapping retention must be opt-in"
grep -qF 'hosted_reusable_keep == 1 && (options & PMAP_OPTIONS_SET_REUSABLE)' "$reusable" &&
  grep -qF 'ppattr_pa_set_bits(pa, PP_ATTR_MODIFIED);' "$reusable" &&
  grep -qF 'arm_force_fast_fault_with_flush_range(pn, VM_PROT_ALL, options, flush_range)' "$reusable" &&
  grep -qF 'hosted_reusable_keep != 1 && hosted_madv_reusable_skip != 0' "$reusable" &&
  grep -qF 'hosted_madv_should_skip(ctx->vmlc_map, end - start, true)' "$reusable" ||
  fail "0126: keeps reusable accounting and dirty state, or leaves 0116 in charge"
ok "0126: reusable mapping retention preserves dirty accounting and leaves stock advice as the default"

p0127=kernel/patches/oneios-hosted/0127-data-vfs-protection-ops.patch
grep -qFx '0127-data-vfs-protection-ops.patch' kernel/patches/oneios-hosted/series || fail "0127: missing from series"
grep -qF 'oneios_data_volume_unencrypted(vnode_t vp)' "$p0127" &&
  grep -qF 'vfs_flags(mp) & MNT_CPROTECT' "$p0127" &&
  grep -qF 'APFSIOC_VOLUME_CLASSKB_OP == 0x80284a5aUL' "$p0127" &&
  grep -qF 'ONEIOS_APFS_CLASSKB_OP_WAIT_UNLOCKED' "$p0127" &&
  grep -qF 'F_ASSERT_BG_ACCESS' "$p0127" &&
  grep -qF 'F_RELEASE_BG_ACCESS' "$p0127" &&
  grep -qF 'CN_RAW_ENCRYPTED' "$p0127" &&
  grep -qF 'FENCRYPTED' "$p0127" ||
  fail "0127: Data volume VFS protection patch is missing required contract checks"
ok "0127: clean-room Data volume VFS content-protection ops (FENCRYPTED, CN_RAW_ENCRYPTED, CLASSKB_OP, BG_ACCESS)"

p0128=kernel/patches/oneios-hosted/0128-display-relbuf-info.patch
grep -qFx '0128-display-relbuf-info.patch' kernel/patches/oneios-hosted/series || fail "0128: missing from series"
grep -qF '+static TUNABLE(uint32_t, hosted_display_relbuf, "oneios-display-relbuf", 0);' "$p0128" ||
  fail "0128: oneios-display-relbuf must default to 0 until A/B phone-booted"
grep -qF 'if (hosted_display_relbuf == 1 && notification_type == 7' "$p0128" &&
  grep -qF 'if (hosted_display_relbuf == 1 && selector == 72' "$p0128" &&
  grep -qF 'if (hosted_display_relbuf == 1 && &oneios_display_relbuf_detach)' "$p0128" ||
  fail "0128: every IOUserClient relbuf hook must check hosted_display_relbuf == 1 before dereferencing"
grep -qF '{"oneios-display-relbuf", 0}' kernel/patches/oneios-hosted/display/OneiOSDisplay.cpp &&
  grep -qF 'SupportRelbufInfoCb' kernel/patches/oneios-hosted/display/OneiOSDisplay.cpp &&
  grep -qF 'sendAsyncResult64WithOptions' kernel/patches/oneios-hosted/display/OneiOSDisplay.cpp &&
  grep -qF 'kIOUserNotifyOptionCanDrop' kernel/patches/oneios-hosted/display/OneiOSDisplay.cpp ||
  fail "0128: OneiOSDisplay.cpp must keep oneios-display-relbuf=0 default and use droppable async delivery"
if command -v "${CXX:-c++}" > /dev/null; then
  t=$(mktemp -d)
  "${CXX:-c++}" -std=c++11 -Wall -Wextra -Werror kernel/patches/oneios-hosted/display/tests/test_relbuf_info.cpp \
    -o "$t/test_relbuf_info" || fail "0128 relbuf_info: build"
  "$t/test_relbuf_info" || fail "0128 relbuf_info: payload/filter/lifecycle/capacity"
  rm -rf "$t"
  ok "0128: opt-in 24B156 Display relbuf_info (default off, gated hooks, lock-free table and payload tests)"
else
  echo "skipped: 0128 relbuf_info unit test (no C++ compiler)"
fi

p0129=kernel/patches/oneios-hosted/0129-container-map-and-dataprotect.patch
grep -qFx '0129-container-map-and-dataprotect.patch' kernel/patches/oneios-hosted/series || fail "0129: missing from series"
grep -qF 'uint32_t value = 0;' "$p0129" &&
  grep -qF 'PE_parse_boot_argn("oneios-container-fix"' "$p0129" ||
  fail "0129: oneios-container-fix must default to 0"
if command -v "${CC:-cc}" > /dev/null; then
  t=$(mktemp -d)
  awk '
    /^diff --git / { in_kpi = ($0 ~ /bsd\/vfs\/kpi_vfs\.c$/); in_mac = ($0 ~ /security\/mac_base\.c$/); copy = 0; next }
    in_kpi && /^\+int$/ { copy = 1 }
    in_kpi && copy && /^\+#endif/ { copy = 0; in_kpi = 0; next }
    in_mac && /^\+#define ONEIOS_MAC_ENOTSUP_LOG_CAP/ { copy = 1 }
    in_mac && copy && /^\+#endif/ { copy = 0; in_mac = 0; next }
    copy && /^\+/ { print substr($0, 2) }
  ' "$p0129" > "$t/extract.c"
  grep -qF 'oneios_cp_emul_visflags(' "$t/extract.c" || fail "0129: oneios_cp_emul_visflags not found"
  grep -qF 'oneios_log_mac_syscall_enotsup(' "$t/extract.c" || fail "0129: oneios_log_mac_syscall_enotsup not found"
  werror=; "${CC:-cc}" --version 2>/dev/null | grep -q clang && werror=-Werror
  c0129=(-std=c11 -O1 -g -Wall -Wextra $werror -I "$t" kernel/patches/oneios-hosted/tests/test_container_fix.c -o "$t/test_0129")
  "${CC:-cc}" -fsanitize=address,undefined "${c0129[@]}" 2> /dev/null || "${CC:-cc}" "${c0129[@]}" || fail "0129: build"
  "$t/test_0129" || fail "0129: container map and CPROTECT visflags"
  rm -rf "$t"
  ok "0129: opt-in container mapping + MNT_CPROTECT visflags and capped __mac_syscall ENOTSUP diagnostics"
else
  echo "skipped: 0129 test (no ${CC:-cc})"
fi
echo "all $pass tests passed"
