#!/bin/bash
# Host test of 0191's decision: the header is taken out of the patch, then test_0191.c is built and run.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
awk '/^\+\+\+ /{on = /asoft_msg_filter\.h/; next} /^--- /{on = 0} on && /^\+/{print substr($0, 2)}' \
	"$HERE/../0191-asoft-msg-filter-check-in.patch" > "$T/asoft_msg_filter.h"
cc -std=gnu11 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined -I "$T" "$HERE/test_0191.c" -o "$T/test_0191"
"$T/test_0191"
rm -rf "${T:?}"
