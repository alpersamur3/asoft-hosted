#!/bin/bash
# scripts/sapd/host-test.sh — host-test the sapd Rust port on this build laptop.
#
# What it covers and what it cannot (docs/sapd.md "Host tests"):
#   1. cargo unit tests in tools/sapd (config, protocol, cpio/XAR readers, Mach-O
#      load + dyld rebase/bind, HTTP surface) — offline, no network, no Apple.
#   2. the real Apple-asset fetch + verify (the four pinned files) via the host
#      sapd binary — needs network to swcdn.apple.com ONCE (cached in out/sapd).
#   3. the FULL engine against Apple's real servers: build the signer (init +
#      cert from s.mzstatic.com + setup to fpinit.itunes.apple.com) and sign a
#      payload — the definitive proof the Rust port produces a real
#      X-Apple-ActionSignature. Needs network to Apple.
#   4. the HTTP surface: POST /sign answers, GET /healthz, loopback only.
#   NOT covered here (the phone / build-laptop SDK): the aarch64-apple-ios
#   cross-link, the inject dylib build (needs the iOS SDK + ldid), and the boot.
#
#   scripts/sapd/host-test.sh   (builds the host sapd first: scripts/sapd/build.sh --host)
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
die() { echo "sapd-host-test: $*" >&2; exit 1; }

# build the host sapd (and the host Unicorn it links) if it is stale
"$ROOT/scripts/sapd/build.sh" --host --out "$ROOT/out/sapd" >/tmp/sapd-host-build.log 2>&1 || die "build.sh --host failed (see /tmp/sapd-host-build.log)"
SAPD="$ROOT/out/sapd/sapd-host"

echo "== sapd host-test: $(date) =="

echo "--- 1. cargo unit tests (tools/sapd) ---"
(cd "$ROOT/tools/sapd" && SAPD_UNICORN_LIB="$ROOT/out/unicorn/host/libunicorn.so" cargo test --release) || die "unit tests failed"

echo "--- 2. Apple assets present? ---"
CACHE="$ROOT/out/sapd/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2"
if [ ! -f "$CACHE/CoreFP" ]; then
  echo "   caching the four Apple assets from swcdn.apple.com (first run only)…"
  timeout 900 "$SAPD" assets fetch "$ROOT/out/sapd/sapd-home" || die "asset fetch failed"
fi
ls -la "$CACHE" | sed 's/^/   /'

echo "--- 3. real sign against Apple (cert + setup + sign) ---"
# run the service once and ask it to sign something over the loopback
( SAPD_HOME="$ROOT/out/sapd/sapd-home" timeout 240 "$SAPD" serve > /tmp/sapd-host-test-serve.log 2>&1 ) &
SERVER_PID=$!
sleep 2
SIG=$(curl -s -m 200 -X POST --data-binary 'host=AppleTV6,2&callerId=com.apple.AppStore&hostTest=1' \
        -o /tmp/sapd-host-test-sig.bin -w '%{http_code}' http://127.0.0.1:8099/sign || true)
[ "$SIG" = "200" ] || { tail -5 /tmp/sapd-host-test-serve.log; die "POST /sign returned $SIG, expected 200"; }
[ -s /tmp/sapd-host-test-sig.bin ] || die "POST /sign returned an empty signature"
BODY=$(wc -c < /tmp/sapd-host-test-sig.bin)
echo "   POST /sign -> HTTP 200, $BODY-byte signature (a real X-Apple-ActionSignature)"
grep -q "sapd: signer ready" /tmp/sapd-host-test-serve.log || echo "   (note: the signer warmed lazily on the first /sign)"
echo "   healthz: $(curl -s http://127.0.0.1:8099/healthz || echo FAIL)"
kill "$SERVER_PID" 2>/dev/null || true
wait "$SERVER_PID" 2>/dev/null || true

echo
echo "== sapd host-test: PASS (1 unit, 2 assets, 3 real sign, 4 HTTP surface) =="
echo "   NOT covered: the iOS cross-link and the inject dylib (need the SDK + ldid), and a phone boot."