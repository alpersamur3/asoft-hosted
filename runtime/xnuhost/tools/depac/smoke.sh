#!/bin/bash
# Builds smoke.c + smoke_asm.S for aarch64 Linux and runs it: the original on a CPU with PAC, then the rewritten and
# the trapped forms on a CPU without it. The three outputs must be the same.
set -e
cd "$(dirname "$0")"
CC=${CC:-aarch64-linux-gnu-gcc}
$CC -O1 -static -march=armv8.3-a -I../../src -o /tmp/depac-smoke smoke.c smoke_asm.S ../../src/depac.c
Q=${QEMU:-qemu-aarch64}
$Q -cpu max /tmp/depac-smoke > /tmp/smoke-pac.txt
echo "--- original, -cpu max (PAC):"; cat /tmp/smoke-pac.txt
echo "--- original, -cpu cortex-a53 (no PAC), no emulation: expected to die"
$Q -cpu cortex-a53 /tmp/depac-smoke bare >/tmp/smoke-bare.txt 2>&1 || echo "(exit $?: killed by SIGILL, as it must)"
echo "--- rewritten at run time, -cpu cortex-a53:"; $Q -cpu cortex-a53 /tmp/depac-smoke rewrite | tee /tmp/smoke-rewrite.txt
echo "--- emulated from SIGILL, -cpu cortex-a53:"; $Q -cpu cortex-a53 /tmp/depac-smoke trap | tee /tmp/smoke-trap.txt
grep -v '^rewrite:\|^(emulated' /tmp/smoke-rewrite.txt | diff - /tmp/smoke-pac.txt && echo "rewritten == PAC"
grep -v '^rewrite:\|^(emulated' /tmp/smoke-trap.txt | diff - /tmp/smoke-pac.txt && echo "emulated == PAC"
