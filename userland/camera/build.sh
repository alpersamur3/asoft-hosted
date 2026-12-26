#!/bin/bash
# Compatibility launcher. The parallel compile, signing, checks and addon are
# implemented by oneios-tool build guest camera (userland/camera/README.md).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
OUT=${1:-$REPO/out/userland/camera}
. "$REPO/scripts/lib/oneios-tool.sh"
oneios_tool "$REPO"
exec "$ONEIOS_TOOL" build guest camera --camera-out "$OUT"
