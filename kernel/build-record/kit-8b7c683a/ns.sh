#!/bin/bash
# Run a script in a private mount namespace where the PC build tree and the toolchain appear at their original absolute
# paths as OVERLAYS: lower = the copies in /root/asoft-kernel-nopc/orig (read only here), upper = my own folder
# /root/oneios-sync-kernel-1206/ovl. Every write of a generator run or a link lands in my upper folder; neither
# /root/asoft-kernel-nopc nor /root/work/oneios is written.
#   ns.sh SCRIPT [args...]
set -euo pipefail
exec unshare -m --propagation private bash -c '
set -euo pipefail
ORIG=/root/asoft-kernel-nopc/orig
M=/root/oneios-sync-kernel-1206/ovl
R=/root/work/oneios/out
for d in kernel-hosted-pc toolchain; do
  mkdir -p $M/$d-up $M/$d-work
  mount -t overlay overlay -o lowerdir=$ORIG/$d,upperdir=$M/$d-up,workdir=$M/$d-work $R/$d
  mountpoint -q $R/$d || { echo "ns: overlay of $d failed" >&2; exit 9; }
done
exec "$@"
' _ "$@"
