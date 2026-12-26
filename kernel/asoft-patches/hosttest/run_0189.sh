#!/bin/bash
# Host test of 0189's decision: the header is taken out of the patch, then test_0189.c is built and run.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
awk '/^\+\+\+ /{on = /asoft_sandbox_allow\.h/; next} /^--- /{on = 0} on && /^\+/{print substr($0, 2)}' \
	"$HERE/../0189-asoft-sandbox-two-mach-calls.patch" > "$T/asoft_sandbox_allow.h"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -I "$T" "$HERE/test_0189.c" -o "$T/test_0189"
"$T/test_0189"
rm -rf "${T:?}"
