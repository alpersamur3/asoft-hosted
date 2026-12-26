#!/bin/bash
# scripts/image/sapd-stage.sh — stage the opt-in storefront-signing service (sapd) into an
#     ALREADY-BUILT image set, from LOCAL materials only (the built out/sapd from
#     scripts/sapd/build.sh; nothing is downloaded here, nothing of Apple's is committed).
#     A thin wrapper over `oneios-tool image sapd-patch` (tools/oneios-tool/crates/oneios-sapd).
#
# The honest what-this-is (docs/sapd.md): sapd is the Rust port of ipatool's SAP engine that
# makes the App Store / Weather chain's X-Apple-ActionSignature by running Apple's x86-64 CoreFP
# in the Unicorn emulator — storefront/catalog/Today/Weather browse WITHOUT an Apple ID, on the
# phone's own Wi-Fi. It is opt-in (oneios-tool build image --patch-sapd); the default image is
# byte-for-byte unchanged. It signs, but it does NOT decrypt content or bypass purchase: Apple's
# servers still decide what the signature may buy.
#
#   scripts/image/sapd-stage.sh [--set SET] [--sapd-dir DIR] [--seed-tree D] [--overlay O]
#                                [--os-root R] [--procs "a b c"] [--store-conf "K=V;K=V"] [--no-launchd]
#   (options as `oneios-tool image sapd-patch`, which see)
# Exits: 0 staged; 1 no local materials or a failure; 2 a wrong command line.
set -u
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
die() { echo "sapd-stage: $*" >&2; exit 1; }

. "$ROOT/scripts/lib/oneios-tool.sh"
oneios_tool "$ROOT" || die "no oneios-tool"

args=()
if [ -d "$ROOT/out/sapd" ]; then
  have_dir=0
  for a in "$@"; do [ "$a" = "--sapd-dir" ] && have_dir=1; done
  [ "$have_dir" = 0 ] && args+=(--sapd-dir "$ROOT/out/sapd")
fi
[ $# -gt 0 ] && args+=("$@")
"$ONEIOS_TOOL" image sapd-patch "${args[@]}" || exit $?
echo "sapd-stage: staged.  On the next boot: oneios-init starts sapd — see docs/sapd.md for the evidence lines."