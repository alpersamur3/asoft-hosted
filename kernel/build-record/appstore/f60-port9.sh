set -euo pipefail
K=/mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
rm -rf $K/port9; mkdir -p $K/port9
cp -r $K/port8/a $K/port9/a; cp $K/port8/files.txt $K/port9/
cp -r $K/port8/b $K/port9/b8; cp -r $K/port8/b $K/port9/b
diff -r $K/port8/b $K/port9/b && echo "port9/b = port8/b (0088 tree)"
du -sh $K/port9; df -h /mnt/d | tail -1
