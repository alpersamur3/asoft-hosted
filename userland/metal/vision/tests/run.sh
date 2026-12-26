#!/bin/sh
# Host tests of VisionVirtgpu.inc (and of stage-vision.py's two edits of the plug-in's failure lines against a sample) and of ShareLogic.inc and Passthrough.inc.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${TMPDIR:-/tmp}/vision_virtgpu_test.$$
${CXX:-clang++} -std=c++17 -Wall -Wextra -Werror -o "$OUT" "$HERE/vision_virtgpu_test.cc" -ldl
"$OUT"; rm -f "$OUT"
${CXX:-clang++} -std=c++17 -Wall -Wextra -Werror -Wno-unused-function -o "$OUT" "$HERE/share_logic_test.cc"
"$OUT"; rm -f "$OUT"
${CXX:-clang++} -std=c++17 -Wall -Wextra -Werror -Wno-unused-function -o "$OUT" "$HERE/passthrough_test.cc"
"$OUT"; rm -f "$OUT"
${CXX:-clang++} -std=c++17 -Wall -Wextra -Werror -o "$OUT" "$HERE/refusal_test.cc"
"$OUT"; rm -f "$OUT"
${CXX:-clang++} -std=c++17 -Wall -Wextra -Werror -pthread -o "$OUT" "$HERE/encode_order_test.cc"
"$OUT"; rm -f "$OUT"
# The frame trace: its plain part, and frametrace.py on the synthetic logs that part writes (one for each explanation).
${CXX:-clang++} -std=c++17 -Wall -Wextra -Werror -Wno-unused-function -o "$OUT" "$HERE/frametrace_test.cc"
SYN=$(mktemp -d)
"$OUT" "$SYN"
for pair in "normal:none of the four seen" "h1:H1\$" "h1fill:H1, filled" "h2:H2\$" "h3:H3\$" "h3race:H3\$" "h4hole:H4\$" "h4lost:H4\$" "caret:none of the four seen" \
  "nobb:no backboardd records: cannot tell H1/H2/H3" "unreadable:the sampled pictures read as one value" \
  "repaired:old pictures handed over and replaced"; do
  python3 "$HERE/../frametrace.py" "$SYN/${pair%%:*}.log" | grep -q "^VERDICT: ${pair#*:}" || { echo "frametrace.py: wrong verdict for ${pair%%:*}" >&2; exit 1; }
done
for pair in "cycle:the CPU's own bytes take turns" "fresh:no bound bytes come back" "patched:.*patched after encoding"; do
  python3 "$HERE/../frametrace.py" "$SYN/slot-${pair%%:*}.log" | grep -q "^SLOTS 0: ${pair#*:}" || { echo "frametrace.py: wrong slot verdict for ${pair%%:*}" >&2; exit 1; }
done
for pair in "stale:1 bindings hold floats" "none:no followed binding repeats"; do
  python3 "$HERE/../frametrace.py" "$SYN/period-${pair%%:*}.log" | grep -q "^PERIOD 0: ${pair#*:}" || { echo "frametrace.py: wrong period verdict for ${pair%%:*}" >&2; exit 1; }
done
python3 "$HERE/../frametrace.py" "$SYN/flow.log" | grep -q "slots 1: x p1 s2 i1 203 202 201 a3 0 0" || { echo "frametrace.py: the texture flow rows are lost" >&2; exit 1; }
# The real rows of a phone log around the first refused link buffers (kit 62): composites of those links are H5, never H2.
python3 "$HERE/../frametrace.py" "$HERE/frametrace_refused.log" | grep -q "^VERDICT: H5\\b" || { echo "frametrace.py: refused buffers not found in the real rows" >&2; exit 1; }
printf 'x oneios-gpu-text: backboardd[68] problem %s\n' "rf0 n2 t6168680" "rf0.0 a reason whose first part ends in a" "rf0.1 space" > "$SYN/rf.log"
python3 "$HERE/../frametrace.py" "$SYN/rf.log" | grep -q "^refused backboardd\[68\] #0 x2, last at 6168680 ms: a reason whose first part ends in a  *space" || { echo "frametrace.py: the refusal rows are lost" >&2; exit 1; }
rm -f "$OUT" "$SYN"/*.log; rmdir "$SYN"
echo "frametrace.py: 17 verdicts ok"
