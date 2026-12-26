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
${CC:-cc} -std=c11 -Wall -Wextra -Werror kernel/hosted-patches/hid/test_touch_time.c -o "$t/touch-time" || fail "hid touch time: build"
"$t/touch-time" > "$t/out" || { cat "$t/out"; fail "hid touch time"; }
rm -rf "$t"
ok "hid touch time and held finger"

# The watch's crown (hid/ASoftwarePointer.inc): the gate, the identification of the pointer device and its frames, with the
# transport's parts stubbed; and the report descriptor of the crown device against QEMU's usb-crown (hw/usb/dev-hid.c,
# qemu_mouse_hid_report_descriptor), byte for byte.
t=$(mktemp -d)
${CC:-cc} -std=c11 -Wall -Wextra -Werror kernel/hosted-patches/hid/test_crown.c -o "$t/crown" || fail "hid crown: build"
"$t/crown" > "$t/out" || { cat "$t/out"; fail "hid crown"; }
python3 -I - kernel/tool/crates/oneios-kernel/src/staged/hid.rs <<'PY' || fail "hid crown: descriptor"
import re, sys
text = open(sys.argv[1]).read()
body = text[text.index("descriptorCrown[]={"):]
body = body[:body.index("};")]
got = [int(b, 16) for b in re.findall(r"0x([0-9a-f]{2})", body)]
want = [0x05,0x01,0x09,0x02,0xa1,0x01,0x09,0x01,0xa1,0x00, 0x05,0x09,0x19,0x01,0x29,0x05,0x15,0x00,0x25,0x01,0x95,0x05,0x75,0x01,0x81,0x02,
        0x95,0x01,0x75,0x03,0x81,0x01, 0x05,0x01,0x09,0x30,0x09,0x31,0x09,0x38,0x15,0x81,0x25,0x7f,0x75,0x08,0x95,0x03,0x81,0x06, 0xc0,0xc0]
sys.exit(0 if got == want and len(got) == 52 else "crown descriptor: %d bytes, not QEMU's 52" % len(got))
PY
rm -rf "$t"
ok "hid crown: gate, pointer frames, descriptor"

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
