#!/bin/bash
# Host test of 0190's decision: the header is taken out of the patch, then test_0190.c is built and run.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
awk '/^\+\+\+ /{on = /asoft_sandbox_unix\.h/; next} /^--- /{on = 0} on && /^\+/{print substr($0, 2)}' \
	"$HERE/../0190-asoft-sandbox-eventlink-syscall.patch" > "$T/asoft_sandbox_unix.h"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -I "$T" "$HERE/test_0190.c" -o "$T/test_0190"
"$T/test_0190"
rm -rf "${T:?}"
