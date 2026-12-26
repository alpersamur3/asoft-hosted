#!/bin/bash
# Compatibility entry point for the hosted OneiOS XNU build. The implementation is oneios-kernel::hosted_build;
# `oneios-tool build kernel` calls it directly, without this script. UniXNU's pinned compiler driver remains external.
#   scripts/bg.sh kernel-hosted env HOSTED_OUT=<name> kernel/build-hosted.sh
#   XNU_FILESET_REFERENCE=1 ...  also the RELEASE reference -> out/kernel/current-hosted*/reference.macho
#   ONEIOS_OS_PROFILE=ios-27.0.1-24A446 ...  the kernel for iOS 27.0.1 (default ios-27.2.1-24B156 since 2026-12-04:
#                                         the phone boots iOS 27.2.1; a kernel or plug-in built for another build on a
#                                         27.0.1 image crash-looped backboardd)
#   ONEIOS_CRYPTO=original ...  append original-corecrypto-only.patch and audit that no source corecrypto is linked
# HOSTED_OUT=NAME selects out/kernel-hosted-NAME, out/hosted-device-NAME and out/kernel/current-hosted-NAME.
# HOSTED_OUT=lead is the default (suffix-less) lead tree. Output: xnu.macho, xnu.macho.build.json and series.txt;
# source mode also writes xnu.macho.crypto-hmac.json. The VM kernel's out/kernel/current is not touched.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
HOST=$(uname -s)
case "$HOST" in Linux|Darwin) ;; *) echo "build-hosted: Linux or macOS only" >&2; exit 1 ;; esac
[ -n "${HOSTED_OUT:-}" ] || { echo "build-hosted: set HOSTED_OUT=<your name> (your own work tree; 'lead' is the lead's)" >&2; exit 2; }
[ "$HOSTED_OUT" != lead ] || HOSTED_OUT=
. "$ROOT/kernel/lib/host.sh"
JOBS=${JOBS:-$(host_jobs)}
. "$ROOT/scripts/lib/oneios-tool.sh"
oneios_tool "$ROOT"
case "$ONEIOS_TOOL" in /*) ;; *) ONEIOS_TOOL=$PWD/$ONEIOS_TOOL ;; esac
REFERENCE=()
[ "${XNU_FILESET_REFERENCE:-0}" != 1 ] || REFERENCE=(--reference)
# The Rust builder keeps the former shell ordering and freshness invariants, checked by kernel/tests/host.sh:
#   "$ROOT/kernel/fetch.sh" Droid-VM-UniXNU
#   "$ROOT/kernel/linux/setup-toolchain.sh"
#   [ -x "$TOOLCHAIN/unixnu/CommandLineTools/usr/bin/xnu-host-cc" ] && [ -x "$TOOLCHAIN/unixnu/CommandLineTools/usr/bin/ld" ]
#   [ "$TOOLCHAIN/unixnu" -nt "$ROOT/kernel/linux/unixnu-layout.sh" ]
#   "$ROOT/kernel/linux/unixnu-layout.sh"
# Its archive order is likewise the old shell list:
#   for name in storage board aes keystore fairplay net hid audio codec gpu display; do ...; done
exec "$ONEIOS_TOOL" kernel hosted-build --root "$ROOT" --name "$HOSTED_OUT" \
  --profile "${ONEIOS_OS_PROFILE:-ios-27.2.1-24B156}" --jobs "$JOBS" \
  --crypto "${ONEIOS_CRYPTO:-source}" --tool "$ONEIOS_TOOL" "${REFERENCE[@]}"
