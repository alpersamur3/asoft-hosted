#!/bin/bash
# The phone's kernel job (tools/setup-native kernel.rs, `asoft-setup kernel`, the arguments HostedKernelJob.toolArgs gives for the
# watch) run on this PC on the kit .gz as it is shipped: the kit unpacked, kit.sums from its files, Apple's kernelcache (iPhone18,2
# 24A446, the pin 349c4692...). Output in /root/asoft-watch/kit15s10/job/work.
HERE=/root/wt/scan10-watch-kernel/kernel/build-record/0132
set -euo pipefail
KIT=${KIT:-/mnt/c/asoft-runs/guests-020/kits-020/hostedwatch-kernel-kit-24S118-crown.tar.gz}
J=${J:-/root/asoft-watch/kit15s10/job}
TOOL=/root/wt/native-setup-crown/target/release/asoft-setup
IM4P=/root/work/oneios/out/kernel-inputs/24A446/ipsw/kernelcache.release.v54
rm -rf $J; mkdir -p $J/kit
tar -xzf $KIT -C $J/kit
(cd $J/kit && find . -type f | sed 's|^\./||' | LC_ALL=C sort | xargs sha256sum | sed 's/ \*/  /' ) > $J/kit.sums
cat $J/kit.sums | wc -l
/usr/bin/time -v flock /root/asoft-build.lock $TOOL kernel --tag hostedwatch --build 24A446 \
  --kc-sha 349c4692a6a85df0d396681f28d2d48dc04b95c6d60df0f94d84501e3d0c57e3 \
  --kit $J/kit --kit-sums $J/kit.sums --im4p $IM4P --work $J/work \
  --profile oneios/kernel/unixnu/profiles/os/ios-27.0.1-24A446/profile.toml --reviewed reviewed-24A446-v54.json --reviewed-dirs lead,user \
  > $J/console.txt 2> $J/time.txt || { echo "JOB FAILED rc $?"; tail -20 $J/console.txt; exit 1; }
cat $J/console.txt | cut -c1-200
grep -E "Maximum resident|Elapsed" $J/time.txt
