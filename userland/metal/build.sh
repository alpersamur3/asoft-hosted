#!/bin/bash
# Compatibility launcher for the Rust guest builder. Mesa/metal2vulkan keep
# their pinned third-party build systems; all OneiOS staging/orchestration is in
# oneios-tool build guest metal. See userland/metal/README.md.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
. "$ROOT/scripts/lib/oneios-tool.sh"
oneios_tool "$ROOT"
TARGET_ID=${ONEIOS_METAL_TARGET:-iPhone18,2 24A446}
RUNTIME=${METAL_RUNTIME:-624bab3}
case "$RUNTIME" in
  624bab3) DEFAULT_OUT=$ROOT/out/userland ;;
  rt) DEFAULT_OUT=$ROOT/out/userland-rt ;;
  *) echo "metal: METAL_RUNTIME=$RUNTIME: 624bab3 or rt" >&2; exit 2 ;;
esac
[ "$TARGET_ID" = "iPhone18,2 24A446" ] || DEFAULT_OUT=$DEFAULT_OUT-${TARGET_ID#* }
OUT=${METAL_OUT:-$DEFAULT_OUT}
args=(build guest metal --build "${TARGET_ID#* }" --out "$OUT")
[ "$RUNTIME" = rt ] || args+=(--no-metal-rt)
[ -z "${METAL_WORK:-}" ] || args+=(--work "$METAL_WORK")
[ -z "${ONEIOS_METAL_EXT:-}" ] || args+=(--external "$ONEIOS_METAL_EXT")
case "${1:-all}" in
  all) ;;
  finish) args+=(--component finish,addon) ;;
  stage|turnip|plugin|addon) args+=(--component "$1") ;;
  *) echo "usage: userland/metal/build.sh [stage|turnip|plugin|finish|addon|all]" >&2; exit 2 ;;
esac
exec "$ONEIOS_TOOL" "${args[@]}"
