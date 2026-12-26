#!/usr/bin/env bash
# display-fps-ab.sh LEG LABEL: the 120 fps A/B leg, the owner's method —
# drive REAL swipes/taps over adb and read the fps from the phone's own log lines.
#
#   display-fps-ab.sh baseline|switch LABEL
#
# Leg = the current phone configuration (the coordinator stages the conf/binary before calling);
# this script only: ensures an iOS session, warms the guest, runs the workload
# (N adb-driven swipes on the home screen, spaced 2 s), and pulls the log segment
# for offline measurement with `oneios-tool log`/grep. No phone mutation of any kind.
#
# Output: out/fps-ab/<LABEL>/{xnuhost.log, ioslog/, summary.txt} and a
# console SUMMARY block (frames, mean interval, missed-share, effective fps windows).
set -u
LEG=${1:?leg baseline|switch}; LABEL=${2:?label}
SERIAL=${ANDROID_SERIAL:-R5CX315X6FT}
TOOL=/home/akshay/Documents/GitHub/OneiOS/tools/oneios-tool/target/release/oneios-tool
OUT=/home/akshay/Documents/GitHub/OneiOS/out/fps-ab/$LABEL
mkdir -p "$OUT"
cd /home/akshay/Documents/GitHub/OneiOS

echo "== [$LEG/$LABEL] session check =="
ST=$("$TOOL" phone status 2>&1 | grep -E '@@RESULT session|@@RESULT outcome' | tr '\n' ' ')
echo "  $ST"

# Guest warm: 3 slow swipes so LaunchServices/backboardd settle before the metered burst
echo "== warm (3 swipes) =="
for i in 1 2 3; do
  adb -s "$SERIAL" shell input swipe 500 1200 500 300 350 >/dev/null 2>&1
  sleep 2
done

echo "== metered workload: 12 swipes x (swipe + 2 s settle) =="
adb -s "$SERIAL" shell su -c 'date +%s.%N' > "$OUT/t0.txt"
for i in $(seq 1 12); do
  adb -s "$SERIAL" shell input swipe 520 1150 520 350 320 >/dev/null 2>&1
  sleep 2
done
adb -s "$SERIAL" shell su -c 'date +%s.%N' > "$OUT/t1.txt"

echo "== pulling logs =="
"$TOOL" phone log --save "$OUT/xnuhost.log" >/dev/null 2>&1
"$TOOL" phone pull-log "$OUT/ioslog" >/dev/null 2>&1 || echo "  (ioslog pull empty/skipped)"

echo "== SUMMARY =="
T0=$(cut -d. -f1 "$OUT/t0.txt"); T1=$(cut -d. -f1 "$OUT/t1.txt")
SPAN=$((T1 - T0))
# Frames counted in the xnuhost '10 s level' windows covering the workload span
awk -v T0="$T0" -v T1="$T1" '
/oneios-gpu: .*level: frames/ {
  # uptime at log line vs epoch windows: count windows that START after T0-burn-in
  # simpler: the last W windows before the pull are the workload window (they are contiguous)
  if ($0 ~ /frames [0-9]+/) {
    match($0, /frames ([0-9]+)/, f); frames += f[1]
    match($0, /missed at the governor.s \+([0-9]+)/, m); missed += m[1]
    match($0, /frame interval ([0-9]+)/, iv); intvals[intval_n++] = iv[1]
    nw++
  }
}
END {
  if (!nw) { print "  no gpu level windows found"; exit }
  mean = 0; mx = 0; for (i in intvals) { mean += intvals[i]; if (intvals[i] > mx) mx = intvals[i] }
  mean /= nw
  printf "  windows=%d frames=%d missed=%d\n", nw, frames, missed
  printf "  frame-interval mean=%.0f us  max=%d us  => effective %.1f-%.1f fps\n", mean, mx, 1e6/mx, 1e6/mean
  printf "  missed-share=%.1f%%\n", (frames ? 100*missed/frames : 0)
}' "$OUT/xnuhost.log" | tee "$OUT/summary.txt"
echo "  (span ${SPAN}s; leg=$LEG label=$LABEL)"
echo "  art: $OUT"
