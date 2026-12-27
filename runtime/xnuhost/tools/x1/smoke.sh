#!/bin/bash
# Builds smoke.c + smoke_asm.S for aarch64 Linux (llvm-mc assembles the x1 instructions) and runs it under qemu-user,
# which has no PAuth_LR, CPA or CSSC on any CPU: the original must die, the rewritten and the emulated forms must give
# what plain C gives.
set -e
cd "$(dirname "$0")"
CC=${CC:-aarch64-linux-gnu-gcc}
Q=${QEMU:-qemu-aarch64}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
llvm-mc -triple=aarch64-linux-gnu -mattr=+v8.3a,+pauth,+pauth-lr,+cpa,+cssc -filetype=obj -o "$T/asm.o" smoke_asm.S
$CC -O1 -static -Wall -Wextra -I../../src -o "$T/smoke" smoke.c "$T/asm.o" ../../src/x1.c
echo "--- original, -cpu max: expected to die"
( $Q -cpu max "$T/smoke" bare ) >/dev/null 2>&1 && { echo "FAIL: the original ran"; exit 1; } || echo "(exit $?: killed by SIGILL, as it must)"
echo "--- depac off: rewritten + emulated, -cpu max (PAC)"; $Q -cpu max "$T/smoke" rewrite
echo "--- depac off: everything emulated, -cpu max (PAC)"; $Q -cpu max "$T/smoke" trap-pac
echo "--- depac on: rewritten + emulated, -cpu cortex-a53 (no PAC)"; $Q -cpu cortex-a53 "$T/smoke" rewrite-depac
echo "--- depac on: everything emulated, -cpu cortex-a53"; $Q -cpu cortex-a53 "$T/smoke" trap
echo "x1 smoke: all passed"
