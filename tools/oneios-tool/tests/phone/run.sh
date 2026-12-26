#!/bin/bash
# oneios-tool phone against a stand-in phone (fake-adb.sh): no phone and no root needed.
#
#   tools/oneios-tool/tests/phone/run.sh        one line per check (ok | FAILED), then `ALL OK` (exit 0) or `FAILED: N`
#
# What it checks: one phone only (none, several, --serial, ANDROID_SERIAL, a phone that is not ready); root is
# asked for first and its absence said; status; `stage runtime|runtime-asis|image` and `sums` against
# scripts/phone/stage.sh on a second, equal stand-in phone (the same output, the same stage afterwards); the
# refusals while a session is open; status's host phone line (crates/oneios-phone/src/host.rs: the S24 Ultra (B, and the W with its US vendor model), S26 Ultra,
# A56, S25 Ultra, an unknown phone, soc0's machine; the stand-in's getprop reads .fake/props); switch (the versionCode is the installed app's) and a refused preflight;
# return (the restore line, no session, a return that hangs); the session's own commands (session-cmds.sh:
# display-restart with --lib and --dex, touch status and wake, backlight status and set, each refused without a
# session, and the return after them); `phone wifi p2p|wonder` (wifi.sh: the stand-in wifictl, the refused arguments, the
# report and its summary, the streamed lines, --save); `phone qrtr` (qrtr.sh: the staged or pushed sensorctl, the verdict, --binary removed after, a closed QRTR); `procs`, the process list with CPU and RAM on a made-up /proc (procs.sh);
# the bridges' hardware backends, samsung and treble (hw-backend.sh); pull-data (the copy is the phone's file, sparse;
# a size that does not match; --ioslog, and `ioslog health` without SOURCE on a stage, as on the phone itself); sparse-write; `phone addon` (the boot addon, its CDHashes in owner-trust.json, --remove). The session check's command is the phone's, byte for byte, and a pid
# that is not an xnuhost's is no session. Every case ends the stand-in session it left (end_case), and at the
# end, a failure or Ctrl-C none is left running (lib.sh's traps).
# With the OneOS fork's checkout at hand (lib.sh's fork_dir: the one `oneios-tool app dir` finds from this checkout:
# ONEOS_DIR, app/ here, app/ of the main checkout, OneOS beside it), begin, receive, finish
# and status are the fork's own root script under its test root; without it those checks are skipped, with a line.
# With it, usb.sh also runs the fork's switch and return scripts' USB steps (the record, the session's USB watcher
# across unplug and replug, the return's restore) against a stand-in gadget: oneos/interface.md, "USB and adb".
# Env: TOOL (the binary), KEEP=1 (keep the scratch folder out/rustport-phone), FAKE_PROC=host|stand-in (the
# /proc the stand-in's commands read: the host's, or the stand-in's own as on macOS; default: the host's where it
# has one). tests/phone/modes.sh runs this suite, tests/app and tests/cycle in both.
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
TOOL=${TOOL:-$ROOT/tools/oneios-tool/target/release/oneios-tool}
W=${WORK:-$ROOT/out/rustport-phone}
[ -x "$TOOL" ] || { echo "run.sh: no $TOOL (cargo build --release --manifest-path tools/oneios-tool/Cargo.toml)" >&2; exit 2; }
. "$HERE/lib.sh"
rm -rf "$W"; mkdir -p "$W/bin"
ln -s "$HERE/fake-adb.sh" "$W/bin/adb"       # for scripts/phone/stage.sh, which calls `adb`
export ADB=$HERE/fake-adb.sh FAKE_ADB_LOG=$W/adb.log FAKE_ROOT_LOG=$W/root.log
[ -n "${FAKE_PROC:-}" ] || { [ -r /proc/self/cmdline ] && FAKE_PROC=host || FAKE_PROC=stand-in; }
export FAKE_PROC; echo "(the stand-in's /proc: $FAKE_PROC)"
unset ANDROID_SERIAL FAKE_NO_ROOT FAKE_DEVICES
FORK=$(fork_dir)
if [ -n "$FORK" ]; then export FAKE_FORK_ROOT_SH=$FORK/app-android/app/src/full/assets/root/oneios_root.sh; echo "(the fork's root script: $FAKE_FORK_ROOT_SH)"
else echo "(no OneOS checkout: the checks that run the fork's root script are skipped)"; fi
phone() { "$TOOL" phone "$@"; }
P=$W/phone; export FAKE_PHONE=$P
make_phone "$P"

# ---- one phone only
check "no phone: refused" 1 "no phone on adb" env FAKE_DEVICES= "$TOOL" phone sums
two=$'AAA111\tdevice\nBBB222\tdevice'
check "two phones: refused, both named" 1 "2 phones are on adb \(AAA111 device, BBB222 device\)" env FAKE_DEVICES="$two" "$TOOL" phone sums
check "two phones, --serial" 0 "kernel.kc" env FAKE_DEVICES="$two" "$TOOL" phone --serial BBB222 sums
check "two phones, ANDROID_SERIAL" 0 "kernel.kc" env FAKE_DEVICES="$two" ANDROID_SERIAL=AAA111 "$TOOL" phone sums
check "--serial of a phone that is not attached" 1 "CCC333 is not on adb" env FAKE_DEVICES="$two" "$TOOL" phone -s CCC333 sums
check "a phone that is not ready" 1 '"unauthorized"' env FAKE_DEVICES=$'AAA111\tunauthorized' "$TOOL" phone sums

# ---- root first
for c in "status" "sums" "switch" "return" "stage image $W" "pull-data $W/x.img"; do
  check "no root: $c says so" 1 "no root on the phone FAKE0001.*does not survive a restart.*Nothing was changed" env FAKE_NO_ROOT=1 "$TOOL" phone $c
done
[ ! -e "$W/x.img" ] && [ ! -e "$W/x.img.part" ] && ok "no root: pull-data wrote no file" || bad "no root: pull-data wrote a file"

# ---- status
if [ -n "$FORK" ]; then
  check "status" 0 "@@RESULT stage present" phone status
  out=$(phone status 2>&1)
  for want in "phone: FAKE0001" "root: yes" "app: com.fahadali.oneos 0.4.86 \(versionCode 115\)" "session: none" "@@RESULT runtime 0.1.6 1 bin/xnuhost 1 0" "@@OK status"; do
    printf '%s\n' "$out" | grep -Eq "^$want" && ok "status: $want" || bad "status: $want" "$(printf '%s' "$out" | tr '\n' '|')"
  done
else echo "skipped status (no fork root script)"; fi
# the host phone (crates/oneios-phone/src/host.rs, runtime/bridges/hw/host_device.rs's table): the line xnuhost's start
# would log, from getprop and soc0 (with or without the fork's root script: the line comes before it)
hs() { sh -c "'$TOOL' phone status 2>&1; true"; }
check "status: host S24 Ultra (the default stand-in)" 0 "^host: galaxy-s24-ultra \(Galaxy S24 Ultra \(SM-S928, SM8650\)\), matched by ro.product.model=SM-S928B; defaults: pen=auto, encoder=auto, session-mode=takeover, display-ack=send, gpu-level=hold, gpu-anim-hold-ms=1200, cpu-ui-hold-ms=250, sensors-hz=20, ram-session-reserve=2048M, thermal-cap-uclamp-max=640, thermal-cap-dwell-ms=30000, boot-args-add=.*ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1$" hs
printf '[ro.product.model]: [SM-S928W]\n[ro.product.vendor.model]: [SM-S928U]\n[ro.bootloader]: [S928USQU6EZIF]\n[ro.product.device]: [e3q]\n[ro.board.platform]: [pineapple]\n[ro.soc.model]: [SM8650]\n' > "$P/.fake/props"
check "status: host S24 Ultra SM-S928W (Canada, the US vendor model)" 0 "^host: galaxy-s24-ultra \(Galaxy S24 Ultra \(SM-S928, SM8650\)\), matched by ro.product.model=SM-S928W; defaults: pen=auto, encoder=auto, session-mode=takeover, display-ack=send, gpu-level=hold, gpu-anim-hold-ms=1200, cpu-ui-hold-ms=250, sensors-hz=20, ram-session-reserve=2048M, thermal-cap-uclamp-max=640, thermal-cap-dwell-ms=30000, boot-args-add=.*ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1$" hs
printf '[ro.product.model]: [SM-S948B]\n[ro.soc.model]: [SM8850]\n' > "$P/.fake/props"
check "status: host S26 Ultra" 0 "^host: galaxy-s26-ultra .*matched by ro.product.model=SM-S948B; defaults: encoder=auto, session-mode=takeover, display-ack=send, gpu-level=deadline, s26-gpu-refresh-budget=1, s26-gpu-blob-prep=1, gpu-anim-hold-ms=1200, cpu-ui-hold-ms=250, sensors-hz=20, ram-session-reserve=2048M, thermal-cap-uclamp-max=448, thermal-cap-dwell-ms=120000, hz=60, clocks-top=oneui, boot-args-add=.*ONEIOS_BRIGHT_MAX=2300, ONEIOS_AUDIO_PROBE_PREFILL=1, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1$" hs
printf '[ro.product.model]: [SM-A566E]\n[ro.product.device]: [a56x]\n[ro.soc.model]: [s5e8855]\n' > "$P/.fake/props"
check "status: host A56" 0 "^host: galaxy-a56 .*matched by ro.product.model=SM-A566E; defaults: gpu=auto, panel-fallback=1080x2340@120, width=720, height=1560, scale=2, hz=60, return-graceful-ms=4000, astc=0, hw-backend-haptics=treble, hw-backend-fallback=1$" hs
printf '[ro.product.model]: [SM-A556B]\n[ro.product.device]: [a55x]\n[ro.soc.model]: [s5e8845]\n' > "$P/.fake/props"
check "status: host A55" 0 "^host: galaxy-a55 .*matched by ro.product.model=SM-A556B; defaults: gpu=2d, panel-fallback=1080x2340@120, width=720, height=1560, scale=2, hz=60, return-graceful-ms=4000, astc=0, ios16-serial=ONEIOS16A55, ram-heap=1$" hs
printf '[ro.product.model]: [SM-S938B]\n' > "$P/.fake/props"
check "status: host S25 Ultra" 0 "^host: galaxy-s25-ultra .*defaults: panel-fallback=1440x3120@120, width=1179, height=2556, scale=3, artwork-subtype=2556, corner-radius=19, hz=60, boot-args-add=oneios-hid-buttons-builtin=1 oneios-button-haptics=1 oneios-malloc-reclaim=backboardd,SpringBoard.*pen=auto, encoder=auto, session-mode=takeover, display-ack=send, gpu-level=deadline, cpu-ui-hold-ms=250, sensors-hz=20, ram-session-reserve=2048M, thermal-cap-uclamp-max=320, thermal-cap-dwell-ms=120000, clocks-top=oneui, ONEIOS_THERMAL_SOC_TRIPS=1, ONEIOS_THERMAL_SOC_SAMPLES=3, ONEIOS_THERMAL_SKIN=39,42,44,46,47, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1, ONEIOS_CPU_ALL_P=1$" hs
printf '[ro.product.model]: [Pixel 11 Pro]\n[ro.soc.model]: [Tensor G5]\n' > "$P/.fake/props"
check "status: host unknown" 0 "^host: unknown phone \(ro.product.model=Pixel 11 Pro ro.product.device=\(none\) .*ro.soc.model=Tensor G5 .*\): xnuhost keeps today's defaults" hs
: > "$P/.fake/props"; mkdir -p "$P/sys/devices/soc0"; echo SM8750 > "$P/sys/devices/soc0/machine"
check "status: host by soc0's machine (no properties)" 0 "^host: galaxy-s25-ultra .*matched by soc0.machine=SM8750 \(the SoC's entry\)" hs
rm -rf "$P/.fake/props" "$P/sys/devices/soc0"
mv "$P/.fake/package.txt" "$P/.fake/package.off"
check "status without the app" 0 "is not installed" sh -c "'$TOOL' phone status 2>&1; true"
check "switch without the app: refused, no session" 1 "not installed" phone switch
mv "$P/.fake/package.off" "$P/.fake/package.txt"

# ---- stage and sums against scripts/phone/stage.sh on an equal phone
P2=$W/phone-sh
cp -a "$P" "$P2"
stage_sh() { (export FAKE_PHONE=$P2 PATH="$W/bin:$PATH"; sh "$ROOT/scripts/phone/stage.sh" "$@"); }
same() { # NAME: the two outputs and the two stages
  local name=$1
  sed -i 's/^staged=[0-9]*/staged=TIME/' "$W/rs.out" "$W/sh.out"   # runtime.conf's time of staging
  # the set's check after `stage image` is this tool's own (stage.sh has none)
  sed -i -E '/^(image: manifest.json and the|warning: the staged image set|  [^ ]+: manifest.json lists|make a manifest for the files)/d' "$W/rs.out"
  if ! cmp -s "$W/rs.out" "$W/sh.out"; then bad "$name: output as stage.sh's" "$(diff "$W/sh.out" "$W/rs.out" | head -n 4 | tr '\n' '|')"; return; fi
  # the ids lines hold inode numbers and times, which differ between two folders: compare the paths they list
  local d; d=$(diff -r -x '*.ids' -I '^staged=' "$P/data/local/tmp/oneios" "$P2/data/local/tmp/oneios" 2>&1 | head -n 5)
  [ -z "$d" ] || { bad "$name: the stage as stage.sh leaves it" "$(printf '%s' "$d" | tr '\n' '|')"; return; }
  local l
  for l in image.ids runtime.ids; do
    [ "$(cut -d' ' -f2 "$P/data/local/tmp/oneios/$l" 2>/dev/null)" = "$(cut -d' ' -f2 "$P2/data/local/tmp/oneios/$l" 2>/dev/null)" ] || { bad "$name: $l names"; return; }
  done
  ok "$name: output and stage as stage.sh's ($(wc -l < "$W/rs.out") lines)"
}
phone sums > "$W/rs.out" 2>&1; stage_sh sums > "$W/sh.out" 2>&1; same "sums"
grep -q "  image/kernel.kc$" "$W/rs.out" && grep -q " data.seed$" "$W/rs.out" && grep -q "^version=0.1.6" "$W/rs.out" && ok "sums: kernel.kc, data.seed's line, runtime.conf" || bad "sums content"
# image: two files of the set at their paths
I=$W/newimage; mkdir -p "$I/overlay/userland"
echo "a newer kernel collection" > "$I/kernel.kc"; echo "boot-args=newer" > "$I/overlay/userland/xnuhost.conf"
phone stage image "$I" > "$W/rs.out" 2>&1; rs=$?; stage_sh image "$I" > "$W/sh.out" 2>&1; sh_=$?
[ $rs = 0 ] && [ $sh_ = 0 ] && same "stage image" || bad "stage image" "status $rs and $sh_: $(tail -n 2 "$W/rs.out" | tr '\n' '|')"
S=$P/data/local/tmp/oneios
cmp -s "$I/kernel.kc" "$S/image/kernel.kc" && grep -q "^$(sha256sum < "$I/kernel.kc" | cut -d' ' -f1)  kernel.kc$" "$S/image.sha256" \
  && grep -q "^$(stat -c '%d:%i:%s:%Y' "$S/image/kernel.kc") kernel.kc$" "$S/image.ids" && [ "$(wc -l < "$S/image.sha256")" = 5 ] \
  && ok "stage image: the file, its image.sha256 line and its image.ids line" || bad "stage image: the lists"
[ ! -e "$P/data/local/tmp/oneios-stage-tmp" ] && ok "stage image: the pushed copy is gone" || bad "stage image: the pushed copy stayed"
mkdir -p "$W/notstaged"; echo x > "$W/notstaged/other.bin"
phone stage image "$W/notstaged" > "$W/rs.out" 2>&1; rs=$?; stage_sh image "$W/notstaged" > "$W/sh.out" 2>&1; sh_=$?
[ $rs != 0 ] && [ $sh_ != 0 ] && grep -q "not staged: image/other.bin" "$W/rs.out" && grep -q "not staged: image/other.bin" "$W/sh.out" && ok "stage image: a file that is not in the stage is refused by both" || bad "stage image of a file that is not staged" "$rs $sh_"
rm -rf "$P/data/local/tmp/oneios-stage-tmp" "$P2/data/local/tmp/oneios-stage-tmp"
mkdir -p "$W/badname"; echo x > "$W/badname/a b"
check "stage image: a name with a space never reaches root's shell" 1 "characters this tool does not put into a root shell" phone stage image "$W/badname"
# runtime: an unpacked package
R=$W/runtime-pkg; mkdir -p "$R/bin"
echo "xnuhost 0.1.7" > "$R/bin/xnuhost"; echo "a helper" > "$R/bin/stub"; echo "notes" > "$R/NOTES"
echo '{}' > "$R/runtime.json"
"$TOOL" json set "$R/runtime.json" . "{\"format\":1,\"name\":\"oneios-runtime\",\"version\":\"0.1.7-dev\",\"arch\":\"arm64\",\"session_abi\":1,\"image_formats\":[1,2],\"xnuhost\":\"bin/xnuhost\",\"files\":[$(file_entries "$R" bin/xnuhost bin/stub NOTES)]}"
if [ -n "$FORK" ]; then
  phone stage runtime "$R" > "$W/rs.out" 2>&1; rs=$?; stage_sh runtime "$R" > "$W/sh.out" 2>&1; sh_=$?
  [ $rs = 0 ] && [ $sh_ = 0 ] && same "stage runtime" || bad "stage runtime" "status $rs and $sh_: $(tail -n 2 "$W/rs.out" | tr '\n' '|')"
  grep -q "^version=0.1.7-dev" "$S/runtime.conf" && grep -q "^image_formats=1,2" "$S/runtime.conf" && cmp -s "$R/bin/xnuhost" "$S/runtime/bin/xnuhost" \
    && [ "$(stat -c %a "$S/runtime/bin/xnuhost")" = 755 ] && ok "stage runtime: runtime.conf, the files and their modes (the fork's begin/receive/finish)" || bad "stage runtime: the result" "$(cat "$S/runtime.conf" | tr '\n' '|')"
  # runtime-asis: a file replaced by hand no longer has runtime.json's hash
  echo "xnuhost replaced by hand" > "$R/bin/xnuhost"
  check "stage runtime: a file that is not runtime.json's is refused by the fork's script" 1 "@@REFUSED|@@FAILED" phone stage runtime "$R"
  phone stage runtime-asis "$R" > "$W/rs.out" 2>&1; rs=$?; stage_sh runtime-asis "$R" > "$W/sh.out" 2>&1; sh_=$?
  [ $rs = 0 ] && [ $sh_ = 0 ] && same "stage runtime-asis" || bad "stage runtime-asis" "status $rs and $sh_: $(tail -n 2 "$W/rs.out" | tr '\n' '|')"
  cmp -s "$R/bin/xnuhost" "$S/runtime/bin/xnuhost" && ok "stage runtime-asis: the replaced file is staged" || bad "stage runtime-asis: the file"
else echo "skipped stage runtime, runtime-asis (no fork root script)"; fi
check "stage runtime: a folder without runtime.json" 1 "no runtime.json" phone stage runtime "$I"

# ---- the set's manifest: a staged kernel whose manifest still lists the old one
check "stage image: says the manifest no longer lists the staged files" 0 "warning: the staged image set's manifest.json does not list" sh -c "'$TOOL' phone stage image '$I' 2>&1"
check "image-check: names each file the manifest does not list" 1 "kernel.kc: manifest.json lists [0-9a-f]{16}, the staged file is [0-9a-f]{16}" phone image-check
check "switch: refused before One UI is touched when xnuhost would refuse the set" 1 "does not list the staged files" phone switch
[ -z "$(session_pid "$P")" ] && ok "switch refused by the set's check: no session" || bad "switch refused by the set's check: a session started"
check "manifest DIR: the phone's, with DIR's entries" 0 "\"sha256\": \"$(sha256sum < "$I/kernel.kc" | cut -d' ' -f1)\"" phone manifest "$I"
check "manifest DIR: a file that is not in the set is refused" 1 "other.bin is not a file of the phone's image set" phone manifest "$W/notstaged"
phone manifest "$I" --out "$W/manifest.json" > /dev/null 2>&1
[ "$("$TOOL" json lines "$W/manifest.json" files path | paste -sd' ')" = "data.seed kernel.kc kernel.kc.hashes overlay/userland/xnuhost.conf" ] \
  && [ "$("$TOOL" json get "$W/manifest.json" build)" = 24A446 ] && ok "manifest --out: every entry and key kept, in order" || bad "manifest --out: the file"
check "manifest DIR --stage: the files and their manifest, then the check" 0 "image: manifest.json and the 3 files it lists agree" phone manifest "$I" --stage
check "image-check: the set agrees again" 0 "image: manifest.json and the 3 files it lists agree" phone image-check
# Editing overlay/userland/xnuhost.conf alone never breaks image-check even on a legacy manifest that lists it.
IC=$W/onlyconf; mkdir -p "$IC/overlay/userland"; echo "pen=off" > "$IC/overlay/userland/xnuhost.conf"
check "stage image of xnuhost.conf alone: image-check still agrees" 0 "image: manifest.json and the 3 files it lists agree" sh -c "'$TOOL' phone stage image '$IC' 2>&1"
check "image-check after xnuhost.conf edit: still agrees" 0 "image: manifest.json and the 3 files it lists agree" phone image-check
# Separate mutable user config at STAGE/config/xnuhost.conf via `phone conf`: never touches manifest.json or image/.
check "phone conf set: writes STAGE/config/xnuhost.conf" 0 "staged [0-9a-f]{64}  config/xnuhost.conf" phone conf set pen=off encoder=auto
check "phone conf show: shows the separate config" 0 "pen=off" phone conf show
check "phone conf unset: removes one key" 0 "staged [0-9a-f]{64}  config/xnuhost.conf" phone conf unset pen
check "phone conf clear: removes STAGE/config/xnuhost.conf" 0 "removed config/xnuhost.conf" phone conf clear
check "image-check after phone conf: still agrees" 0 "image: manifest.json and the 3 files it lists agree" phone image-check

# Both system app requests share one boot argument. The live upgrade had only 19 bytes free.
PS=$W/phone-system-apps; cp -a "$P" "$PS"; SS=$PS/data/local/tmp/oneios
psa() { FAKE_PHONE=$PS "$TOOL" phone "$@"; }
check "system-apps: requires a staged OS image" 1 "no os.img entry" psa system-apps prepare-upgrade
printf 'stand-in OS\n' > "$SS/image/os.img"
(cd "$SS/image" && sha256sum os.img >> ../image.sha256)
"$TOOL" json set "$SS/image/manifest.json" . "{\"format\":1,\"build\":\"24B156\",\"files\":[$(file_entries "$SS/image" data.seed kernel.kc kernel.kc.hashes os.img)]}"
# Keep a pre-existing cache policy and fill the rest of the 492-byte argument line.
printf 'pen=off\nboot-args-add=oneios-ls-keep=1 test=%0470d\n' 0 > "$W/system-apps.conf"
check "system-apps: accept the current session config" 0 "staged" psa conf push "$W/system-apps.conf"
check "system-apps: queue upgrade preparation" 0 "Upgrade preparation queued for OS [0-9a-f]{12}" psa system-apps prepare-upgrade
check "system-apps: upgrade fits the available space" 0 "oneios-app-stage=1" psa conf show
check "system-apps: queue registration rebuild" 0 "Registration rebuild queued for OS [0-9a-f]{12}" psa system-apps restore
check "system-apps: restore replaced the upgrade request" 0 "oneios-app-stage=2" psa conf show
check "system-apps: clear its request" 0 "staged" psa system-apps clear
cmp -s "$W/system-apps.conf" "$SS/config/xnuhost.conf" && ok "system-apps: preserves other settings" || bad "system-apps: changed other settings"
check "system-apps: clear is repeatable" 0 "No system app request is set" psa system-apps clear

# ---- phone addon (hosted 0090): a boot addon beside the set, its CDHashes in owner-trust.json; on a copy of the phone
# whose set lists an owner-trust.json, as a real set does
PA=$W/phone-addon; cp -a "$P" "$PA"; SA=$PA/data/local/tmp/oneios
echo '{"cdhashes": ["0000000000000000000000000000000000000001"], "files": [], "schema": 1}' > "$SA/image/overlay/userland/owner-trust.json"
"$TOOL" json set "$SA/image/manifest.json" . "{\"format\":1,\"build\":\"24A446\",\"files\":[$(file_entries "$SA/image" data.seed kernel.kc kernel.kc.hashes overlay/userland/owner-trust.json overlay/userland/xnuhost.conf)]}"
(cd "$SA/image" && : > ../image.sha256 && : > ../image.ids && for f in kernel.kc kernel.kc.hashes manifest.json data.seed overlay/userland/owner-trust.json overlay/userland/xnuhost.conf; do
  sha256sum "$f" >> ../image.sha256; echo "$(stat -c '%d:%i:%s:%Y' "$f") $f" >> ../image.ids; done)
cam=$W/camera-out; mkdir -p "$cam"; echo "a capture plug-in (stand-in)" > "$cam/H9ISP.mediacapture"
"$TOOL" ios addon "$W/cam.gpuaddon" --camera "$cam" > /dev/null
echo "3927e183aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa camera/MediaCapture/H9ISP.mediacapture" > "$W/cam.gpuaddon.cdhashes"
pa() { FAKE_PHONE=$PA "$TOOL" phone "$@"; }
check "addon: staged with the new CDHash, the set agrees" 0 "image: manifest.json and the 4 files it lists agree" sh -c "FAKE_PHONE='$PA' '$TOOL' phone addon '$W/cam.gpuaddon' 2>&1"
cmp -s "$W/cam.gpuaddon" "$SA/image/kernel.kc.gpuaddon" && grep -q "  kernel.kc.gpuaddon$" "$SA/image.sha256" && grep -q " kernel.kc.gpuaddon$" "$SA/image.ids" \
  && ok "addon: image/kernel.kc.gpuaddon and its two list lines" || bad "addon: the sidecar" "$(tail -n 3 "$SA/image.sha256" | tr '\n' '|')"
OT=$SA/image/overlay/userland/owner-trust.json
[ "$("$TOOL" json len "$OT" cdhashes)" = 2 ] && [ "$("$TOOL" json get "$OT" cdhashes.0)" = 0000000000000000000000000000000000000001 ] \
  && [ "$("$TOOL" json get "$OT" cdhashes.1)" = 3927e183aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa ] \
  && [ "$("$TOOL" json get "$SA/image/overlay/userland/owner-trust.json" schema)" = 1 ] && ok "addon: owner-trust.json has the old and the new CDHash, its other keys kept" || bad "addon: owner-trust.json"
check "addon: again, nothing new" 0 "1 CDHashes of the addon, 0 new" pa addon "$W/cam.gpuaddon"
[ "$(grep -c "  kernel.kc.gpuaddon$" "$SA/image.sha256")" = 1 ] && ok "addon: staged twice, one list line" || bad "addon: staged twice"
check "addon: a file that is not an addon is refused" 1 "not a boot addon" pa addon "$cam/H9ISP.mediacapture"
check "addon --remove: gone, the set agrees" 0 "image: manifest.json and the 4 files it lists agree" pa addon --remove
[ ! -e "$SA/image/kernel.kc.gpuaddon" ] && ! grep -q "kernel.kc.gpuaddon" "$SA/image.sha256" "$SA/image.ids" && ok "addon --remove: the file and its lines" || bad "addon --remove"
check "addon: a set without owner-trust.json is refused" 1 "lists no overlay/userland/owner-trust.json" phone addon "$W/cam.gpuaddon"

# ---- the app's one process on this stage (tests/phone/serve.sh): its local forms against the adb forms
. "$HERE/serve.sh"; serve_checks_closed

# ---- switch, the refusals in a session, return
echo $$ > "$S/session/xnuhost.pid"   # a pid used again: a live process that is not an xnuhost
check "a pid that is not an xnuhost's is no session" 0 "kernel.kc" phone sums
rm -f "$S/session/xnuhost.pid"
echo "the phone is too warm (stand-in)" > "$P/.fake/preflight-refuses"
check "switch: a refused preflight is the answer" 1 "did not start: @@REFUSED the phone is too warm" phone switch
rm "$P/.fake/preflight-refuses"
[ -z "$(session_pid "$P")" ] && ok "switch refused: no session" || bad "switch refused: a session started"
sed -i 's/versionCode=115/versionCode=116/' "$P/.fake/package.txt"
check "switch" 0 "switch started \(versionCode 116\)" phone switch
grep -q "versionCode 116 ===$" "$S/switch.log" && ok "switch: the versionCode is the installed app's (116, not a fixed 115)" || bad "switch: versionCode" "$(tail -n 1 "$S/switch.log")"
wait_for 5 has_session "$P" && ok "switch: a session is open" || bad "switch: no session"
check "status in a session" 0 "session: open" sh -c "'$TOOL' phone status 2>&1; true"
serve_checks_open
for c in "switch" "sums" "stage image $I" "stage runtime $R" "pull-data $W/x.img"; do
  check "in a session: $c is refused" 1 "a session is open: return to One UI first" phone $c
done
check "switch --version-code" 1 "a session is open" phone switch --version-code 7
# the session check is the phone's command on every host: the stand-in maps /proc, the tool does not
read -r want <<'CMD'
p=$(cat /data/local/tmp/oneios/session/xnuhost.pid 2>/dev/null); [ -n "$p" ] && cat /proc/$p/cmdline 2>/dev/null | tr '\0' ' ' | grep -q xnuhost && echo open || echo closed
CMD
grep -Fxq -- "$want" "$W/root.log" && ! grep -F 'xnuhost.pid' "$W/root.log" | grep -Fxqv -- "$want" \
  && ok "the session check sent is the phone's command, unchanged ($FAKE_PROC /proc)" || bad "the session check sent" "$(grep -F xnuhost.pid "$W/root.log" | sort -u | head -n 2 | tr '\n' '|')"
wait_for 10 test -e "$S/session/ready"
check "return: waits for One UI's restore line" 0 "One UI restored in place \(Enforcing\)\. \([0-9]+ s\)" phone return --note "run.sh: done; rm -rf /"
grep -q "asked: run.sh: done rm -rf  ===" "$S/return.log" && ok "return: the note is in return.request, without shell characters" || bad "return: the note" "$(grep asked "$S/return.log")"
check "return: the outcome" 0 "return.outcome: inplace [0-9]+ fake-boot-id" phone return
check "return with no session" 0 "no session is open" phone return
[ -z "$(session_pid "$P")" ] && ok "after the return: no session" || bad "after the return: a session"
touch "$P/.fake/no-return"
phone switch --version-code 115 > /dev/null 2>&1; wait_for 5 has_session "$P"
check "return: a return that hangs ends at --timeout, with the log's tail" 1 "no restore line after [0-9]+ s" phone return --timeout 3
rm "$P/.fake/no-return"; wait_for 10 no_session "$P" || end_session "$P"
end_case

# ---- the session's own commands: display-restart, touch, backlight (tests/phone/session-cmds.sh, a phone of its own)
. "$HERE/session-cmds.sh"; session_cmd_checks

# ---- phone wifi p2p and wonder: the staged runtime's wifictl on a stand-in phone of its own (tests/phone/wifi.sh)
. "$HERE/wifi.sh"; wifi_checks
# ---- phone qrtr: the staged or pushed sensorctl on a stand-in phone of its own (tests/phone/qrtr.sh)
. "$HERE/qrtr.sh"; qrtr_checks
# ---- the process list with CPU and RAM, read only (tests/phone/procs.sh, a phone of its own with a made-up /proc)
. "$HERE/procs.sh"; procs_checks

# ---- the bridges' two hardware backends (hw-backend=samsung|treble) on stand-in phones of their own (tests/phone/hw-backend.sh)
. "$HERE/hw-backend.sh"; hw_backend_checks

# ---- pull-data and sparse-write
check "pull-data" 0 "$W/data.img: 50331648 bytes, [0-9]+ of them written" phone pull-data "$W/data.img"
cmp -s "$W/data.img" "$S/data/data.img" && ok "pull-data: the copy is the phone's data.img" || bad "pull-data: the copy differs"
blocks=$(stat -c %b "$W/data.img"); [ $((blocks * 512)) -lt $((2 << 20)) ] && ok "pull-data: zero runs are holes ($((blocks * 512)) bytes on disk of 50331648)" || bad "pull-data: not sparse" "$blocks blocks"
[ ! -e "$W/data.img.part" ] && ok "pull-data: no .part left" || bad "pull-data: .part left"
grep -q "busybox dd if=/data/local/tmp/oneios/data/data.img bs=1M skip=0 count=48 2>/dev/null | /data/adb/ksu/bin/busybox gzip -1 -c" "$W/adb.log" && ok "pull-data: a range of the one named file through gzip -1 on the phone (tests/phone/pull-resume.sh has the chunks, the retries and the resume)" || bad "pull-data: the command"
# a stream of fewer bytes than its range: the stand-in gzip packs only the first of them
printf '#!/bin/sh\n[ "$1" = gzip ] && { head -c 1000000 | gzip -1 -c; exit 0; }\nexec "$@"\n' > "$P/data/adb/ksu/bin/busybox"
check "pull-data: fewer bytes than the range" 1 "the stream gave 1000000 bytes, the range has 50331648" phone pull-data "$W/short.img" --retries 0
[ ! -e "$W/short.img" ] && [ -e "$W/short.img.part" ] && ok "pull-data: the short copy stays as .part" || bad "pull-data: the short copy's name"
printf '#!/bin/sh\nexec "$@"\n' > "$P/data/adb/ksu/bin/busybox"
# ---- ioslog health: after pull-data --ioslog, and on the phone itself (no SOURCE: the stage's own data.img).
# The stand-in's data.img is no APFS store; the log that is counted is tests/ioslog/health.txt, written by hand.
HT=$HERE/../ioslog/health.txt; mkdir -p "$W/pd"
check "pull-data --ioslog: a copy that is no APFS store ends at ioslog boots" 1 "ioslog boots ended with status 1" phone pull-data "$W/pd/data.img" --ioslog
cmp -s "$W/pd/data.img" "$S/data/data.img" && [ ! -e "$W/pd/ioslog-health.txt" ] && ok "pull-data --ioslog: the copy is kept, and no ioslog-health.txt of a store that could not be read" || bad "pull-data --ioslog: what is left" "$(ls "$W/pd" | tr '\n' ' ')"
check "ioslog health without SOURCE: the stage's own data.img is the one read" 1 "^ioslog: .*$S/data/data.img" "$TOOL" ioslog health --stage "$S"
check "ioslog health without SOURCE, on a stage without a store" 1 "no SOURCE, and no staged Data store at $W/none/data/data.img" "$TOOL" ioslog health --stage "$W/none"
mkdir -p "$W/stage2/data" "$W/stage2/session"; cp "$HT" "$W/stage2/data/data.img"
out=$("$TOOL" ioslog health --stage "$W/stage2" 2> "$W/health.err"); st=$?
[ $st = 0 ] && [ "$(printf '%s\n' "$out" | wc -l)" = 10 ] && printf '%s\n' "$out" | head -n 1 | grep -q "^$W/stage2/data/data.img: .*, 42 entries, from 2026-11-15 09:00:00.000000Z to 2026-11-15 09:10:00.000000Z (600 s)$" \
  && ok "ioslog health without SOURCE: the head and one line per kind (9 kinds)" || bad "ioslog health without SOURCE" "status $st: $(printf '%s' "$out" | head -n 2 | tr '\n' '|') $(head -n 2 "$W/health.err")"
miss=""; for want in "^hangs +8  109\.7 s in all, longest 61\.27 s \(Preferences\), 5 over 1 s; Preferences 4 \(64\.9 s, longest 61\.27 s, 2 over 1 s\), SpringBoard 2 \(40\.1 s, longest 39\.34 s, 1 over 1 s\), MobileSafari 2 " \
  "^watchdog +5  chronod 3, SpringBoard 1, backboardd 1; named: com\.example\.clock\.widget 2, com\.example\.weather\.widget 2$" "^xpc-timeouts +4  SpringBoard 3, Preferences 1; services: com\.example\.photos\.service 2, com\.example\.settings\.service 1$" \
  "^jetsam +4  MobileSafari 2, Preferences 1, nfcd 1$" "^crashes +3  chronod 2, Preferences 1$" "^stuck-idle +3  profiled 2, coreauthd 1$" "^encode-fail +3  chronod 2, SpringBoard 1; errors: kCMBaseObjectError_UnsupportedOperation \[-12782\] 2, -16993 1$" \
  "^audio +6  started 0, webcam 1, failed at 1, failed 1, status 1, not ready 2; audiomxd 6; failures: RoutingSettings_N71\.cpp:1196 1, "; do
  printf '%s\n' "$out" | grep -Eq "$want" || miss="$miss /$want/"; done
[ -z "$miss" ] && ok "ioslog health: the counts of the hand-written log, per kind and process" || bad "ioslog health: the counts" "missing:$miss"
[ ! -s "$W/health.err" ] && ok "ioslog health: no session, nothing on stderr" || bad "ioslog health: stderr without a session" "$(head -n 2 "$W/health.err")"
"$TOOL" ioslog health --stage "$W/stage2" --top 1 -o "$W/stage2/health.txt" > "$W/health.out" 2> "$W/health.err"; st=$?
[ $st = 0 ] && grep -q "^hangs .*; Preferences 4 (64.9 s, longest 61.27 s, 2 over 1 s), and 2 more with 4$" "$W/health.out" && grep -q "^    texts: exit status 1 (SpringBoard 1), extension 3 (chronod 3), fired 1 (backboardd 1)$" "$W/stage2/health.txt" \
  && ! grep -q "^    " "$W/health.out" && grep -q "^    by process: profiled 2, coreauthd 1$" "$W/stage2/health.txt" && grep -q "the report with its details is in $W/stage2/health.txt" "$W/health.err" \
  && ok "ioslog health --top 1 -o FILE: the lines on stdout, the details (texts, every process, examples) in the file" || bad "ioslog health --top -o" "status $st: $(head -n 3 "$W/health.out" | tr '\n' '|')"
if [ -r /proc/self/cmdline ]; then
  (exec -a xnuhost-stand-in sleep 60) & hp=$!; echo $hp > "$W/stage2/session/xnuhost.pid"; sleep 0.2
  "$TOOL" ioslog health --stage "$W/stage2" > "$W/health.out" 2> "$W/health.err"; st=$?; kill $hp 2>/dev/null; wait $hp 2>/dev/null
  [ $st = 0 ] && grep -q "^ioslog: a session is open (xnuhost, pid $hp): the store is being written" "$W/health.err" && grep -q "^hangs  *8 " "$W/health.out" \
    && ok "ioslog health beside a session: it reads, and says on stderr that the store is being written" || bad "ioslog health beside a session" "status $st: $(head -n 2 "$W/health.err")"
  "$TOOL" ioslog health --stage "$W/stage2" > /dev/null 2> "$W/health.err"
  [ ! -s "$W/health.err" ] && ok "ioslog health: a pid file of a process that is gone is no session" || bad "ioslog health: a stale pid file" "$(head -n 2 "$W/health.err")"
else echo "(no /proc here: ioslog health's session line is not checked)"; fi
if grep -Eqi 'find |ls -R|du |/sys/power|reboot' "$W/adb.log" "$W/root.log"; then bad "a tree walk, /sys/power or a restart was sent to the phone" "$(grep -Ehi 'find |ls -R|du |/sys/power|reboot' "$W/adb.log" "$W/root.log" | head -n 2)"
else ok "nothing sent to the phone walks a tree, writes /sys/power or restarts ($(wc -l < "$W/adb.log") adb calls, their root scripts too)"; fi
"$TOOL" phone sparse-write "$W/sw.img" < "$S/data/data.img" > "$W/sw.out" 2>&1 && cmp -s "$W/sw.img" "$S/data/data.img" && [ $(($(stat -c %b "$W/sw.img") * 512)) -lt $((2 << 20)) ] \
  && ok "sparse-write: the same bytes, sparse" || bad "sparse-write" "$(cat "$W/sw.out")"
gzip -1 -c "$S/data/data.img" | "$TOOL" phone sparse-write "$W/swz.img" --gunzip --expect-size 50331648 > "$W/sw.out" 2>&1 && cmp -s "$W/swz.img" "$S/data/data.img" \
  && ok "sparse-write --gunzip --expect-size" || bad "sparse-write --gunzip" "$(cat "$W/sw.out")"
check "sparse-write --expect-size that does not match" 1 "50331648 bytes came, 5 were expected" sh -c "'$TOOL' phone sparse-write '$W/sw2.img' --expect-size 5 < '$S/data/data.img'"

# ---- USB and adb during a session: OneiOS's switch and return scripts (tests/phone/usb.sh)
USB_SW=$ROOT/runtime/scripts/oneios_switch.sh
[ -f "$USB_SW" ] || USB_SW=${FORK:+$FORK/switcher/assets/oneios_switch.sh}
if [ -z "$USB_SW" ] || [ ! -f "$USB_SW" ]; then echo "skipped usb (no switch and return scripts)"
elif ! grep -q -- '--usb-watch)' "$USB_SW"; then
  echo "skipped usb ($USB_SW has no USB watcher yet)"
else . "$HERE/usb.sh"; usb_checks; fi

no_session_left "phone suite"
[ -n "${KEEP:-}" ] || rm -rf "$W"
[ $FAILED = 0 ] && echo "ALL OK" || { echo "FAILED: $FAILED"; exit 1; }
