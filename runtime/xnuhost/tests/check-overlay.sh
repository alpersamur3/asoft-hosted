#!/bin/bash
# make check-overlay: the test kernel in --mode overlay, as an Android app starts it: the default wifi, wifi=user, and with the app's camera.
#   check-overlay.sh BUILD_DIR [RUNNER]     BUILD_DIR = build/android; RUNNER = qemu-aarch64 where there is no arm64 host and no binfmt entry
# xnuhost runs under the name libxnuhost.so, with tests/audio_stub.c beside it as liboneiosaudio.so (the AAudio helper's stand-in) and the
# app's copy of the battery in <session>/power_supply. What it checks is in the log: the bridges the mode has and leaves off, the helper found
# beside the executable and started with its socket as descriptor 3, the brightness and haptic files, the battery from the app's copy, the
# wifi, no line of a bridge that needs root, the test kernel's own verdict, and the helper's end when xnuhost exits.
A=${1:-build/android}
RUN=${2:-}
fail=0
cp "$A/xnuhost" "$A/overlay/libxnuhost.so"

# run NAME ARGS...: one run under $A/overlay/run-NAME; sets O (its folder) and code
run() {
  name=$1; shift
  O=$A/overlay/run-$name
  rm -rf "$O"; mkdir -p "$O/session/power_supply/battery" "$O/data"
  printf '73\n' > "$O/session/power_supply/battery/capacity"; printf 'Discharging\n' > "$O/session/power_supply/battery/status"
  echo "check-overlay: the test kernel in --mode overlay ($name)"
  timeout 40 $RUN "$A/overlay/libxnuhost.so" --mode overlay --image "$A/testimage" --data "$O/data" --session "$O/session" --cpus 3 --ram 256M \
    --display none --no-input --width 64 --height 64 "$@" > "$O/log" 2>&1
  code=$?
  [ $code = 0 ] || { echo "check-overlay[$name]: exit $code"; fail=1; }
}
want() { grep -qF -- "$1" "$O/log" || { echo "check-overlay[$name]: the log has no: $1"; fail=1; }; }
unwanted() { if grep -v 'bridges: mode' "$O/log" | grep -qE "$1"; then echo "check-overlay[$name]: the log mentions: $1"; grep -v 'bridges: mode' "$O/log" | grep -E "$1" | head -3; fail=1; fi; }

common() {
  want 'bridges: mode overlay: on: audio (the AAudio helper), battery level, brightness (published to session/brightness), haptics (published to session/haptic)'
  want 'bridges: mode overlay: off: CPU plan and cpufreq window, Bluetooth HAL, thermal reads, host limits (hostcap), touch boost, wlan0 or a tap, camera, baseband (rild)'
  want 'audio: on: helper '; want '/overlay/liboneiosaudio.so (pid '
  want 'asoft-audio-stub: ready: fd 3, media volume keep, microphone ahead 0 s'
  want "battery: on: $O/session/power_supply"
  want 'brightness: panel on: published to '; want 'haptics: on: requests go to '
  want 'TESTKERNEL: all passed'; want 'asoft-audio-stub: socket closed'
  # the helper must not hold the guest's RAM or the trap memfd (xnuhost makes them CLOEXEC)
  want 'memfds'
  if grep -q 'asoft-audio-stub: inherited memfd' "$O/log"; then echo "check-overlay[$name]: the helper was handed a memfd:"; grep 'asoft-audio-stub: inherited memfd' "$O/log" | head -3; fail=1; fi
  [ "$(cat "$O/session/brightness")" = 16384 ] || { echo "check-overlay[$name]: session/brightness is '$(cat "$O/session/brightness" 2>&1)', not 16384"; fail=1; }
  [ "$(cat "$O/session/haptic")" = "0 0 0" ] || { echo "check-overlay[$name]: session/haptic is '$(cat "$O/session/haptic" 2>&1)'"; fail=1; }
  unwanted 'wlan0 is iOS|br_wlan|touch: [0-9]+ IC|hostcap|cpu: [0-9]+ E'
}

run default
common
want "wifi: off (wifi=off, the overlay mode"

run user --set wifi=user --set wifi-dns=192.0.2.53,198.51.100.1 --set wifi-ssid=CheckNet
common
want 'wifi: user: a made-up access point "CheckNet" (open) and user-mode NAT (libslirp)'
want 'DNS 10.0.2.3 forwarded to 192.0.2.53, 198.51.100.1)'
want 'wifi: user: closed: 0 frames from the guest, 0 to it'
if grep -q 'no libslirp' "$O/log"; then echo "check-overlay[$name]: this engine has no libslirp"; fail=1; fi
[ "$(cat "$O/session/resolv.conf" 2>&1)" = "$(printf 'nameserver 192.0.2.53\nnameserver 198.51.100.1')" ] || { echo "check-overlay[$name]: session/resolv.conf is '$(cat "$O/session/resolv.conf" 2>&1)'"; fail=1; }

# the app has the camera: the device is there, nothing is opened, and the socket goes with the engine
run camera --set camera-socket=1
want "haptics (published to session/haptic), camera (the app's, session/camera.sock)"
want "camera: on: the app's, at $O/session/camera.sock; opened only while iOS uses it"
want 'TESTKERNEL: all passed'
unwanted 'camera: the app is connected'
[ -e "$O/session/camera.sock" ] && { echo "check-overlay[$name]: session/camera.sock is still there"; fail=1; }

if [ $fail = 0 ]; then echo "check-overlay: ok"; else tail -25 "$O/log"; echo "check-overlay: failed"; exit 1; fi
