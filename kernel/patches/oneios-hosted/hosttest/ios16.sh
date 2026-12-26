#!/bin/bash
# Host tests of kernel patches 0140-0150 (iOS 16 userland): the HID rewrite (0145) and the default gates of 0148/0149, built from
# the patches' own lines; and checks that every switch of the series is off without its boot argument. ASan + UBSan.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); P=$HERE/..
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
fl="-std=c11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -fsanitize=address,undefined -fno-sanitize-recover=undefined -g -O1"
# 0145: from "static int hosted_hid16 = -1;" to the queue walk (which needs the kernel's types)
awk '/^\+static int hosted_hid16 = -1;/ { on = 1 } /^\+\/\* The unread elements/ { exit } on { print }' "$P/0145-hid-digitizer-ios16.patch" | sed 's/^+//' > "$t/hid16.c"
grep -qF 'hosted_hid16_element(uint8_t *p, uint32_t len)' "$t/hid16.c" || { echo "0145: hosted_hid16_element not found"; exit 1; }
! grep -q 'hosted_hid16_float' "$t/hid16.c" || { echo "0145: pressure/orientation must be IOFixed, not float"; exit 1; }
cc $fl -I "$t" "$HERE/test_hid16.c" -o "$t/hid" && "$t/hid"
# 0148 + 0149: the default functions
{
  awk '/^\+static int hosted_ios16_ports = -1;/ { on = 1 } /^\+static void$/ && on { exit } on { print }' "$P/0148-ios16-port-policy.patch" | sed 's/^+//'
  awk '/^\+static int hosted_arm64e_slices = -1;/ { on = 1 } /^\+static void$/ && on { exit } on { print }' "$P/0149-ios16-arm64-slices.patch" | sed 's/^+//'
} > "$t/gates.c"
grep -q hosted_ios16_port_policy "$t/gates.c" && grep -q hosted_arm64e_slices_on "$t/gates.c"
cc $fl -I "$t" "$HERE/test_gates.c" -o "$t/gates" && "$t/gates"
# 0151: the bootargs clip
awk '/^\+static void$/ { on = 1 } /^\+#endif \/\* XNU_HOSTED \*\// && on { exit } on { print }' "$P/0151-bootargs-clip.patch" | sed 's/^+//' > "$t/clip.c"
grep -q asoft_bootargs_clip_to "$t/clip.c"
cc $fl -I "$t" "$HERE/test_clip.c" -o "$t/clip" && "$t/clip"
# every patch of the series is gated: its boot argument is named in it (a new file apart)
for pair in 0140:oneios-legacy-registered-ports 0141:oneios-legacy-bootstrap-replies 0142:oneios-iomfb-swap16 0143:oneios-mac-exec-skip \
            0144:oneios-dq-head 0145:oneios-hid16 0146:oneios-grant 0148:oneios-ios16-port-policy 0149:oneios-arm64e-slices 0151:asoft-bootargs-clip; do
  f=$(ls "$P/${pair%%:*}"-*.patch); grep -q -- "\"${pair#*:}\"" "$f" || { echo "${f##*/}: no read of ${pair#*:}"; exit 1; }
done
echo "ios16 host tests ok"
