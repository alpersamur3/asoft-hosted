#!/usr/bin/env bash
# scripts/tracker/test-sync-readme.sh: offline tests of scripts/tracker/sync-readme.sh on small synthetic tracker
# answers (a temporary folder, removed at the end; no network). Run with each JSON reader found: jq, and
# `oneios-tool json` (ONEIOS_TOOL, oneios-tool on PATH, or tools/oneios-tool/target/{release,debug}); both must
# render the same bytes. At least one reader is required.
#   scripts/tracker/test-sync-readme.sh        exit 0 when every check passes
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
SYNC=$HERE/sync-readme.sh
T=$(mktemp -d "${TMPDIR:-/tmp}/test-sync-readme.XXXXXX")
trap 'rm -rf "$T"' EXIT
fails=0 passes=0
ok() { passes=$((passes + 1)); echo "ok   $*"; }
bad() { fails=$((fails + 1)); echo "FAIL $*" >&2; }
has() { grep -qF -- "$2" "$1" && ok "$3" || { bad "$3: no '$2' in $1"; sed 's/^/     | /' "$1" >&2; }; }
hasnt() { grep -qF -- "$2" "$1" && { bad "$3: '$2' in $1"; } || ok "$3"; }

# --- fixtures ----------------------------------------------------------------------------------------------------
mkdir -p "$T/fx"
printf 'slug\tlabel\tmodel_soc\tphoto_path\trole\tsource_repos\tnotes_link\n# a comment\n' > "$T/devices.tsv"
printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
  home-ph 'Test Home' 'TH-1, SoC A' docs/images/home.jpg home - docs/home.md \
  port-ph 'Test Port' 'TP-2, SoC B' - ported 'someone/Port,other/Port2' - \
  gone-ph 'Not Listed' 'NL-3' - fork lone/Fork docs/forks.md >> "$T/devices.tsv"

cat > "$T/fx/home-ph.json" <<'EOF'
{"device": {"slug": "home-ph", "name": "Test Home", "status": "in-progress", "ios_version": "iOS 27.0.1",
 "best_result": "Home Screen | returns\nto One UI", "updated": "2026-11-20T10:00:00.000Z", "gpu": "GPU X",
 "gpu_accel": {"method": "virtio-gpu", "method_label": "Forwarded", "stack": "A -> B", "fps_low": 30, "fps_high": 60, "fps_note": "idle"},
 "gpu_issues": [{"state": "open"}, {"state": "fixed"}],
 "features": [{"name": "Pen", "state": "works"}],
 "supported_by": [{"repo": "other/Thing", "support": "claimed", "via": null},
                  {"repo": "akshaynexus/OneiOS", "support": "primary", "via": null}],
 "statuses": [
  {"area_slug": "wifi", "area_name": "Wi-Fi", "os": "ios", "state": "works", "detail": "Works | with a pipe\tand a tab\nand a line",
   "source": "https://github.com/o/r/blob/0123456789abcdef/docs/x.md#part", "updated": "2026-11-21T00:00:00Z"},
  {"area_slug": "boot", "area_name": "Boot", "os": "ios", "state": "works", "detail": "Boots <!-- tracker:devices:end --> fine",
   "source": "README#what-works", "updated": "2026-11-22T00:00:00Z"},
  {"area_slug": "gpu", "area_name": "GPU", "os": "ios", "state": "broken", "detail": "", "updated": "2026-11-23T00:00:00Z"},
  {"area_slug": "cam", "os": "ios", "state": "in-progress", "detail": "half", "source": null},
  {"area_slug": "sms", "area_name": "SMS", "os": "ios", "state": "unknown", "detail": "Not a goal"},
  {"area_slug": "mac", "area_name": "macOS only", "os": "macos", "state": "works", "detail": "other OS"}
 ]}}
EOF
cat > "$T/fx/port-ph.json" <<'EOF'
{"device": {"slug": "port-ph", "name": "Test Port", "status": "working",
 "supported_by": [{"repo": "akshaynexus/OneiOS", "support": "ported", "via": "someone/Port", "note": "n"}],
 "statuses": []}}
EOF

cat > "$T/README.md" <<'EOF'
# Title

Intro with trailing spaces
<!-- tracker:home-ph:start -->
stale home block
<!-- tracker:home-ph:end -->

## Devices

	a tab-indented line
<!-- tracker:devices:start -->
| stale | table |
<!-- tracker:devices:end -->

Footer.
EOF
sed -e '/^stale home block$/d' -e '/^| stale | table |$/d' "$T/README.md" > "$T/expect-outside"

readers=()
command -v jq >/dev/null && readers+=(jq) || echo "skip jq: not installed"
tool=
for c in "${ONEIOS_TOOL:-}" "$(command -v oneios-tool 2>/dev/null || true)" \
         "$ROOT/tools/oneios-tool/target/release/oneios-tool" "$ROOT/tools/oneios-tool/target/debug/oneios-tool"; do
  [ -n "$c" ] && [ -x "$c" ] && "$c" json --help >/dev/null 2>&1 && { tool=$c; break; }
done
[ -n "$tool" ] && readers+=(oneios-tool) || echo "skip oneios-tool: no binary with a json command (ONEIOS_TOOL)"
[ ${#readers[@]} -gt 0 ] || { echo "FAIL: neither jq nor oneios-tool json is available" >&2; exit 1; }

run() { ONEIOS_JSON=$r ONEIOS_TOOL=${tool:-} TRACKER_URL=https://tracker.test "$SYNC" --devices "$T/devices.tsv" --fixture-dir "$T/fx" "$@"; }

for r in "${readers[@]}"; do
  echo "== reader: $r"
  d=$T/$r; mkdir -p "$d"

  # 1. --dry-run formatting
  run --dry-run > "$d/dry.md" || bad "$r: --dry-run exit $?"
  run > "$d/default.md"; cmp -s "$d/dry.md" "$d/default.md" && ok "$r: --dry-run is the default" || bad "$r: default differs from --dry-run"
  has "$d/dry.md" '| **Works (2)** | Boot, Wi-Fi |' "$r: compact works row sorted by name"
  has "$d/dry.md" '| **In progress (1)** | cam |' "$r: compact in-progress row with fallback area_slug"
  has "$d/dry.md" '| **Not working (1)** | GPU |' "$r: compact broken row"
  has "$d/dry.md" '| **Unknown / out of scope (1)** | SMS |' "$r: compact unknown row"
  hasnt "$d/dry.md" 'macOS only' "$r: a non-iOS status is left out"
  has "$d/dry.md" '2 works, 1 in progress, 1 not working, 1 unknown' "$r: area counts"
  has "$d/dry.md" '**Best result:** Home Screen \| returns to One UI' "$r: best result escaped"
  has "$d/dry.md" '| **GPU** | GPU X, Forwarded (`virtio-gpu`); 30-60 fps; 1 open GPU issue(s) (2 tracked) |' "$r: compact GPU row"
  has "$d/dry.md" '| **Features** | Pen (works) |' "$r: features row without emojis"
  hasnt "$d/dry.md" '✅' "$r: no emojis in rendered output"
  has "$d/dry.md" '[iOSOnAnd tracker](https://tracker.test/device/home-ph): **in-progress**, iOS 27.0.1 (updated 2026-11-20)' "$r: home header"
  has "$d/dry.md" '| ![Test Home](docs/images/home.jpg) | Test Home (TH-1, SoC A) — **this repo** · [docs/home.md](docs/home.md) · [tracker](https://tracker.test/device/home-ph) | primary | in-progress, iOS 27.0.1 (updated 2026-11-20) | Home Screen \| returns to One UI |' "$r: home device row"
  has "$d/dry.md" '|  | Test Port (TP-2, SoC B) — [someone/Port](https://github.com/someone/Port), [other/Port2](https://github.com/other/Port2) · [tracker](https://tracker.test/device/port-ph) | ported via [someone/Port](https://github.com/someone/Port) | working | — |' "$r: port row: no photo, missing optional fields"
  has "$d/dry.md" '|  | Not Listed (NL-3) — [lone/Fork](https://github.com/lone/Fork) · [docs/forks.md](docs/forks.md) | fork only (devices.tsv) | not on the tracker yet | — |' "$r: a device not on the tracker"
  [ "$(grep -c '^<!-- tracker:' "$d/dry.md")" = 4 ] && ok "$r: four marker lines" || bad "$r: marker lines"

  # 2. --write replaces only the blocks
  cp "$T/README.md" "$d/README.md"
  run --write "$d/README.md" > /dev/null || bad "$r: --write exit $?"
  awk '/^<!-- tracker:[a-z-]+:start -->$/ { print; skip = 1; next } /^<!-- tracker:[a-z-]+:end -->$/ { skip = 0 } !skip' "$d/README.md" > "$d/outside"
  cmp -s "$d/outside" "$T/expect-outside" && ok "$r: --write keeps everything outside the markers byte for byte" \
    || { bad "$r: --write changed text outside the markers"; diff "$T/expect-outside" "$d/outside" >&2 || true; }
  hasnt "$d/README.md" 'stale' "$r: --write removed the old blocks"
  has "$d/README.md" '| **Works (2)** | Boot, Wi-Fi |' "$r: --write put the new home block in"
  has "$d/README.md" '| Test Port (TP-2, SoC B)' "$r: --write put the new devices table in"
  cp "$d/README.md" "$d/README.once"
  run --write "$d/README.md" > "$d/write2.out"
  cmp -s "$d/README.md" "$d/README.once" && grep -q 'up to date' "$d/write2.out" && ok "$r: a second --write changes nothing" || bad "$r: --write is not idempotent"

  # 3. --check
  run --check "$d/README.md" > /dev/null 2>&1 && ok "$r: --check passes after --write" || bad "$r: --check failed after --write"
  sed 's/Boot, Wi-Fi/Boot, Broken/' "$d/README.md" > "$d/README.drift"
  set +e; run --check "$d/README.drift" > "$d/check.out" 2>&1; rc=$?; set -e
  [ $rc = 1 ] && grep -q '^-.*Boot, Broken' "$d/check.out" && ok "$r: --check exits 1 with a diff when drifted" || bad "$r: --check on drift: exit $rc"
  run --check "$T/README.md" > /dev/null 2>&1 && bad "$r: --check passed a stale README" || ok "$r: --check fails a stale README"

  # missing or broken markers
  grep -v 'tracker:devices:end' "$T/README.md" > "$d/README.nomark"; cp "$d/README.nomark" "$d/README.nomark.orig"
  set +e; run --write "$d/README.nomark" > /dev/null 2> "$d/nomark.err"; rc=$?; set -e
  [ $rc = 2 ] && grep -q "tracker:devices:end" "$d/nomark.err" && cmp -s "$d/README.nomark" "$d/README.nomark.orig" \
    && ok "$r: a missing marker is refused (exit 2), the file unchanged" || bad "$r: missing marker: exit $rc"
  printf '%s\n' '<!-- tracker:home-ph:start -->' '<!-- tracker:devices:start -->' '<!-- tracker:home-ph:end -->' '<!-- tracker:devices:end -->' > "$d/README.nested"
  set +e; run --check "$d/README.nested" > /dev/null 2>&1; rc=$?; set -e
  [ $rc = 2 ] && ok "$r: nested markers are refused (exit 2)" || bad "$r: nested markers: exit $rc"

  # 4. --status
  run --status > "$d/status.out" || bad "$r: --status exit $?"
  grep -Eq '^home-ph +in-progress +2 +1 +1 +1  primary' "$d/status.out" && ok "$r: --status counts" || { bad "$r: --status"; cat "$d/status.out" >&2; }
  grep -Eq '^gone-ph +not on tracker' "$d/status.out" && ok "$r: --status shows a device not on the tracker" || bad "$r: --status missing device"
done

# Both readers render the same bytes.
if [ ${#readers[@]} = 2 ]; then
  cmp -s "$T/jq/dry.md" "$T/oneios-tool/dry.md" && cmp -s "$T/jq/README.md" "$T/oneios-tool/README.md" \
    && ok "jq and oneios-tool json render the same bytes" || { bad "jq and oneios-tool json differ"; diff "$T/jq/dry.md" "$T/oneios-tool/dry.md" >&2 || true; }
fi

# Bad usage.
set +e; "$SYNC" --bogus > /dev/null 2>&1; rc=$?; set -e
[ $rc = 2 ] && ok "an unknown argument exits 2" || bad "unknown argument: exit $rc"

echo "$passes passed, $fails failed (readers: ${readers[*]})"
[ $fails = 0 ]
