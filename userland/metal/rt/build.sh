#!/bin/bash
# Compatibility launcher for oneios-tool build guest metal-rt. Source patching,
# fixtures, host tools/tests and the iOS static bridge are implemented in Rust.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
. "$ROOT/scripts/lib/oneios-tool.sh"
oneios_tool "$ROOT"
action=${1:?usage: userland/metal/rt/build.sh source|check|test|ios [OUT.a]}
args=(build guest metal-rt "$action")
[ -z "${M2V_RT_WORK:-}" ] || args+=(--work "$M2V_RT_WORK")
case "$action" in
  source|check|test) ;;
  ios) args+=(--out "${2:?ios OUT.a}") ;;
  *) echo "usage: userland/metal/rt/build.sh source|check|test|ios [OUT.a]" >&2; exit 2 ;;
esac
exec "$ONEIOS_TOOL" "${args[@]}"
