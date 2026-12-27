#!/bin/bash
# Builds the offline scanner: tools/depac/build.sh [OUT]  (default /tmp/pacscan)
cd "$(dirname "$0")" && ${CC:-clang} -O2 -Wall -Wextra -I../../src -o "${1:-/tmp/pacscan}" pacscan.c ../../src/x1.c ../../src/depac.c ../../src/depac_seal.c ../../src/depac_map.c
