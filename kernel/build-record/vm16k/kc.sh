#!/bin/bash
# kc.sh GUEST VARIANT XNU : a kernel kit (the shipped kit with kernel/xnu.macho replaced) and the phone's kernel job on it, as build-record/0134's mkkit/kcjob scripts do,
# in a folder of its own. The caller holds the build lock. Output /root/ns-g16k/kc/GUEST-VARIANT/{kit.tar.gz,work/kernel.kc*}
set -euo pipefail
g=$1; v=$2; XNU=$3; D=/root/ns-g16k/kc/$g-$v; rm -rf $D; mkdir -p $D/x; cd $D
case $g in
 ios16) SRC=/mnt/c/asoft-runs/guests-020/kits-020/hosted16-kernel-kit-20H392.tar.gz; TAG=hosted16;;
 watch) SRC=/mnt/c/asoft-runs/guests-020/kits-020/hostedwatch-kernel-kit-24S118-nanosettings.tar.gz; TAG=hostedwatch;;
 mac) SRC=/mnt/c/asoft-runs/macos-setup/hostedmac-kernel-kit-26B131.tar.gz; TAG=hostedmac;;
esac
if [ $g = mac ]; then A="--build 26B131 --kc-sha b9dd1cdf46a499b43fbd2a304ee0da2a2311bfbde5f7bc7bd1cf1e3b9c4b8142 --im4p /root/asoft-macos/kc/kernelcache.release.vma2 --profile oneios/kernel/unixnu/profiles/os/macos-27.2.1-26B131/profile.toml --reviewed reviewed-26B131-vma2.json"
else A="--build 24A446 --kc-sha 349c4692a6a85df0d396681f28d2d48dc04b95c6d60df0f94d84501e3d0c57e3 --im4p /root/work/oneios/out/kernel-inputs/24A446/ipsw/kernelcache.release.v54 --profile oneios/kernel/unixnu/profiles/os/ios-27.0.1-24A446/profile.toml --reviewed reviewed-24A446-v54.json --reviewed-dirs lead,user"; fi
tar -xzf $SRC -C x; (cd x && find . -type f | sed 's|^\./||' | LC_ALL=C sort) > list
pack() { tar --sort=name --owner=0 --group=0 --numeric-owner --mtime='2026-12-17 00:00:00 UTC' --format=gnu -cf kit.tar -C x -T list; gzip -9 -n -f kit.tar; }
if [ $v = ctl ]; then pack; echo "$g repack of the source kit: $(sha256sum kit.tar.gz | cut -c1-16) source $(sha256sum $SRC | cut -c1-16)"; fi
cat $XNU > x/kernel/xnu.macho; pack
(cd x && xargs sha256sum < ../list | sed 's/ \*/  /') > kit.sums
/usr/bin/time -v /root/wt/native-setup-crown/target/release/asoft-setup kernel --tag $TAG $A --kit $D/x --kit-sums $D/kit.sums --work $D/work > console.txt 2> time.txt || { echo "$g $v JOB FAILED"; tail -15 console.txt; tail -5 time.txt; exit 1; }
echo "$g $v kit $(sha256sum kit.tar.gz | cut -c1-16) xnu $(sha256sum $XNU | cut -c1-16) kernel.kc $(sha256sum work/kernel.kc | cut -c1-16) $(stat -c %s work/kernel.kc) binds $(cat work/kernel.kc.binds.summary | tr '\n' ' ') $(grep -E 'Elapsed' time.txt | sed 's/.*: //') $(grep Maximum time.txt | sed 's/.*: //') KB"
grep -iE "paired|audit|fail" console.txt | cut -c1-200 | tail -4
rm -rf x
