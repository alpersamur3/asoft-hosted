#!/bin/bash
# Compatibility launcher for oneios-tool build guest sapd. The Unicorn, signer,
# verified-asset and optional-injection pipeline is implemented in Rust.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
. "$ROOT/scripts/lib/oneios-tool.sh"
oneios_tool "$ROOT"
args=(build guest sapd)
while [ $# -gt 0 ]; do
  case "$1" in
    --out) args+=(--out "$2"); shift 2 ;;
    --host|--no-host|--ios|--inject) args+=("$1"); shift ;;
    JOBS=*) export JOBS=${1#JOBS=}; shift ;;
    --help|-h) exec "$ONEIOS_TOOL" build guest sapd --help ;;
    *) echo "sapd-build: unknown option $1 (use oneios-tool build guest sapd --help)" >&2; exit 2 ;;
  esac
done
exec "$ONEIOS_TOOL" "${args[@]}"
