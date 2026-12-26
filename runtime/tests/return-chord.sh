#!/bin/sh
# Exercise the real switch-side polling watcher without signalling a phone/process.
set -eu
if [ "$(id -u)" -eq 0 ]; then
    # The real switch script must continue to reject fixture mode as root.
    # Rootful Linux runners may run this fixture with privileges dropped.
    if [ "$(uname -s)" = Linux ] && command -v setpriv >/dev/null 2>&1; then
        exec setpriv --reuid=65534 --regid=65534 --clear-groups --no-new-privs -- sh "$0" "$@"
    fi
    echo "return-chord: run as a non-root user (or install setpriv on Linux)" >&2
    exit 1
fi
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SW="$ROOT/runtime/scripts/oneios_switch.sh"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
S="$T/data/local/tmp/oneios"
mkdir -p "$T/bin" "$T/sys/fs/cgroup" "$S/control/keys" "$S/session"
export ONEIOS_TEST_ROOT="$T"
export TEST_STAGE="$S"
cat > "$T/bin/getevent" <<'SH'
#!/bin/sh
set -eu
[ "$1" = "-pl" ]
n=$(cat "$TEST_STAGE/count")
if [ "$#" -eq 1 ]; then
    case "$SCENARIO" in reenumerated|reused) ;; *) exit 1 ;; esac
    printf 'add device 1: /dev/input/event8\n    KEY (0001): KEY_VOLUMEUP\n'
    printf 'add device 2: /dev/input/event9\n    KEY (0001): KEY_VOLUMEDOWN\n'
    exit 0
fi
case "$2" in
    /dev/input/event2|/dev/input/event4)
        [ "$SCENARIO" != reenumerated ] || exit 1
        if [ "$SCENARIO" = reused ]; then printf '  events:\n    KEY (0001): KEY_POWER\n'; exit 0; fi
        ;;
esac
case "$2" in
    /dev/input/event2|/dev/input/event8) k=KEY_VOLUMEUP ;;
    /dev/input/event4|/dev/input/event9) k=KEY_VOLUMEDOWN ;;
    *) exit 3 ;;
esac
suffix=
case "$SCENARIO" in
    split|stale|failed|reenumerated|reused) suffix='*' ;;
    one-sided) [ "$k" != KEY_VOLUMEUP ] || suffix='*' ;;
    chatter) [ "$n" -eq 4 ] || suffix='*' ;;
    released|broken) ;;
esac
if [ "$SCENARIO" = broken ] && { [ "$n" -lt 4 ] || [ "$n" -gt 5 ]; }; then suffix='*'; fi
if [ "$SCENARIO" = stale ] && [ "$n" = 7 ] && [ "$k" = KEY_VOLUMEDOWN ]; then
    echo replacement > "$TEST_STAGE/control/keys/session"
fi
printf '  events:\n    KEY (0001): %s%s         KEY_POWER\n' "$k" "$suffix"
if [ "$SCENARIO" = failed ] && [ "$k" = KEY_VOLUMEDOWN ]; then exit 1; fi
SH
cat > "$T/bin/sleep" <<'SH'
#!/bin/sh
set -eu
[ "$1" = 0.5 ] || exit 0  # ask_return's wait; state is deliberately never running
n=$(($(cat "$TEST_STAGE/count") + 1))
echo "$n" > "$TEST_STAGE/count"
if [ "$n" -gt 8 ]; then echo complete > "$TEST_STAGE/control/keys/session"; fi
SH
printf '#!/bin/sh\nexit 0\n' > "$T/bin/kill"
chmod 700 "$T/bin/getevent" "$T/bin/sleep" "$T/bin/kill"

run() {
    SCENARIO=$1; export SCENARIO
    echo test > "$S/control/keys/session"
    echo 1 > "$S/count"
    rm -f "$S/session/return.request"
    sh "$SW" --keys-poll test /dev/input/event2 /dev/input/event4
    case $2 in
        yes) grep -q '^keys: Volume Up + Volume Down down for 3 s (polled)' "$S/session/return.request" ;;
        no) [ ! -e "$S/session/return.request" ] ;;
    esac || { echo "return-chord fixture failed: $SCENARIO (expected request=$2)" >&2; exit 1; }
    echo "return-chord: $SCENARIO OK"
}
run released no
run one-sided no
run failed no
run split yes
run chatter yes
run broken no
run stale no
run reenumerated yes
run reused yes
