#!/usr/bin/env bash
# scripts/tracker/sync-readme.sh: README.md's device status from the live iOSOnAnd tracker
# (https://hackios.appaiproxy.com), for the devices of scripts/tracker/devices.tsv. curl + `oneios-tool json`
# (jq when no oneios-tool with a `json` command is found); no Python (CLAUDE.md).
#
# Usage:
#   scripts/tracker/sync-readme.sh [--dry-run]            print the two rendered blocks (the default)
#   scripts/tracker/sync-readme.sh --write [README]       replace the blocks between README's markers, in place
#   scripts/tracker/sync-readme.sh --check [README]       exit 0 when README matches the rendering, 1 (and a diff) if not
#   scripts/tracker/sync-readme.sh --status               a terminal table: slug, tracker status, area counts, tier
# Options (any mode):
#   --fixture-dir DIR    read DIR/SLUG.json instead of fetching (offline tests); a missing file = not on the tracker
#   --devices FILE       another devices table (default scripts/tracker/devices.tsv)
# README defaults to the repository's README.md.
#
# Markers (each on its own line, in README; everything outside them is kept byte for byte):
#   <!-- tracker:SLUG:start --> ... <!-- tracker:SLUG:end -->     SLUG = the devices.tsv row whose role is `home`
#                                                                  (s24-ultra): per-area table, GPU, features
#   <!-- tracker:devices:start --> ... <!-- tracker:devices:end -->   the devices table, every devices.tsv row
# A README without a pair (or with one twice, or end before start) is refused (exit 2), nothing is written.
#
# Environment:
#   TRACKER_URL    the tracker (default https://hackios.appaiproxy.com); devices are read from TRACKER_URL/api/devices/SLUG
#   ONEIOS_TOOL    the oneios-tool binary (default: oneios-tool on PATH, then tools/oneios-tool/target/{release,debug})
#   ONEIOS_JSON    jq or oneios-tool: force that JSON reader (the tests run both)
#   ONEIOS_REPO    the repo whose support tier is shown (default akshaynexus/OneiOS; a fork sets its own)
#
# Exit: 0 done (or up to date), 1 README drifted (--check), 2 usage, missing markers, a fetch or JSON error.
# Only the tracker's public read API is used: no login, nothing is sent but the GET of each device.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
TRACKER_URL=${TRACKER_URL:-https://hackios.appaiproxy.com}
TRACKER_URL=${TRACKER_URL%/}
ONEIOS_REPO=${ONEIOS_REPO:-akshaynexus/OneiOS}
DEVICES=$ROOT/scripts/tracker/devices.tsv
FIXTURES=
MODE=dry-run
README=$ROOT/README.md

die() { echo "sync-readme: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
  case $1 in
    --dry-run|--status) MODE=${1#--}; shift ;;
    --write|--check)
      MODE=${1#--}; shift
      if [ $# -gt 0 ] && [ "${1#--}" = "$1" ]; then README=$1; shift; fi ;;
    --fixture-dir) [ $# -ge 2 ] || die "--fixture-dir needs a folder"; FIXTURES=$2; shift 2 ;;
    --devices) [ $# -ge 2 ] || die "--devices needs a file"; DEVICES=$2; shift 2 ;;
    -h|--help) sed -n '2,/^set -euo/{/^set -euo/d;s/^# \{0,1\}//;p;}' "${BASH_SOURCE[0]}"; exit 0 ;;
    *) die "unknown argument: $1 (--help)" ;;
  esac
done
[ -f "$DEVICES" ] || die "no devices table: $DEVICES"
[ -z "$FIXTURES" ] || [ -d "$FIXTURES" ] || die "no fixture folder: $FIXTURES"

# --- the JSON reader -------------------------------------------------------------------------------------------
find_tool() {
  local t
  for t in "${ONEIOS_TOOL:-}" "$(command -v oneios-tool 2>/dev/null || true)" \
           "$ROOT/tools/oneios-tool/target/release/oneios-tool" "$ROOT/tools/oneios-tool/target/debug/oneios-tool"; do
    [ -n "$t" ] && [ -x "$t" ] && "$t" json --help >/dev/null 2>&1 && { printf '%s' "$t"; return 0; }
  done
  return 1
}
case ${ONEIOS_JSON:-} in
  jq) command -v jq >/dev/null || die "ONEIOS_JSON=jq but no jq on PATH"; JSON=jq ;;
  oneios-tool) TOOL=$(find_tool) || die "ONEIOS_JSON=oneios-tool but no oneios-tool with a json command (ONEIOS_TOOL)"; JSON=tool ;;
  '') if TOOL=$(find_tool); then JSON=tool
      elif command -v jq >/dev/null; then JSON=jq
      else die "no JSON reader: build oneios-tool (docs/building.md section 10) or install jq"; fi ;;
  *) die "ONEIOS_JSON must be jq or oneios-tool" ;;
esac

# jq_get FILE PATH: oneios-tool's PATH (KEY.N.KEY[FIELD=TEXT]...; no dots inside TEXT) as a jq filter; first value.
jq_get() {
  local file=$1 path=$2 filter=. i=0 seg key inner
  local -a segs
  IFS=. read -r -a segs <<<"$path"
  set -- "$file"
  for seg in "${segs[@]}"; do
    i=$((i + 1))
    case $seg in
      *\[*=*\])
        key=${seg%%\[*}; inner=${seg#*\[}; inner=${inner%\]}
        set -- "$@" --arg "k$i" "$key" --arg "f$i" "${inner%%=*}" --arg "t$i" "${inner#*=}"
        filter="$filter | (.[\$k$i]? // empty) | .[]? | select((.[\$f$i]? | if type == \"string\" then . else tojson end) == \$t$i)" ;;
      *[!0-9]*|'') set -- "$@" --arg "k$i" "$seg"; filter="$filter | objects | .[\$k$i]" ;;
      *) filter="$filter | arrays | .[$seg]" ;;
    esac
  done
  local f=$1; shift
  jq -r "$@" "first($filter | select(. != null)) | if type == \"string\" then . else tojson end" "$f"
}

# jget FILE PATH: the value (a string as it is, else compact JSON); empty when missing or null.
jget() {
  local v
  if [ "$JSON" = tool ]; then v=$("$TOOL" json get --default '' "$1" "$2" 2>/dev/null) || v=
  else v=$(jq_get "$1" "$2" 2>/dev/null) || v=; fi
  [ "$v" = null ] && v=
  printf '%s' "$v"
}

json_ok() {
  if [ "$JSON" = tool ]; then "$TOOL" json check "$1" >/dev/null 2>&1; else jq -e 'type == "object"' "$1" >/dev/null 2>&1; fi
}

# --- text helpers ----------------------------------------------------------------------------------------------
# cell TEXT: one Markdown table cell: newlines and tabs to spaces, runs of spaces squeezed, `\` `|` escaped, `<` as
# &lt; (so no text from the tracker can open an HTML comment or close a marker), trimmed; empty -> "—".
cell() {
  local s
  s=$(printf '%s' "$1" | tr '\r\n\t' '   ' | tr -s ' ' | sed -e 's/^ //' -e 's/ $//' -e 's/\\/\\\\/g' -e 's/|/\\|/g' -e 's/</\&lt;/g')
  [ -n "$s" ] || s='—'
  printf '%s' "$s"
}
day() { if [ -n "$1" ]; then printf '%s' "${1:0:10}"; else printf '—'; fi; }   # never empty: tab-separated fields must not be
badge() {
  case $1 in
    works) printf 'works' ;; in-progress) printf 'in progress' ;; broken) printf 'not working' ;;
    unknown|'') printf 'unknown' ;; *) cell "$1" ;;
  esac
}
# srclink SOURCE: a link for an http(s) source (label: PATH@SHA7 for a GitHub blob, else the host), else the text.
srclink() {
  local s=$1 rest host label
  case $s in
    http://*|https://*)
      case $s in *' '*|*'|'*|*')'*|*'<'*) cell "$s"; return ;; esac
      rest=${s#*://}; host=${rest%%/*}
      label=$host
      case $s in
        https://github.com/*/blob/*)
          rest=${s#https://github.com/*/blob/}; local sha=${rest%%/*} p=${rest#*/}; p=${p%%#*}
          label="${p}@${sha:0:7}" ;;
        https://github.com/*) label=${rest#github.com/}; label=${label%%#*} ;;
      esac
      printf '[%s](%s)' "$(cell "$label")" "$s" ;;
    '') printf '—' ;;
    *) cell "$s" ;;
  esac
}
repolinks() { # comma-separated OWNER/REPO -> links
  local IFS=, r out= sep=
  [ "$1" = - ] && return 0
  for r in $1; do out="$out$sep[$r](https://github.com/$r)"; sep=', '; done
  printf '%s' "$out"
}

# --- the devices -----------------------------------------------------------------------------------------------
WORK=$(mktemp -d "${TMPDIR:-/tmp}/sync-readme.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

SLUGS=()
HOME_SLUG=
while IFS=$'\t' read -r slug label model photo role repos notes || [ -n "${slug:-}" ]; do
  case $slug in ''|'#'*|slug) continue ;; esac
  case $slug in *[!a-z0-9-]*) die "$DEVICES: bad slug '$slug'" ;; esac
  [ -n "${notes:-}" ] || die "$DEVICES: row '$slug' needs 7 tab-separated fields (- for an empty one)"
  case $role in home|merged|ported|fork) ;; *) die "$DEVICES: row '$slug': role '$role' (home, merged, ported, fork)" ;; esac
  [ "$role" != home ] || [ -z "$HOME_SLUG" ] || die "$DEVICES: two home rows ($HOME_SLUG, $slug)"
  [ "$role" = home ] && HOME_SLUG=$slug
  SLUGS+=("$slug")
  printf '%s\n' "$label" "$model" "$photo" "$role" "$repos" "$notes" > "$WORK/$slug.row"
done < "$DEVICES"
[ ${#SLUGS[@]} -gt 0 ] || die "$DEVICES: no devices"
[ -n "$HOME_SLUG" ] || die "$DEVICES: no row with role home"
row() { sed -n "${2}p" "$WORK/$1.row"; }   # row SLUG N: 1 label 2 model 3 photo 4 role 5 repos 6 notes

# fetch SLUG: $WORK/SLUG.json, or no file when the tracker does not list the device (404 / no fixture).
fetch() {
  local slug=$1 out=$WORK/$1.json code
  if [ -n "$FIXTURES" ]; then
    [ -f "$FIXTURES/$slug.json" ] || return 0
    cp "$FIXTURES/$slug.json" "$out"
  else
    code=$(curl -sS -o "$out" -w '%{http_code}' --max-time 30 -H 'Accept: application/json' "$TRACKER_URL/api/devices/$slug") \
      || die "fetching $TRACKER_URL/api/devices/$slug failed"
    case $code in
      200) ;;
      404) rm -f "$out"; return 0 ;;
      *) die "$TRACKER_URL/api/devices/$slug answered HTTP $code" ;;
    esac
  fi
  json_ok "$out" || die "$slug: the tracker's answer is not a JSON object"
  [ -n "$(jget "$out" device.slug)" ] || die "$slug: the tracker's answer has no device.slug"
}
for s in "${SLUGS[@]}"; do fetch "$s"; done
have() { [ -f "$WORK/$1.json" ]; }
dget() { jget "$WORK/$1.json" "device.$2"; }

# areas SLUG: one line per iOS status, "RANK<tab>NAME<tab>STATE<tab>DETAIL<tab>DAY<tab>SOURCE", cells escaped, sorted
# (works, in progress, broken, unknown; then by name: LC_ALL=C, the same order on every machine).
areas() {
  local f=$WORK/$1.json i=0 os state name rank
  while [ -n "$(jget "$f" "device.statuses.$i")" ]; do
    os=$(jget "$f" "device.statuses.$i.os")
    if [ -z "$os" ] || [ "$os" = ios ]; then
      state=$(jget "$f" "device.statuses.$i.state")
      name=$(jget "$f" "device.statuses.$i.area_name"); [ -n "$name" ] || name=$(jget "$f" "device.statuses.$i.area_slug")
      case $state in works) rank=1 ;; in-progress) rank=2 ;; broken) rank=3 ;; *) rank=4 ;; esac
      printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$rank" "$(cell "$name")" "$state" \
        "$(cell "$(jget "$f" "device.statuses.$i.detail")")" "$(day "$(jget "$f" "device.statuses.$i.updated")")" \
        "$(srclink "$(jget "$f" "device.statuses.$i.source")")"
    fi
    i=$((i + 1))
  done | LC_ALL=C sort -t "$(printf '\t')" -k1,1 -k2,2
}

# --- rendering -------------------------------------------------------------------------------------------------
render_home() {
  local s=$HOME_SLUG v w=0 p=0 b=0 u=0 works= prog= broke= unknowns= wsep= psep= bsep= usep= rank name state detail upd src
  echo "<!-- Generated by scripts/tracker/sync-readme.sh from the iOSOnAnd tracker; edit the tracker, not this block. -->"
  echo
  if ! have "$s"; then
    echo "$(cell "$(row "$s" 1)") is not on the [iOSOnAnd tracker]($TRACKER_URL) yet."
    return
  fi
  areas "$s" > "$WORK/areas"
  while IFS=$'\t' read -r rank name state detail upd src; do
    case $rank in
      1) w=$((w + 1)); works="$works$wsep$name"; wsep=', ' ;;
      2) p=$((p + 1)); prog="$prog$psep$name"; psep=', ' ;;
      3) b=$((b + 1)); broke="$broke$bsep$name"; bsep=', ' ;;
      *) u=$((u + 1)); unknowns="$unknowns$usep$name"; usep=', ' ;;
    esac
  done < "$WORK/areas"
  printf 'Live status of the %s on the [iOSOnAnd tracker](%s/device/%s): **%s**' \
    "$(cell "$(dget "$s" name)")" "$TRACKER_URL" "$s" "$(cell "$(dget "$s" status)")"
  v=$(dget "$s" ios_version); [ -z "$v" ] || printf ', %s' "$(cell "$v")"
  v=$(dget "$s" updated); [ -z "$v" ] || printf ' (updated %s)' "$(day "$v")"
  printf ' — %s works, %s in progress, %s not working' "$w" "$p" "$b"
  [ "$u" -eq 0 ] || printf ', %s unknown' "$u"
  printf ' ([full per-area notes & sources](%s/device/%s)).\n' "$TRACKER_URL" "$s"
  v=$(dget "$s" best_result); [ -z "$v" ] || printf '\n**Best result:** %s\n' "$(cell "$v")"
  echo
  echo '| Status | Details |'
  echo '|---|---|'
  [ "$w" -eq 0 ] || printf '| **Works (%s)** | %s |\n' "$w" "$works"
  [ "$p" -eq 0 ] || printf '| **In progress (%s)** | %s |\n' "$p" "$prog"
  [ "$b" -eq 0 ] || printf '| **Not working (%s)** | %s |\n' "$b" "$broke"
  [ "$u" -eq 0 ] || printf '| **Unknown / out of scope (%s)** | %s |\n' "$u" "$unknowns"

  # GPU: compact one-line summary of the accel record and open GPU issues.
  local label method stack lo hi gpu f=$WORK/$s.json i=0 open=0 all=0 gpu_cell=
  gpu=$(dget "$s" gpu); label=$(dget "$s" gpu_accel.method_label); method=$(dget "$s" gpu_accel.method)
  stack=$(dget "$s" gpu_accel.stack); lo=$(dget "$s" gpu_accel.fps_low); hi=$(dget "$s" gpu_accel.fps_high)
  while [ -n "$(jget "$f" "device.gpu_issues.$i")" ]; do
    all=$((all + 1)); [ "$(jget "$f" "device.gpu_issues.$i.state")" = fixed ] || open=$((open + 1)); i=$((i + 1))
  done
  if [ -n "$gpu$label$method$stack" ] || [ $all -gt 0 ]; then
    gpu_cell=$(cell "${gpu:-unknown GPU}")
    if [ -n "$label$method" ]; then
      gpu_cell="$gpu_cell, $(cell "${label:-$method}")"
      [ -z "$label" ] || [ -z "$method" ] || gpu_cell="$gpu_cell (\`$(cell "$method")\`)"
    fi
    if [ -n "$lo$hi" ]; then
      if [ -n "$lo" ] && [ -n "$hi" ]; then gpu_cell="$gpu_cell; ${lo}-${hi} fps"; else gpu_cell="$gpu_cell; ${lo}${hi} fps"; fi
    fi
    [ $all -eq 0 ] || gpu_cell="$gpu_cell; $open open GPU issue(s) ($all tracked)"
    printf '| **GPU** | %s |\n' "$gpu_cell"
  fi

  # Features (AirDrop, AirPlay, Flashlight, S Pen, Video playback, ...).
  local feats= fsep= fn fs
  i=0
  while [ -n "$(jget "$f" "device.features.$i")" ]; do
    fn=$(jget "$f" "device.features.$i.name"); fs=$(jget "$f" "device.features.$i.state")
    feats="$feats$fsep$(cell "$fn") ($(badge "$fs"))"; fsep=', '; i=$((i + 1))
  done
  [ -z "$feats" ] || printf '| **Features** | %s |\n' "$feats"
  echo
  printf 'Updated with `scripts/tracker/sync-readme.sh --write`; the tracker is the source of truth ([docs/fork-backport.md](docs/fork-backport.md) Phase 4).\n'
}

# tier SLUG: ONEIOS_REPO's entry in the tracker's supported_by (support, and the repo it came via), else the role.
tier() {
  local s=$1 sup via
  if have "$s"; then
    sup=$(dget "$s" "supported_by[repo=$ONEIOS_REPO].support")
    via=$(dget "$s" "supported_by[repo=$ONEIOS_REPO].via")
    if [ -n "$sup" ]; then
      printf '%s' "$(cell "$sup")"
      if [ -n "$via" ]; then
        case $via in
          *[!A-Za-z0-9._/-]*|/*|*/|*/*/*) printf ' via %s' "$(cell "$via")" ;;
          */*) printf ' via [%s](https://github.com/%s)' "$via" "$via" ;;
          *) printf ' via %s' "$(cell "$via")" ;;
        esac
      fi
      return
    fi
  fi
  case $(row "$s" 4) in
    home) printf 'primary (devices.tsv)' ;; fork) printf 'fork only (devices.tsv)' ;; *) printf '%s (devices.tsv)' "$(row "$s" 4)" ;;
  esac
}

render_devices() {
  local s label model photo role repos notes st v
  echo "<!-- Generated by scripts/tracker/sync-readme.sh from scripts/tracker/devices.tsv and the iOSOnAnd tracker. -->"
  echo
  echo '| | Device | OneiOS support | Tracker status | Best result |'
  echo '|---|---|---|---|---|'
  for s in "${SLUGS[@]}"; do
    label=$(row "$s" 1); model=$(row "$s" 2); photo=$(row "$s" 3); role=$(row "$s" 4); repos=$(row "$s" 5); notes=$(row "$s" 6)
    printf '| '
    [ "$photo" = - ] || printf '![%s](%s)' "$(cell "$label")" "$photo"
    printf ' | %s (%s)' "$(cell "$label")" "$(cell "$model")"
    if [ "$role" = home ]; then printf ' — **this repo**'; else v=$(repolinks "$repos"); [ -z "$v" ] || printf ' — %s' "$v"; fi
    [ "$notes" = - ] || printf ' · [%s](%s)' "$notes" "$notes"
    if have "$s"; then
      printf ' · [tracker](%s/device/%s)' "$TRACKER_URL" "$s"
      st=$(cell "$(dget "$s" status)")
      v=$(dget "$s" ios_version); [ -z "$v" ] || st="$st, $(cell "$v")"
      v=$(dget "$s" updated); [ -z "$v" ] || st="$st (updated $(day "$v"))"
      printf ' | %s | %s | %s |\n' "$(tier "$s")" "$st" "$(cell "$(dget "$s" best_result)")"
    else
      printf ' | %s | not on the tracker yet | — |\n' "$(tier "$s")"
    fi
  done
}

# render_all: both blocks' insides (no marker lines), into $WORK/block.home and $WORK/block.devices.
render_all() {
  render_home > "$WORK/block.home"
  render_devices > "$WORK/block.devices"
}

# splice README OUT: README with both marker blocks replaced; exit 2 on a missing or broken pair.
splice() {
  local m
  for m in "$HOME_SLUG" devices; do
    [ "$(grep -cFx "<!-- tracker:$m:start -->" "$1" || true)" = 1 ] || die "$1: needs exactly one line '<!-- tracker:$m:start -->' (docs/fork-backport.md Phase 4)"
    [ "$(grep -cFx "<!-- tracker:$m:end -->" "$1" || true)" = 1 ] || die "$1: needs exactly one line '<!-- tracker:$m:end -->' (docs/fork-backport.md Phase 4)"
  done
  awk -v hs="<!-- tracker:$HOME_SLUG:start -->" -v he="<!-- tracker:$HOME_SLUG:end -->" \
      -v ds="<!-- tracker:devices:start -->" -v de="<!-- tracker:devices:end -->" \
      -v hf="$WORK/block.home" -v df="$WORK/block.devices" '
    function emit(f,  l) { while ((getline l < f) > 0) print l; close(f) }
    skip == "" && $0 == hs { print; emit(hf); skip = he; next }
    skip == "" && $0 == ds { print; emit(df); skip = de; next }
    skip != "" { if ($0 == skip) { print; skip = "" } else if ($0 == hs || $0 == ds) { bad = 1; exit }; next }
    $0 == he || $0 == de { bad = 1; exit }
    { print }
    END { if (bad || skip != "") exit 3 }' "$1" > "$2" || die "$1: the tracker markers are out of order or nested"
}

case $MODE in
  dry-run)
    render_all
    echo "<!-- tracker:$HOME_SLUG:start -->"; cat "$WORK/block.home"; echo "<!-- tracker:$HOME_SLUG:end -->"
    echo
    echo "<!-- tracker:devices:start -->"; cat "$WORK/block.devices"; echo "<!-- tracker:devices:end -->" ;;
  write)
    [ -f "$README" ] || die "no README: $README"
    render_all
    out=$WORK/readme.new
    splice "$README" "$out"
    if cmp -s "$README" "$out"; then echo "sync-readme: $README is up to date"
    else cat "$out" > "$README"; echo "sync-readme: updated $README"; fi ;;
  check)
    [ -f "$README" ] || die "no README: $README"
    render_all
    splice "$README" "$WORK/readme.new"
    if diff -u --label "$README" --label "$README (tracker)" "$README" "$WORK/readme.new"; then
      echo "sync-readme: $README is up to date with the tracker"
    else
      echo "sync-readme: $README drifted from the tracker: run scripts/tracker/sync-readme.sh --write" >&2; exit 1
    fi ;;
  status)
    printf '%-12s %-18s %5s %5s %5s %5s  %-26s %s\n' SLUG STATUS WORKS PROG BROKE UNKN "TIER ($ONEIOS_REPO)" UPDATED
    for s in "${SLUGS[@]}"; do
      if have "$s"; then
        areas "$s" > "$WORK/areas"
        t=$(tier "$s" | sed -e 's/\[\([^]]*\)\]([^)]*)/\1/g')
        printf '%-12s %-18s %5s %5s %5s %5s  %-26s %s\n' "$s" "$(dget "$s" status)" \
          "$(grep -c '^1' "$WORK/areas" || true)" "$(grep -c '^2' "$WORK/areas" || true)" \
          "$(grep -c '^3' "$WORK/areas" || true)" "$(grep -c '^4' "$WORK/areas" || true)" "$t" "$(day "$(dget "$s" updated)")"
      else
        printf '%-12s %-18s %5s %5s %5s %5s  %-26s %s\n' "$s" "not on tracker" - - - - "$(tier "$s")" -
      fi
    done ;;
esac
