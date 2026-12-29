#!/bin/bash
# Every "msr TPIDR_EL0" in an xnu.macho, by the function it sits in.
set -euo pipefail
for k in "$@"; do
	echo "== $k ($(sha256sum "$k" | cut -c1-16))"
	/usr/lib/llvm-23/bin/llvm-objdump -d --no-show-raw-insn --no-leading-addr "$k" 2>/dev/null \
	  | awk '/^[^ \t].*:$/ { fn = $0; next } /msr[ \t]+TPIDR_EL0/ { n[fn]++ } END { for (f in n) printf "%3d  %s\n", n[f], f }' | sort -k2
done
