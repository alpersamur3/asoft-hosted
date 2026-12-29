#!/usr/bin/env python3
"""pins.patch for the display-sync kernel kit candidate: what a release would have to change in release-0.1.8.

Does NOT touch the worktree: reads the three files from the branch with `git show`, writes old and new copies under
SCRATCH/a and SCRATCH/b, and prints a `git diff --no-index` with a/ b/ paths, which `git apply --check` accepts.

  python gen_pins.py WORKTREE OUTDIR SCRATCH
OUTDIR holds hosted27-kernel-kit-24A446.tar, kit.json, xnu.macho, kernel.kc, kernel.kc.hashes, kernel.kc.binds.summary.
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys

WT, SRC, SCRATCH = sys.argv[1], sys.argv[2], sys.argv[3]
REF = 'release-0.1.8'
FILES = ['setup/hosted27.json',
         'app/src/test/java/com/asoft/ios/HostedKernelJobTest.java',
         'app/src/test/java/com/asoft/ios/HostedKernelKitPlanTest.java']
OLD = {
    'tar_size': 39598080, 'tar_sha': 'c98f4d1d1f1137f35159d965ad389204751cf1f97984700d6f9f26675a81a270',
    'xnu_size': 24466528, 'xnu_sha': 'a645541fa22089be0bcd1c4d1f1f76dd7cc1ef31c0de270fc50f9cde5d233ecb',
    'kc_size': 93683712, 'kc_sha': '899bd5df6771e56e56ae8a470f81446965790c34fc33fb7f1ce5d048c4554644',
    'hl_size': 2912, 'hl_sha': '1b2d510df2b02985d2b8420e7122cd8178d80ccd60ec31cdcaa3f4f1e8a30bb9',
    'sum_sha': '029a631cc26728da09f43d745219970c40808acbd441d4eea846f8fb609f6a4f',
}


def sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for c in iter(lambda: f.read(1 << 20), b''):
            h.update(c)
    return h.hexdigest()


def size(name):
    return os.path.getsize(os.path.join(SRC, name))


new = {
    'tar_size': size('hosted27-kernel-kit-24A446.tar'), 'tar_sha': sha(os.path.join(SRC, 'hosted27-kernel-kit-24A446.tar')),
    'xnu_size': size('xnu.macho'), 'xnu_sha': sha(os.path.join(SRC, 'xnu.macho')),
    'kc_size': size('kernel.kc'), 'kc_sha': sha(os.path.join(SRC, 'kernel.kc')),
    'hl_size': size('kernel.kc.hashes'), 'hl_sha': sha(os.path.join(SRC, 'kernel.kc.hashes')),
    'sum_sha': sha(os.path.join(SRC, 'kernel.kc.binds.summary')),
}
kit = json.load(open(os.path.join(SRC, 'kit.json'), encoding='utf-8'))

shutil.rmtree(SCRATCH, ignore_errors=True)
for side in ('a', 'b'):
    for f in FILES:
        p = os.path.join(SCRATCH, side, f)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        data = subprocess.run(['git', '-C', WT, 'show', f'{REF}:{f}'], check=True, capture_output=True).stdout
        with open(p, 'wb') as out:
            out.write(data)

# ---- hosted27.json: only kernelKit changes
pins = os.path.join(SCRATCH, 'b', FILES[0])
text = open(pins, encoding='utf-8', newline='').read()
doc = json.loads(text)
assert json.dumps(doc, indent=1, ensure_ascii=False) + '\n' == text, 'hosted27.json does not round trip: the diff would hold more than the pins'
seed_before = json.dumps(doc['seed'], sort_keys=True)
k = doc['kernelKit']
assert k['sha256'] == OLD['tar_sha'] and k['size'] == OLD['tar_size'], 'the branch does not pin the kit this script replaces'
assert k['result']['kernel'] == {'size': OLD['kc_size'], 'sha256': OLD['kc_sha']}
assert k['result']['hashes'] == {'size': OLD['hl_size'], 'sha256': OLD['hl_sha']}
table = {f['path']: f for f in k['files']}
assert sorted(table) == sorted(f['path'] for f in kit['files'])
changed = []
for f in kit['files']:
    t = table[f['path']]
    if (t['size'], t['sha256']) != (f['bytes'], f['sha256']):
        changed.append(f['path'])
        t['size'], t['sha256'] = f['bytes'], f['sha256']
assert changed == ['kernel/xnu.macho'], changed          # every other file of the kit is the pinned kit's
assert OLD['tar_sha'][:8] in k['url']
k['url'] = k['url'].replace(OLD['tar_sha'][:8], new['tar_sha'][:8])   # the release tag ends in the tar's SHA-256 (4e12541)
k['size'], k['sha256'] = new['tar_size'], new['tar_sha']
k['result']['kernel'] = {'size': new['kc_size'], 'sha256': new['kc_sha']}
k['result']['hashes'] = {'size': new['hl_size'], 'sha256': new['hl_sha']}
k['result']['summary'] = {'size': size('kernel.kc.binds.summary'), 'sha256': new['sum_sha']}
assert json.dumps(doc['seed'], sort_keys=True) == seed_before
with open(pins, 'w', encoding='utf-8', newline='\n') as f:
    f.write(json.dumps(doc, indent=1, ensure_ascii=False) + '\n')

# ---- the tests that repeat the pins: every old value becomes the new one, wherever it stands
pairs = [(OLD['tar_sha'], new['tar_sha']), (OLD['xnu_sha'], new['xnu_sha']), (OLD['kc_sha'], new['kc_sha']), (OLD['hl_sha'], new['hl_sha']),
         (OLD['sum_sha'], new['sum_sha']), (OLD['tar_sha'][:8], new['tar_sha'][:8]),
         (f"{OLD['tar_size']}L", f"{new['tar_size']}L"), (f"{OLD['xnu_size']}L", f"{new['xnu_size']}L"),
         (f"{OLD['kc_size']}L", f"{new['kc_size']}L")]
left = []
for f in FILES[1:]:
    p = os.path.join(SCRATCH, 'b', f)
    s = open(p, encoding='utf-8', newline='').read()
    for old, newv in pairs:
        s = s.replace(old, newv)
    for key in ('tar_sha', 'xnu_sha', 'kc_sha', 'hl_sha'):
        if OLD[key][:8] in s and OLD[key][:8] != new[key][:8]:
            left.append((f, OLD[key][:8]))
    with open(p, 'w', encoding='utf-8', newline='') as out:
        out.write(s)

diff = subprocess.run(['git', 'diff', '--no-index', '--no-color', 'a', 'b'], cwd=SCRATCH, capture_output=True).stdout.decode('utf-8')
diff = diff.replace(' a/a/', ' a/').replace(' b/b/', ' b/').replace('--- a/a/', '--- a/').replace('+++ b/b/', '+++ b/')
with open(os.path.join(SRC, 'pins.patch'), 'w', encoding='utf-8', newline='\n') as f:
    f.write(diff)
print('pins.patch: %d lines; old values left in the tests: %s' % (diff.count('\n'), left or 'none'))
for key in sorted(new):
    print('  %-9s %s -> %s' % (key, OLD.get(key), new[key]))
