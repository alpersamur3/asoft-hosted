#!/bin/bash
# Kit control (the kit made with the control kernel must be the pinned kit c98f4d1d...), then the app's own kernel job in
# the helper VM (PC QEMU, TCG) with the new kernel: kernel.kc, its hash list and the audit line.     k04-vm.sh
set -euo pipefail
M=/root/oneios-sync-kernel-1206
J=/mnt/d/asoft-android/tmp-hosted-kernel/job
TOOL=/root/asoft-kernel-nopc/bin/oneios-tool-aarch64
PY="python3 -I -B -X utf8"
cmp "$J/hosted27-kernel.sh" /mnt/d/asoft-android/wt/release-0.1.8/setup/phone/jobs/hosted27-kernel.sh && echo "the job script is the release branch's"
rm -rf "$M/kit-control"; mkdir -p "$M/kit-control"
$PY "$J/mk-kernel-kit.py" --xnu "$M/link-control/xnu.macho" --tool "$TOOL" --out "$M/kit-control/kit.tar" --json "$M/kit-control/kit.json"
tarsha=$(sha256sum "$M/kit-control/kit.tar" | cut -c1-64)
if [ "$tarsha" = c98f4d1d1f1137f35159d965ad389204751cf1f97984700d6f9f26675a81a270 ]; then
	echo "CONTROL OK: the kit made with the control kernel is the pinned kit (c98f4d1d...)"
else echo "CONTROL FAILED: $tarsha"; exit 1; fi
echo "== the VM job with the new kernel"
bash "$J/run-vm-kernel.sh" "$M/vm-new" "$M/link-new/xnu.macho" 2>&1 | tail -40
