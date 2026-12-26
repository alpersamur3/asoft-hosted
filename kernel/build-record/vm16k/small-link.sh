#!/bin/bash
# small-link.sh watch|ios16 ctl|new : the shipped kernel's own link script (build-record/0134), with the six 0182 objects put over its objects for "new".
set -euo pipefail
G=/root/ns-g16k; g=$1; v=$2; N=$G/link-$g-$v.dir; rm -rf $N; mkdir -p $N
R16=/root/wt/scan10-ios16-kernel/kernel/build-record/0134; RW=/root/wt/scan10-watch-k16/kernel/build-record/0134
if [ $g = watch ]; then src=$RW/link-scan10-k16.sh; else src=$R16/link-ios16.sh; fi
python3 -I - "$src" "$N/link.sh" $g <<'P'
import sys
s=open(sys.argv[1]).read()
hook='''# the 0182 objects of this run, over the shipped ones (a fixed time, so that the same objects give the same bytes)
if [ -n "${NEWOBJ:-}" ]; then ( cd $NEWOBJ && find . -name '*.o' | sed 's#^\\./##' ) | while read -r o; do cp $NEWOBJ/$o $O/$o; touch -d @1798000000 $O/$o; echo "obj16k $o $(sha256sum $O/$o | cut -c1-16)" >> "$OUT/inputs.txt"; done; fi
'''
a='STUB=$OUT/stub; mkdir -p $STUB'
assert s.count(a)==1
# inputs deleted since the shipped link was made, from copies with the recorded hashes (g16k-inputs.sh)
s=s.replace('/root/asoft-macos-setup/res-cmb14kit/stub/corecrypto_stub.c','/root/ns-g16k/inputs/corecrypto_stub.c').replace('$OUTD/k12/objs','/root/ns-g16k/inputs/k12objs')
s=s.replace(a,hook+a)
if sys.argv[3]=='watch':
    b='bash "$SC/relink-dev.sh"'; assert s.count(b)==1
    s=s.replace(b,"sed -e '/ld-cmd.txt/,/^EOC/d' $SC/relink-dev.sh > $OUT/relink.sh\nbash $OUT/relink.sh")
open(sys.argv[2],'w').write(s)
P
[ $v = new ] && export NEWOBJ=$G/objs/new-$g
[ $v = cf ] && export NEWOBJ=$G/cf/objs/$g
if [ $g = watch ]; then
  DISPLAY_A=/root/asoft-watch/gen15-scan10/native-legacy-display/libNativeLegacyDisplay.late.a bash $N/link.sh $v /root/asoft-watch/gen15-crown $N > $N/log 2>&1 || { tail -20 $N/log; exit 1; }
else
  DISP=/root/asoft-watch/gen15-scan10/native-legacy-display/libNativeLegacyDisplay.late.a bash $N/link.sh $v x $N > $N/log 2>&1 || { tail -20 $N/log; exit 1; }
fi
echo "LINK $g $v $(sha256sum $N/link-$v/xnu.macho | cut -c1-64) $(stat -c %s $N/link-$v/xnu.macho)"
