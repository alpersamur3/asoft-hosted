set -uo pipefail
M=/root/oneios-sync-1206/appstore-kernel; cd /mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
df -h /mnt/d | tail -1
echo "## b9 (control)"; bash ns.sh $PWD/f72-core.sh b9 2>&1 | grep -vE "^obj " | sed 's/: .*//' | sort | uniq -c
n=0; d=0; for f in $(cd $M/core10-b9 && find . -type f); do n=$((n+1)); cmp -s $M/core10-b9/$f $M/core9-b/$f || { d=$((d+1)); echo "DIFF $f"; }; done; echo "b9 control: $n objects, $d differ from core9-b"
[ $d = 0 ] || { echo "control failed: stop"; exit 2; }
echo "## b"; bash ns.sh $PWD/f72-core.sh b 2>&1 | grep -vE "^SAME|^obj " || true
[ -f $M/core10-b/bsd/DEVELOPMENT/kern_exec.o ] || { echo "core9-b incomplete: stop"; exit 2; }
echo "## link c9"; bash ns.sh $PWD/f73-link.sh c9 2>&1 | grep -E "CONTROL|xnu.macho$|missing|rror"
[ "$(sha256sum $M/link10-c9/xnu.macho | cut -c1-64)" = c7e1d4dd4e666c7fa23ef81ebc72ef793f73e84e0bb15e27064e9d6fc5007c8b ] || { echo "control link failed: stop"; exit 3; }
echo "## link new"; bash ns.sh $PWD/f73-link.sh new 2>&1 | grep -E "kern_exec|xnu.macho$|missing|rror"
strings -a $M/link10-new/xnu.macho | grep -E "^asoft-node-trace$|^asoft-ls-nodes$|^AppStore$" | sort | uniq -c
rm -rf $M/link10-c9/unstripped $M/link10-c9 $M/core10-b9
echo "## vm"; bash f74-vm.sh
