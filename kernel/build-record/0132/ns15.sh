#!/bin/bash
# As /root/asoft-watch/scripts/ns.sh, with the real PC build tree and toolchain as the lower layers (the old lower copy,
# /root/asoft-kernel-nopc/orig, was deleted). Private mount namespace; the upper folders are made for this run and removed
# at its end, so nothing written in the overlays outlives it (a run keeps what it wants in /root/asoft-watch/...).
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
set -uo pipefail
M=/root/asoft-watch/ovl15-run-$$
export M
mkdir -p $M
unshare -m --propagation private bash -c '
set -euo pipefail
R=/root/work/oneios/out
for d in kernel-hosted-pc toolchain; do
  mkdir -p $M/$d-up $M/$d-work
  mount -t overlay overlay -o lowerdir=$R/$d,upperdir=$M/$d-up,workdir=$M/$d-work $R/$d
  mountpoint -q $R/$d || { echo "ns15: overlay of $d failed" >&2; exit 9; }
done
exec "$@"
' _ "$@"
rc=$?
rm -rf $M
exit $rc
