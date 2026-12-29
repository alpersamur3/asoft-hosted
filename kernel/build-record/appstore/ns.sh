#!/bin/bash
# As the kernel session's ns.sh, with MY upper folder: the PC build tree and the toolchain appear at their original
# absolute paths as overlays in a private mount namespace; every write lands in /root/oneios-sync-1206/appstore-kernel/ovl.
#   ns.sh SCRIPT [args...]
set -euo pipefail
exec unshare -m --propagation private bash -c '
set -euo pipefail
ORIG=/root/asoft-kernel-nopc/orig
M=/root/oneios-sync-1206/appstore-kernel/ovl
R=/root/work/oneios/out
for d in kernel-hosted-pc toolchain; do
  mkdir -p $M/$d-up $M/$d-work
  mount -t overlay overlay -o lowerdir=$ORIG/$d,upperdir=$M/$d-up,workdir=$M/$d-work $R/$d
  mountpoint -q $R/$d || { echo "ns: overlay of $d failed" >&2; exit 9; }
done
exec "$@"
' _ "$@"
