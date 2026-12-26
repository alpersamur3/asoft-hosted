#!/bin/bash
# Compatibility entry point for the Android runtime build.
#   runtime/build.sh [--with-gunyah] STAGE
#   runtime/build.sh gunyah [OUT]
#   runtime/build.sh --test
# Use oneios-tool build runtime directly when the CLI is already built (docs/building.md section 4).
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if [ "${1:-}" = --test ]; then
  exec "$ROOT/runtime/host-tests.sh"
fi
. "$ROOT/scripts/lib/oneios-tool.sh"
oneios_tool "$ROOT"
ONEIOS_ROOT=$ROOT exec "$ONEIOS_TOOL" build runtime "$@"
