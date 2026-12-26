#!/bin/bash
# asoft-setup (the app's native setup tool, tools/setup-native of the app repo) for this PC (x86_64 Linux), from the app worktree
# g1-guests-test at its commit: the same crate, patches and OneiOS prelink and image crates the phone's libasoftsetup.so is built from.
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
set -eu
ls -d /root/wt/native-setup-build /mnt/d/asoft-android/oneios-src >/dev/null
[ -d /root/wt/native-setup-crown ] || { mkdir -p /root/wt/native-setup-crown; [ -d /root/wt/native-setup-build/target ] && cp -a /root/wt/native-setup-build/target /root/wt/native-setup-crown/target; }
cd /mnt/d/asoft-android/wt/g1-guests-test
git log -1 --format='app commit %h %s' | cut -c1-100
WORK=/root/wt/native-setup-crown bash tools/build-setup-native.sh host 2>&1 | tail -15
