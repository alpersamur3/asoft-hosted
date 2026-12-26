set -uo pipefail
M=/root/asoft-watch; SC=$M/scripts
NEWTOOL=$M/target-k3/release/oneios-tool
[ -x $NEWTOOL ] || { echo "no $NEWTOOL"; exit 1; }
echo "== control: display archive from the unmodified sources must be 5d3e6f95"
$SC/ns.sh $SC/g01-gen.sh display /root/oneios-sms-kernel/bin/oneios-tool /root/oneios-sms-kernel/src ctl /root/oneios-sms-kernel/display-built/libNativeLegacyDisplay.late.a || exit 2
echo "== new display archive"
bash /mnt/c/watchos-hosted/sync-k3.sh
$SC/ns.sh $SC/g01-gen.sh display $NEWTOOL $M/src-k3 k3 || exit 3
echo "== control link (k2's inputs)"
$SC/ns.sh $SC/link3.sh kc 2>&1 | tail -4
sha256sum $M/link-kc/xnu.macho $M/link-k2/xnu.macho | cut -c1-70
echo "== k3 link"
$SC/ns.sh $SC/link3.sh k3 2>&1 | tail -4
sha256sum $M/link-k3/xnu.macho
echo K3LINKDONE
