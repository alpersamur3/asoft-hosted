J=/mnt/d/asoft-android/tmp-hosted-kernel/job
rm -rf /root/asoft-watch/vm3
bash $J/run-vm-kernel.sh /root/asoft-watch/vm3 /root/asoft-watch/link-k3/xnu.macho 2>&1 | tail -25
mkdir -p /root/asoft-watch/k3
cp /root/asoft-watch/vm3/result/kwork/kernel.kc /root/asoft-watch/vm3/result/kwork/kernel.kc.hashes /root/asoft-watch/vm3/result/kwork/kernel.kc.binds.summary /root/asoft-watch/vm3/result/kwork/sums.txt /root/asoft-watch/k3/
cp /root/asoft-watch/vm3/serial.txt /root/asoft-watch/k3/vm-serial.txt; cp /root/asoft-watch/link-k3/xnu.macho /root/asoft-watch/k3/
ls -la /root/asoft-watch/k3; sha256sum /root/asoft-watch/k3/kernel.kc
echo VM3DONE
