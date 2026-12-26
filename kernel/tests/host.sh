#!/bin/bash
# Host tests of kernel/ that need no toolchain and no network: script syntax, the pin tables, the patch series
# files, the profile and the build-record writer. Run by CI and by hand: kernel/tests/host.sh
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$ROOT"
pass=0
ok() { pass=$((pass + 1)); echo "ok $pass: $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

for f in kernel/*.sh kernel/lib/*.sh kernel/linux/*.sh kernel/prelink/*.sh kernel/tests/*.sh scripts/image/kernel-inputs.sh; do bash -n "$f" || fail "syntax: $f"; done
for f in kernel/*.py kernel/linux/*.py; do [ -e "$f" ] || continue; python3 -I -m py_compile "$f" || fail "syntax: $f"; done
ok "script syntax"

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

# The touch frames' times and the held-finger reports (hid/OneiOSTouchTime.inc) with the transport's parts stubbed.
t=$(mktemp -d)
${CC:-cc} -std=c11 -Wall -Wextra -Werror kernel/patches/oneios-hosted/hid/test_touch_time.c -o "$t/touch-time" || fail "hid touch time: build"
"$t/touch-time" > "$t/out" || { cat "$t/out"; fail "hid touch time"; }
rm -rf "$t"
ok "hid touch time and held finger"

# The hardware keyboard's publishing decision and report queue (hid/OneiOSKeyboardQueue.inc).
t=$(mktemp -d)
${CC:-cc} -std=c11 -Wall -Wextra -Werror kernel/patches/oneios-hosted/hid/test_keyboard.c -o "$t/keyboard" || fail "hid keyboard: build"
"$t/keyboard" > "$t/out" || { cat "$t/out"; fail "hid keyboard"; }
rm -rf "$t"
ok "hid hardware keyboard"

# The hovering pointer: the transport's part (hid/OneiOSPointer.inc) and the motion and queue (hid/OneiOSPointerQueue.inc).
t=$(mktemp -d)
${CC:-cc} -std=c11 -Wall -Wextra -Werror kernel/patches/oneios-hosted/hid/test_pointer.c -o "$t/pointer" || fail "hid pointer: build"
"$t/pointer" > "$t/out" || { cat "$t/out"; fail "hid pointer"; }
rm -rf "$t"
ok "hid pointer"

# visionOS's Digital Crown: mode, descriptor, reports (hid/OneiOSCrown.inc) and the transport's code (hid/OneiOSSideKeys.inc).
t=$(mktemp -d)
${CC:-cc} -std=c11 -Wall -Wextra -Werror kernel/patches/oneios-hosted/hid/test_crown.c -o "$t/crown" || fail "hid crown: build"
"$t/crown" > "$t/out" || { cat "$t/out"; fail "hid crown"; }
rm -rf "$t"
ok "hid crown"

# A contact that hovers on the touch screen (hid/OneiOSHover.inc).
t=$(mktemp -d)
${CC:-cc} -std=c11 -Wall -Wextra -Werror kernel/patches/oneios-hosted/hid/test_hover.c -o "$t/hover" || fail "hid hover: build"
"$t/hover" > "$t/out" || { cat "$t/out"; fail "hid hover"; }
rm -rf "$t"
ok "hid hovering contact"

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
else
  echo "skipped: patch series and profile, build record (no $tool: cargo build --release --manifest-path tools/oneios-tool/Cargo.toml)"
fi
echo "all $pass tests passed"
