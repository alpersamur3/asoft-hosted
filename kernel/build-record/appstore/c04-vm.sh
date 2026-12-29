#!/bin/bash
# The app's own kernel job in the helper VM (PC QEMU, TCG) with my two kernels, one after the other; the kit tar of each.
set -uo pipefail
M=/root/oneios-sync-1206/appstore-kernel
J=/mnt/d/asoft-android/tmp-hosted-kernel/job
L=/mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
cmp "$J/hosted27-kernel.sh" /mnt/d/asoft-android/wt/release-0.1.8/setup/phone/jobs/hosted27-kernel.sh && echo "the job script is the release branch's"
for b in ${1:-kit core}; do
	echo "== VM job, base $b: $(date +%H:%M:%S)"
	bash "$J/run-vm-kernel.sh" "$M/vm-new-$b" "$M/link-new-$b/xnu.macho" > "$L/vm-new-$b.log" 2>&1
	echo "rc $? $(date +%H:%M:%S)"; tail -12 "$L/vm-new-$b.log"
	sha256sum "$M/vm-new-$b/kit.tar" 2>/dev/null
done
