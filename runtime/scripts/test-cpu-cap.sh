#!/bin/sh
# Exercise the real Android-takeover CPU-cap loop against a private fake sysfs tree.
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)
SWITCH="$ROOT/runtime/scripts/oneios_switch.sh"
TEST_SH=${ONEIOS_TEST_SH:-/bin/sh}
[ -x "$TEST_SH" ] || { echo "thermal-cap test: shell is not executable: $TEST_SH" >&2; exit 1; }

# The production script refuses ONEIOS_TEST_ROOT when run as root. Keep that safeguard intact in root-run CI too;
# map only this test process to an unprivileged uid in a user namespace (the host suite already requires userns).
if [ "$(id -u)" = 0 ]; then
    command -v unshare >/dev/null 2>&1 || { echo "thermal-cap test: unshare is required to run safely as an unprivileged user" >&2; exit 1; }
    exec unshare --user --map-user=65534 --map-group=65534 -- "$TEST_SH" "$SELF"
fi

TMP_CANDIDATE=${TMPDIR:-/tmp}
[ -d "$TMP_CANDIDATE" ] && [ -w "$TMP_CANDIDATE" ] || TMP_CANDIDATE=/tmp
TMP_BASE=$(cd "$TMP_CANDIDATE" && pwd)
FIXTURE=
cleanup() {
    if [ -n "$FIXTURE" ]; then
        case "$FIXTURE" in
            "$TMP_BASE"/oneios-cpu-cap.*) rm -rf "$FIXTURE" ;;
            *) echo "thermal-cap test: refusing to remove unexpected fixture path: $FIXTURE" >&2; exit 1 ;;
        esac
        FIXTURE=
    fi
}
trap cleanup EXIT

fail() { echo "thermal-cap test: FAIL: $*" >&2; exit 1; }
contains() {
    printf '%s\n' "$OUTPUT" | grep -F "$1" >/dev/null || fail "missing output: $1"
}
equals_file() {
    value=$(cat "$1")
    [ "$value" = "$2" ] || fail "$1: expected '$2', got '$value'"
}

new_fixture() { # <case-tenths-C> <battery-tenths-C>
    FIXTURE=$(mktemp -d "$TMP_BASE/oneios-cpu-cap.XXXXXX")
    case "$FIXTURE" in "$TMP_BASE"/oneios-cpu-cap.*) ;; *) fail "mktemp returned unexpected path: $FIXTURE" ;; esac
    stage="$FIXTURE/data/local/tmp/oneios"
    mkdir -p "$stage/control/base" "$stage/session" "$FIXTURE/bin" \
        "$FIXTURE/sys/devices/system/cpu/cpufreq/policy0" "$FIXTURE/sys/class/power_supply/battery"
    printf 'running\n' > "$stage/control/state"
    printf 'takeover\n' > "$stage/control/base/mode"
    printf '/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq 300000 3000000\n' > "$stage/control/base/clocks"
    printf '300000\n' > "$FIXTURE/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_min_freq"
    printf '3000000\n' > "$FIXTURE/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq"
    printf '%s\n' "$1" > "$FIXTURE/sys/class/power_supply/battery/lrp"
    printf '%s\n' "$2" > "$FIXTURE/sys/class/power_supply/battery/temp"
    printf '0\n' > "$FIXTURE/thermal-step"
    cat > "$FIXTURE/bin/sleep" <<'FAKE_SLEEP'
#!/bin/sh
t=$ONEIOS_TEST_ROOT
s=$(cat "$t/thermal-step")
s=$((s + 1))
echo "$s" > "$t/thermal-step"
line=$(sed -n "${s}p" "$t/thermal-next")
if [ -n "$line" ]; then
    set -- $line
    if [ "$1" = missing ]; then
        rm -f "$t/sys/class/power_supply/battery/lrp"
    else
        echo "$1" > "$t/sys/class/power_supply/battery/lrp"
    fi
    echo "$2" > "$t/sys/class/power_supply/battery/temp"
else
    echo returned > "$t/data/local/tmp/oneios/control/state"
fi
FAKE_SLEEP
    chmod 700 "$FIXTURE/bin/sleep"
}

run_cap() {
    if OUTPUT=$(ONEIOS_TEST_ROOT="$FIXTURE" "$TEST_SH" "$SWITCH" --cpu-cap 2>&1); then
        return 0
    else
        rc=$?
        printf '%s\n' "$OUTPUT" >&2
        return "$rc"
    fi
}

# Case-only level 3 at 50 C must cool one step after three readings below 48 C, without asking for return.
new_fixture 500 300
printf '479 300\n479 300\n479 300\n' > "$FIXTURE/thermal-next"
run_cap || fail "case-only CPU cap loop exited unsuccessfully"
contains "level 3 (50 % of each policy's top; stricter cap from case"
contains "level 2 (65 % of each policy's top; stricter cap from case"
equals_file "$FIXTURE/data/local/tmp/oneios/control/cpu-cap.level" 2
equals_file "$FIXTURE/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq" 1950000
[ ! -e "$FIXTURE/data/local/tmp/oneios/session/return.request" ] || fail "case-only level 3 requested return"
cleanup
echo "thermal-cap test: pass (case level 3 cools to level 2 without return)"

# Either a malformed sample or a missing file breaks the streak. One cool read after it cannot lower the cap.
for bad_case in invalid missing; do
    new_fixture 500 300
    printf '479 300\n479 300\n%s 300\n479 300\n' "$bad_case" > "$FIXTURE/thermal-next"
    run_cap || fail "interrupted CPU cap loop exited unsuccessfully"
    equals_file "$FIXTURE/data/local/tmp/oneios/control/cpu-cap.level" 3
    equals_file "$FIXTURE/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq" 1500000
    cleanup
done
echo "thermal-cap test: pass (invalid and missing samples break the cooling streak)"

# Battery level 3 at 55 C must request return even with the case at 35 C, preserving its 60% cap.
new_fixture 350 550
: > "$FIXTURE/thermal-next"
run_cap || fail "battery CPU cap loop exited unsuccessfully"
contains "level 3 (60 % of each policy's top; stricter cap from battery"
contains "battery level 3: a return to One UI is asked"
equals_file "$FIXTURE/data/local/tmp/oneios/control/cpu-cap.level" 3
equals_file "$FIXTURE/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq" 1800000
grep -F "battery limit: cell 55.0 C" "$FIXTURE/data/local/tmp/oneios/session/return.request" >/dev/null ||
    fail "battery level 3 did not record the return reason"
cleanup
echo "thermal-cap test: pass (battery level 3 requests return with a cool case)"

s25_fixture() {
    cat > "$FIXTURE/bin/getprop" <<'GETPROP'
#!/bin/sh
case "$1" in
    ro.product.model) echo SM-S931B ;;
    ro.product.device) echo pa1q ;;
    ro.soc.model) echo SM8750 ;;
esac
GETPROP
    chmod 700 "$FIXTURE/bin/getprop"
    mkdir -p "$stage/config"
}

new_fixture 510 300
s25_fixture
: > "$FIXTURE/thermal-next"
run_cap
contains 'policy=off'
equals_file "$stage/control/cpu-cap.level" 0
equals_file "$FIXTURE/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq" 3000000
cleanup
echo 'thermal-cap test: pass (S25 case cap off by default)'

new_fixture 450 300
s25_fixture
printf 's25-case-cpu-cap=1\n' > "$stage/config/xnuhost.conf"
printf '470 300\n510 300\n' > "$FIXTURE/thermal-next"
run_cap
contains 'policy=s25-lrp'
contains 'level 1 (80 % of each policy'
contains 'level 2 (60 % of each policy'
equals_file "$stage/control/cpu-cap.level" 2
[ ! -e "$stage/session/return.request" ] || fail 'S25 case heat alone requested return'
cleanup
echo 'thermal-cap test: pass (S25 opt-in selects the 80/60% cap)'

new_fixture 510 550
s25_fixture
printf 's25-case-cpu-cap=0\n' > "$stage/config/xnuhost.conf"
: > "$FIXTURE/thermal-next"
run_cap
contains 'policy=off'
contains 'battery level 3: a return to One UI is asked'
equals_file "$FIXTURE/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq" 1800000
cleanup
echo 'thermal-cap test: pass (S25 opt-out still caps battery heat and requests return)'

new_fixture 510 300
s25_fixture
rm "$FIXTURE/sys/class/power_supply/battery/lrp"
mkdir -p "$FIXTURE/sys/class/sec/sec-ap-thermistor"
printf '510\n' > "$FIXTURE/sys/class/sec/sec-ap-thermistor/temperature"
printf 's25-case-cpu-cap=1\n' > "$stage/config/xnuhost.conf"
: > "$FIXTURE/thermal-next"
run_cap
contains 'policy=off'
equals_file "$stage/control/cpu-cap.level" 0
cleanup
echo 'thermal-cap test: pass (S25 opt-in does not act on an unverified fallback sensor)'

# The real switch can only pick DRM when a matching runtime opts in and a card
# exists. A user config or a hosted session must never be switched out from
# under Android's display service.
new_fixture 350 300
mkdir -p "$stage/config" "$FIXTURE/dev/dri"
touch "$FIXTURE/sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq"
cat > "$FIXTURE/bin/xnuhost" <<'HOST_INFO'
#!/bin/sh
cat "$ONEIOS_TEST_ROOT/host-info"
HOST_INFO
chmod 700 "$FIXTURE/bin/xnuhost"
printf 'host-info: device=galaxy-s24-ultra takeover=yes takeover-display=drm (matched)\n' > "$FIXTURE/host-info"
mode_check() {
    ONEIOS_TEST_ROOT="$FIXTURE" ONEIOS_TEST_XNUHOST="$FIXTURE/bin/xnuhost" ONEIOS_SESSION_MODE="$1" \
        "$TEST_SH" "$SWITCH" --mode-check
}
no_drm_default() {
    if printf '%s\n' "$OUTPUT" | grep -q 'Display backend: drm (S24 Ultra Takeover profile)'; then
        fail 'DRM profile selected unexpectedly'
    fi
}
OUTPUT=$(mode_check takeover)
contains 'MODE OK takeover'
no_drm_default
touch "$FIXTURE/dev/dri/card0"
OUTPUT=$(mode_check takeover)
contains 'Display backend: drm (S24 Ultra Takeover profile)'
printf 'display=shm\n' > "$stage/config/xnuhost.conf"
OUTPUT=$(mode_check takeover)
no_drm_default
rm "$stage/config/xnuhost.conf"
OUTPUT=$(mode_check hosted)
contains 'MODE OK hosted'
no_drm_default
printf 'host-info: device=galaxy-s24-ultra takeover=yes (old runtime)\n' > "$FIXTURE/host-info"
OUTPUT=$(mode_check takeover)
no_drm_default
cleanup
echo 'takeover preflight test: pass (DRM profile requires matching runtime and card, respects overrides)'
