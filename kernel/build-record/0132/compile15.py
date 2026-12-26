#!/usr/bin/env python3 -I
# compile15.py OBJROOT OUTDIR SRC... : compile each source (path under xnu-work) from its compile record, as core.sh does; print
# "obj REL HASH16". The sources are the files under xnu-work at the moment of the call (the caller stages them).
import json, sys, os, subprocess, glob, shutil, hashlib
O, OUT, srcs = sys.argv[1], sys.argv[2], sys.argv[3:]
recs = {}
for j in glob.glob(O + '/*/DEVELOPMENT/*.json'):
    r = json.loads(open(j).read().strip().rstrip(','))
    recs.setdefault(r['file'], []).append((j, r))
for s in srcs:
    hits = [(j, r) for f, l in recs.items() if f.endswith('/' + s) for j, r in l]
    assert len(hits) == 1, (s, [h[0] for h in hits])
    j, r = hits[0]
    obj = os.path.join(r['directory'], r['output'])
    assert obj == j[:-5], (obj, j)
    if os.path.exists(obj): os.unlink(obj)
    p = subprocess.run(r['arguments'], cwd=r['directory'], capture_output=True, text=True)
    if p.returncode or p.stderr.strip(): print(p.stderr[-6000:])
    if p.returncode: sys.exit('compile failed: ' + s)
    rel = os.path.relpath(obj, O)
    os.makedirs(os.path.dirname(os.path.join(OUT, rel)), exist_ok=True)
    shutil.copy2(obj, os.path.join(OUT, rel))
    print('obj %-42s %s' % (rel, hashlib.sha256(open(obj, 'rb').read()).hexdigest()[:16]))
