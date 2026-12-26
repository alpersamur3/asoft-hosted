#!/bin/bash
# Host test of 0192's decision: the header as 0190 makes it, then 0192 applied, then test_0192.c is built and run.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
mkdir -p "$T/b/bsd/dev/arm"
awk '/^\+\+\+ /{on = /asoft_sandbox_unix\.h/; next} /^--- /{on = 0} on && /^\+/{print substr($0, 2)}' \
	"$HERE/../0190-asoft-sandbox-eventlink-syscall.patch" > "$T/b/bsd/dev/arm/asoft_sandbox_unix.h"
awk '/^--- /{on = /asoft_sandbox_unix\.h/} /^diff /{on = 0} on' "$HERE/../0192-asoft-sandbox-mlock.patch" \
	| (cd "$T/b" && patch -p1 --fuzz=0 -s)
cc -std=gnu11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -I "$T/b/bsd/dev/arm" "$HERE/test_0192.c" -o "$T/test_0192"
"$T/test_0192"
rm -rf "${T:?}"
