#!/bin/bash
# Kit control (the kit made with the ctl8e kernel must be kit 8e7a90dc...), the renamed kit, then the app's own kernel job
# in the helper VM (PC QEMU, TCG) with the renamed kernel: kernel.kc, its hash list and the audit line.     k10-vm.sh
set -euo pipefail
M=/root/oneios-sms-kernel
J=/mnt/d/asoft-android/tmp-hosted-kernel/job
TOOL=/root/asoft-kernel-nopc/bin/oneios-tool-aarch64
PY="python3 -I -B -X utf8"
for w in ctl8e new; do
	rm -rf "$M/kit-$w"; mkdir -p "$M/kit-$w"
	$PY "$J/mk-kernel-kit.py" --xnu "$M/link-$w/xnu.macho" --tool "$TOOL" --out "$M/kit-$w/kit.tar" --json "$M/kit-$w/kit.json"
	echo "kit $w $(sha256sum "$M/kit-$w/kit.tar" | cut -c1-64) $(stat -c %s "$M/kit-$w/kit.tar")"
done
if [ "$(sha256sum "$M/kit-ctl8e/kit.tar" | cut -c1-64)" = 8e7a90dc7d47fce8ff7ff8d7f81a3e9e04e19516775f863aa9a8e1f34abb54c7 ]; then
	echo "CONTROL OK: the kit made with the ctl8e kernel is kit 8e7a90dc"
else echo "CONTROL FAILED"; exit 1; fi
echo "== the VM job with the renamed kernel"
rm -rf "$M/vm-rn"
bash "$J/run-vm-kernel.sh" "$M/vm-rn" "$M/link-new/xnu.macho" 2>&1 | tail -40
