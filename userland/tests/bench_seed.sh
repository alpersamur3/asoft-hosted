#!/bin/sh
# SPDX-License-Identifier: MIT
# Standalone host benchmark for userland/helpers/oneios-seed.c:
# builds oneios-seed with -O2, generates a synthetic 3,000-file nested tar (depth 4)
# using standard tar (no Python), unpacks it into a temp dir, and prints wall time +
# exact read/lstat syscall counts.
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SEED_SRC="$ROOT/userland/helpers/oneios-seed.c"
CC=${CC:-cc}

W=$(mktemp -d "${TMPDIR:-/tmp}/oneios-bench-seed.XXXXXX")
cleanup() {
  chmod -R u+w "$W" 2>/dev/null || true
  rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

CFLAGS="-std=c99 -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror"
if [ "$(uname -s)" = Darwin ]; then
  CFLAGS="$CFLAGS -D_DARWIN_C_SOURCE"
fi

# 1. Build unmodified oneios-seed binary for pure wall-time measurement.
# shellcheck disable=SC2086
$CC $CFLAGS "$SEED_SRC" -o "$W/oneios-seed"

# 2. Generate a synthetic 3,000-file nested tree (depth 4: a/b/c/d/fNN.dat).
#    10 * 2 * 5 * 1 = 100 leaf directories, 30 files per leaf = 3,000 files (~128 B each).
SRC="$W/src"
mkdir -p "$SRC"
PAYLOAD="0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde"
for a in 0 1 2 3 4 5 6 7 8 9; do
  for b in 0 1; do
    for c in 0 1 2 3 4; do
      dir="$SRC/a$a/b$b/c$c/d0"
      mkdir -p "$dir"
      i=0
      while [ "$i" -lt 30 ]; do
        printf '%s\n' "$PAYLOAD" > "$dir/f$i.dat"
        i=$((i + 1))
      done
    done
  done
done

tar -cf "$W/seed.tar" -C "$SRC" a0 a1 a2 a3 a4 a5 a6 a7 a8 a9

# 3. Measure pure wall time of unmodified oneios-seed unpack.
DST="$W/dst"
mkdir -p "$DST"

now_ms() {
  if date +%s%N >/dev/null 2>&1; then
    ns=$(date +%s%N)
    case "$ns" in
      *N) awk 'BEGIN { srand(); printf "%.0f\n", systime() * 1000 }' ;;
      *) echo $((ns / 1000000)) ;;
    esac
  else
    awk 'BEGIN { printf "%.0f\n", systime() * 1000 }'
  fi
}

t0=$(now_ms)
"$W/oneios-seed" "$W/seed.tar" "$DST" >/dev/null
t1=$(now_ms)
wall_ms=$((t1 - t0))

# 4. Measure exact read/lstat syscall counts (strace -c if available, else thin C wrapper).
DST2="$W/dst2"
mkdir -p "$DST2"
read_calls="n/a"
lstat_calls="n/a"

if command -v strace >/dev/null 2>&1; then
  strace -c -e trace=read,lstat,newfstatat -o "$W/strace.out" "$W/oneios-seed" "$W/seed.tar" "$DST2" >/dev/null
  read_calls=$(awk '$NF == "read" { sum += $4 } END { print sum + 0 }' "$W/strace.out")
  lstat_calls=$(awk '$NF == "lstat" || $NF == "newfstatat" { sum += $4 } END { print sum + 0 }' "$W/strace.out")
else
  cat > "$W/count_wrap.c" <<EOF
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static unsigned long long bench_read_calls;
static unsigned long long bench_lstat_calls;

__attribute__((unused)) static ssize_t
bench_wrap_read(int fd, void *buf, size_t n)
{
  bench_read_calls++;
  return read(fd, buf, n);
}

__attribute__((unused)) static int
bench_wrap_lstat(const char *path, struct stat *st)
{
  bench_lstat_calls++;
  return lstat(path, st);
}

__attribute__((unused)) static int
bench_wrap_fstatat(int dfd, const char *path, struct stat *st, int flags)
{
  bench_lstat_calls++;
  return fstatat(dfd, path, st, flags);
}

static void
bench_dump_counts(void)
{
  const char *out = getenv("BENCH_COUNT_FILE");
  if (!out) return;
  FILE *f = fopen(out, "w");
  if (f) {
    fprintf(f, "%llu %llu\n", bench_read_calls, bench_lstat_calls);
    fclose(f);
  }
}

#define read bench_wrap_read
#define lstat bench_wrap_lstat
#define fstatat bench_wrap_fstatat
#define main seed_main
#include "$SEED_SRC"
#undef main

int
main(int argc, char **argv)
{
  atexit(bench_dump_counts);
  return seed_main(argc, argv);
}
EOF
  # shellcheck disable=SC2086
  $CC $CFLAGS "$W/count_wrap.c" -o "$W/oneios-seed-count"
  BENCH_COUNT_FILE="$W/counts.txt" "$W/oneios-seed-count" "$W/seed.tar" "$DST2" >/dev/null
  read -r read_calls lstat_calls < "$W/counts.txt"
fi

printf 'BENCH seed_unpack_3000: %d ms (read=%s calls, lstat=%s calls)\n' "$wall_ms" "$read_calls" "$lstat_calls"
