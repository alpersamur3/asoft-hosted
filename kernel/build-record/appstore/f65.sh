set -uo pipefail
M=/root/oneios-sync-1206/appstore-kernel; cd /mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
df -h /mnt/d | tail -1
echo "## b8 (control)"; bash ns.sh $PWD/f62-core.sh b8 2>&1 | grep -vE "^obj " | sed 's/: .*//' | sort | uniq -c
n=0; d=0; for f in $(cd $M/core9-b8 && find . -type f); do n=$((n+1)); cmp -s $M/core9-b8/$f $M/core8-b/$f || { d=$((d+1)); echo "DIFF $f"; }; done; echo "b8 control: $n objects, $d differ from core8-b"
[ $d = 0 ] || { echo "control failed: stop"; exit 2; }
echo "## b"; bash ns.sh $PWD/f62-core.sh b 2>&1 | grep -vE "^SAME|^obj " || true
[ -f $M/core9-b/bsd/DEVELOPMENT/kern_exec.o ] || { echo "core9-b incomplete: stop"; exit 2; }
echo "## link c8"; bash ns.sh $PWD/f63-link.sh c8 2>&1 | grep -E "CONTROL|xnu.macho$|missing|rror"
[ "$(sha256sum $M/link9-c8/xnu.macho | cut -c1-64)" = 6222cc983261810533beaecdf8f7f9b377c3d5e12a9f6d74a304ae7ff3f525ea ] || { echo "control link failed: stop"; exit 3; }
echo "## link new"; bash ns.sh $PWD/f63-link.sh new 2>&1 | grep -E "kern_exec|xnu.macho$|missing|rror"
strings -a $M/link9-new/xnu.macho | grep -E "^asoft-ls-nodes$|/private/var/db/asoft-ls-nodes|^AppStore$" | sort | uniq -c
rm -rf $M/link9-c8/unstripped $M/link9-c8 $M/core9-b8
echo "## vm"; bash f64-vm.sh
