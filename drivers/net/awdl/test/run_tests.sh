#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build and run the portable C11 AWDL protocol core host unit tests (with ASan/UBSan when supported).
set -eu

DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
AWDL_DIR=$(CDPATH= cd -- "$DIR/.." && pwd)
CC=${CC:-clang}
OUT=${TMPDIR:-/tmp}/oneios_awdl_test_$$
trap 'rm -f "$OUT"' EXIT

SAN_FLAGS=""
if printf 'int main(void){return 0;}\n' | "$CC" -x c -fsanitize=address,undefined -o "$OUT" - >/dev/null 2>&1; then
    SAN_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
fi

"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -Wno-missing-field-initializers -DDEVELOPMENT=1 -DONEIOS_AWDL_IOS27=1 \
    $SAN_FLAGS \
    -I"$AWDL_DIR" \
    "$AWDL_DIR/awdl_core.c" \
    "$AWDL_DIR/awdl_wire.c" \
    "$AWDL_DIR/awdl_data.c" \
    "$AWDL_DIR/awdl_schedule.c" \
    "$AWDL_DIR/awdl_services.c" \
    "$AWDL_DIR/awdl_tx.c" \
    "$AWDL_DIR/awdl_radio.c" \
    "$AWDL_DIR/awdl_apple80211.c" \
    "$DIR/test_awdl.c" \
    "$DIR/test_owl.c" \
    "$DIR/test_sched.c" \
    "$DIR/test_services.c" \
    "$DIR/test_election.c" \
    "$DIR/test_radio.c" \
    -o "$OUT"

"$OUT" "$@"
