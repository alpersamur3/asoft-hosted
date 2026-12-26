#!/bin/bash
# Host test of the kernel-side drivers (CI runs every executable */tests/host.sh): each source is
# compiled with the kernel build's own compile records, when a kernel build is on this machine.
# Without one (CI has no XNU tree) it checks what needs no kernel: the protocol header on its own.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
printf '#include "oneios_bridge_proto.h"\n_Static_assert(sizeof(struct ob_header) == 8 && sizeof(struct ob_haptic_vib) == 8 && sizeof(struct ob_hci_state) == 12 && sizeof(struct ob_ctl_hello) == 8 && sizeof(struct ob_bright_set) == 12 && sizeof(struct ob_bright_state) == 16 && sizeof(struct ob_bright_als) == 16 && sizeof(struct ob_battery_state) == 36, "wire layout");\nint main(void) { return 0; }\n' |
  ${CC:-cc} -std=c11 -Wall -Wextra -Werror -Ibridge -x c - -o /dev/null
echo "drivers: protocol header ok"
${CC:-cc} -std=c11 -Wall -Wextra -Werror brightness/test_als_hid.c -o "${TMPDIR:-/tmp}/oneios-test-als-hid.$$" && "${TMPDIR:-/tmp}/oneios-test-als-hid.$$"; rc=$?; rm -f "${TMPDIR:-/tmp}/oneios-test-als-hid.$$"; [ $rc = 0 ]
${CC:-cc} -std=c11 -Wall -Wextra -Werror brightness/test_bl_request.c -lm -o "${TMPDIR:-/tmp}/oneios-test-bl-request.$$" && "${TMPDIR:-/tmp}/oneios-test-bl-request.$$"; rc=$?; rm -f "${TMPDIR:-/tmp}/oneios-test-bl-request.$$"; [ $rc = 0 ]
${CC:-cc} -std=c11 -Wall -Wextra -Werror -Ibridge battery/test_battery_props.c -o "${TMPDIR:-/tmp}/oneios-test-battery-props.$$" && "${TMPDIR:-/tmp}/oneios-test-battery-props.$$"; rc=$?; rm -f "${TMPDIR:-/tmp}/oneios-test-battery-props.$$"; [ $rc = 0 ]
${CC:-cc} -std=c11 -Wall -Wextra -Werror -D_DEFAULT_SOURCE haptics/test_actuator.c -lm -o "${TMPDIR:-/tmp}/oneios-test-actuator.$$" && "${TMPDIR:-/tmp}/oneios-test-actuator.$$"; rc=$?; rm -f "${TMPDIR:-/tmp}/oneios-test-actuator.$$"; [ $rc = 0 ]
[ "$(grep -c 'printf("ONEIOS HAPTIC: counters: ' haptics/oneios_haptic.c)" -eq 2 ] || { echo "drivers: ONEIOS HAPTIC counters must stay split into two printf lines (<255 bytes each)" >&2; exit 1; }
echo "drivers: haptics counter line split ok"
${CC:-cc} -std=c11 -Wall -Wextra -Werror -D_DEFAULT_SOURCE -Ibluetooth -Ibluetooth/test-include bluetooth/test_bt_env.c bluetooth/oneios_bt_h4.c -o "${TMPDIR:-/tmp}/oneios-test-bt-env.$$" && "${TMPDIR:-/tmp}/oneios-test-bt-env.$$"; rc=$?; rm -f "${TMPDIR:-/tmp}/oneios-test-bt-env.$$"; [ $rc = 0 ]
if ls ../out/kernel/unixnu/oneios/*/oneios/tree/build/xnu/ios-obj/*/osfmk/DEVELOPMENT/startup.o.json >/dev/null 2>&1; then
  # (drivers/build.py until 2026-11-13; the list of sources is drivers/sources.txt)
  tool=${ONEIOS_TOOL:-../tools/oneios-tool/target/release/oneios-tool}
  [ -x "$tool" ] || { echo "drivers: no $tool (cargo build --release --manifest-path tools/oneios-tool/Cargo.toml)" >&2; exit 1; }
  "$tool" kernel drivers --check --repo ..
else
  echo "drivers: no kernel build records here: compile check skipped"
fi
