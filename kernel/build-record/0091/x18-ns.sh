#!/bin/bash
# As the appstore kernel's ns.sh, with MY upper folder /root/asoft-x18/ovl: the PC build tree and the toolchain appear at
# their original paths as overlays in a private mount namespace; every write lands in my upper folder.
set -euo pipefail
exec unshare -m --propagation private bash -c '
set -euo pipefail
ORIG=/root/asoft-kernel-nopc/orig
M=/root/asoft-x18/ovl
R=/root/work/oneios/out
for d in kernel-hosted-pc toolchain; do
  mkdir -p $M/$d-up $M/$d-work
  mount -t overlay overlay -o lowerdir=$ORIG/$d,upperdir=$M/$d-up,workdir=$M/$d-work $R/$d
  mountpoint -q $R/$d || { echo "ns: overlay of $d failed" >&2; exit 9; }
done
exec "$@"
' _ "$@"
