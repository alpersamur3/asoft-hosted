set -euo pipefail
K=/mnt/d/asoft-android/tmp-oneios-sync/appstore/kernel
P=$K/port7; rm -rf $P; mkdir -p $P; cp -r $K/port6/a $K/port6/b $K/port6/files.txt $P/; cp -r $P/b $P/b6
python3 -I - $P/b/bsd/kern/kern_exec.c <<'PY'
import sys
p = sys.argv[1]; s = open(p, 'rb').read()
old = b' * weatherd); the oneios-sapd crate test keeps the two lists from drifting.\n'
new = old + (b' *\n'
 b' * Ours (0087): the App Store app itself ("AppStore") is on the list too. Its Today, Search and catalog requests are\n'
 b' * signed by AppleMediaServices inside the app, not in the daemons: with only the daemons hooked no signing call was\n'
 b' * ever made and Today stayed on "Loading...". Upstream\'s list came from its launchd-cache route, which can only reach\n'
 b' * launchd daemons, never an app.\n')
assert s.count(old) == 1; s = s.replace(old, new)
old2 = b'\t"itunescloudd", "jetpackassetd", "weatherd", "weatherservicesd",\n};'
new2 = b'\t"itunescloudd", "jetpackassetd", "weatherd", "weatherservicesd",\n\t"AppStore",\n};'
assert s.count(old2) == 1; s = s.replace(old2, new2)
open(p, 'wb').write(s)
PY
cd $P; diff -u b6/bsd/kern/kern_exec.c b/bsd/kern/kern_exec.c || true
