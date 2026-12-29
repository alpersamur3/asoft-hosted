#!/bin/bash
# Combined kit (r3 + SMS 0084, renamed): the app's own kernel job in the helper VM with link4-new/xnu.macho; outputs to D:\...\kernel\out-r4.
set -uo pipefail
M=/root/oneios-sync-1206/appstore-kernel
J=/mnt/d/asoft-android/tmp-hosted-kernel/job
L=/mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
cmp "$J/hosted27-kernel.sh" /mnt/d/asoft-android/wt/release-0.1.8/setup/phone/jobs/hosted27-kernel.sh && echo "the job script is the release branch's"
df -h /mnt/d | tail -1
rm -rf "$M/vm-r4"
echo "== VM job: $(date +%H:%M:%S)"
bash "$J/run-vm-kernel.sh" "$M/vm-r4" "$M/link4-new/xnu.macho" > "$L/vm-r4.log" 2>&1
echo "rc $? $(date +%H:%M:%S)"; tail -8 "$L/vm-r4.log"
d=$L/out-r4; rm -rf $d; mkdir -p $d
cp $M/vm-r4/kit.tar $d/hosted27-kernel-kit-24A446.tar; cp $M/vm-r4/kit.json $d/
cp $M/vm-r4/result/kwork/kernel.kc.hashes $M/vm-r4/result/kwork/kernel.kc.binds.summary $M/vm-r4/result/kwork/sums.txt $d/
cp $M/vm-r4/serial.txt $d/vm-serial.txt; cp $M/link4-new/inputs.txt $d/link-inputs.txt
( cd $d && sha256sum hosted27-kernel-kit-24A446.tar kit.json kernel.kc.hashes kernel.kc.binds.summary sums.txt > SHA256SUMS
  echo "$(sha256sum $M/link4-new/xnu.macho | cut -c1-64)  xnu.macho (in the kit)" >> SHA256SUMS
  echo "$(sha256sum $M/vm-r4/result/kwork/kernel.kc | cut -c1-64)  kernel.kc (made by the VM job, not copied here)" >> SHA256SUMS; cat SHA256SUMS )
# what differs from kit 8b7c683a's kit.json
python3 -I - /mnt/d/asoft-android/tmp-oneios-sync/kernel-kit/k6-8b7c683a/kit.json $d/kit.json <<'PY'
import json,sys
a={f['path']:f['sha256'] for f in json.load(open(sys.argv[1]))['files']}; b={f['path']:f['sha256'] for f in json.load(open(sys.argv[2]))['files']}
print('differs from 8b7c683a:', [p for p in sorted(set(a)|set(b)) if a.get(p)!=b.get(p)])
PY
rm -rf "$M/vm-r4/result/kwork/"*.img 2>/dev/null; du -sh $M/vm-r4 $d; df -h /mnt/d | tail -1
