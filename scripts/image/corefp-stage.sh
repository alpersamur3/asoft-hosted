#!/bin/bash
# scripts/image/corefp-stage.sh — the CoreFP/FairPlay patch step of the make-image flow: the opt-in
#     FairPlay patch of an ALREADY-BUILT image set, from LOCAL materials only (nothing is downloaded
#     here; the APK-extracted libCoreFP.so set lives in inputs/ or out/, both git-ignored, and the
#     repo never carries Apple binaries).  A thin wrapper over the one place the patch lives:
#     `oneios-tool image fairplay-patch` (tools/oneios-tool/crates/oneios-corefp/src/patch.rs).
#
# The honest what-this-is (docs/userland.md "App Store and FairPlay"): the kernel-side FairPlayIOKit bridge
# (series 0118, oneios-tool kernel gen fairplay — the service that makes fairplayd's IOKit channel complete
# instead of hanging) is built into a kernel with the fairplay archive and carried by the image's --kernel; the
# staged lib set — Apple Music Android's libCoreFP.so, an ARM64 Android ELF importing only bionic libc, which
# iOS's dyld cannot load (Mach-O) and which contains no FairPlay key code — is the audit artifact of the
# selector mapping the staged boot logs. This step changes no default, is not a release payload, and is opt-in
# via build.sh --patch-fairplay or by running this script.
#
#   scripts/image/corefp-stage.sh [--set SET] [--src DIR|APK] [--seed-tree DATA] [--overlay O]
#   (options as `oneios-tool image fairplay-patch`, which see)
# Exits: 0 patched and verified; 1 no local inputs or a verification failure; 2 a wrong command line.
set -u
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
die() { echo "corefp-stage: $*" >&2; exit 1; }

. "$ROOT/scripts/lib/oneios-tool.sh"
oneios_tool "$ROOT" || die "no oneios-tool"

# a default source only when the local extracted set exists (never a download)
args=()
if [ -d "$ROOT/inputs/corefp" ]; then
  have_libs=0
  for a in "$@"; do [ "$a" = "--libs" ] && have_libs=1; done
  [ "$have_libs" = 0 ] && args+=(--libs "$ROOT/inputs/corefp")
fi
[ $# -gt 0 ] && args+=("$@")
"$ONEIOS_TOOL" image fairplay-patch "${args[@]}" || exit $?
echo "corefp-stage: staged.  On the phone after the next staged boot: oneios-tool corefp boot LOG"