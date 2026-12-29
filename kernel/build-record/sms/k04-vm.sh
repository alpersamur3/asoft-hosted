#!/bin/bash
# Kit control (the kit made with the d49 kernel must be kit d49dee37...), then the app's own kernel job in
# the helper VM (PC QEMU, TCG) with the new kernel: kernel.kc, its hash list and the audit line.     k04-vm.sh
set -euo pipefail
M=/root/oneios-sms-kernel
J=/mnt/d/asoft-android/tmp-hosted-kernel/job
TOOL=/root/asoft-kernel-nopc/bin/oneios-tool-aarch64
PY="python3 -I -B -X utf8"
cmp "$J/hosted27-kernel.sh" /mnt/d/asoft-android/wt/release-0.1.8/setup/phone/jobs/hosted27-kernel.sh && echo "the job script is the release branch's"
for w in d49 new; do
	rm -rf "$M/kit-$w"; mkdir -p "$M/kit-$w"
	$PY "$J/mk-kernel-kit.py" --xnu "$M/link-$w/xnu.macho" --tool "$TOOL" --out "$M/kit-$w/kit.tar" --json "$M/kit-$w/kit.json"
	echo "kit $w $(sha256sum "$M/kit-$w/kit.tar" | cut -c1-64) $(stat -c %s "$M/kit-$w/kit.tar")"
done
if [ "$(sha256sum "$M/kit-d49/kit.tar" | cut -c1-64)" = d49dee37edfc16275b6f3d87ec65161778fe108f506c7a2f21d9416d48a3e186 ]; then
	echo "CONTROL OK: the kit made with the d49 kernel is kit d49dee37"
else echo "CONTROL FAILED"; exit 1; fi
echo "== the VM job with the new kernel"
bash "$J/run-vm-kernel.sh" "$M/vm-new" "$M/link-new/xnu.macho" 2>&1 | tail -40
