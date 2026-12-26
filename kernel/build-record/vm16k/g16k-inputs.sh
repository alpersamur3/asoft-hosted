# the three objects and the stub source the shipped links used and somebody has deleted since: copies, by the hashes in the shipped link's inputs.txt
R=/root/asoft-watch/k16s10/link-k16s10/inputs.txt; I=/root/ns-g16k/inputs; mkdir -p $I/k12objs; cp /root/asoft-watch/k16s10/link-k16s10/stub/corecrypto_stub.c $I/
grep "k12/objs" $R | while read -r _ rel want src; do
  for d in /root/asoft-ios16m/k11-fix/objs /root/asoft-watch/ovl16-run-1775331/kernel-hosted-pc-up/unixnu/oneios/ios-27.0.1-24A446/oneios_hosted/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837 /root/asoft-watch/core16 /root/asoft-watch/core15; do
    [ -f $d/$rel ] && [ "$(sha256sum $d/$rel | cut -c1-16)" = $want ] && { mkdir -p $I/k12objs/$(dirname $rel); cp -p $d/$rel $I/k12objs/$rel; echo "found $rel $want in $d"; break; }
  done; [ -f $I/k12objs/$rel ] || echo "NOT FOUND $rel $want"; done
grep -c . $R; ls -la /root/wt/kernel-one/tools /root/wt/kernel-one/kernel/tool 2>/dev/null | head -20
