#!/usr/bin/env python3
"""Pins kernel kit 001f7089 (hosted 0082) on branch sms-migrated in place of d49dee37 (try-1206-sync c77b744).
  python pins-0082.py WORKTREE KITDIR      KITDIR holds the tar, kit.json, xnu.macho, kernel.kc, kernel.kc.hashes, kernel.kc.binds.summary
"""
import hashlib, json, os, sys

WT, SRC = sys.argv[1], sys.argv[2]
FILES = ['setup/hosted27.json',
         'app/src/test/java/com/asoft/ios/HostedKernelJobTest.java',
         'app/src/test/java/com/asoft/ios/HostedKernelKitPlanTest.java']
OLD = {
    'tar_size': 39618560, 'tar_sha': 'd49dee37edfc16275b6f3d87ec65161778fe108f506c7a2f21d9416d48a3e186',
    'xnu_size': 24487144, 'xnu_sha': '3bf4a0c0d9428d1ed569e3720806f1cb762c1303e32d54c6c2d3597a850c932a',
    'kc_size': 93683712, 'kc_sha': '730f4e213d047d5854d7eb139995fde4bf77017b3726cdaf3a96319f78738c9b',
    'hl_size': 2912, 'hl_sha': '7fd7a5991f39d041a3cae517baf868a12c45743d06fa6352fe50dc45c85615c7',
    'sum_sha': '029a631cc26728da09f43d745219970c40808acbd441d4eea846f8fb609f6a4f',
}

def sha(name):
    h = hashlib.sha256()
    with open(os.path.join(SRC, name), 'rb') as f:
        for c in iter(lambda: f.read(1 << 20), b''):
            h.update(c)
    return h.hexdigest()

def size(name):
    return os.path.getsize(os.path.join(SRC, name))

TAR = 'hosted27-kernel-kit-24A446.tar'
new = {
    'tar_size': size(TAR), 'tar_sha': sha(TAR), 'xnu_size': size('xnu.macho'), 'xnu_sha': sha('xnu.macho'),
    'kc_size': size('kernel.kc'), 'kc_sha': sha('kernel.kc'), 'hl_size': size('kernel.kc.hashes'), 'hl_sha': sha('kernel.kc.hashes'),
    'sum_sha': sha('kernel.kc.binds.summary'),
}
kit = json.load(open(os.path.join(SRC, 'kit.json'), encoding='utf-8'))

pins = os.path.join(WT, FILES[0])
text = open(pins, encoding='utf-8', newline='').read()
doc = json.loads(text)
assert json.dumps(doc, indent=1, ensure_ascii=False) + '\n' == text, 'hosted27.json does not round trip'
seed_before = json.dumps(doc['seed'], sort_keys=True)
k = doc['kernelKit']
assert k['sha256'] == OLD['tar_sha'] and k['size'] == OLD['tar_size'], 'the branch does not pin d49dee37'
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
assert changed == ['kernel/xnu.macho'], changed
assert OLD['tar_sha'][:8] in k['url']
k['url'] = k['url'].replace(OLD['tar_sha'][:8], new['tar_sha'][:8])
k['size'], k['sha256'] = new['tar_size'], new['tar_sha']
k['result']['kernel'] = {'size': new['kc_size'], 'sha256': new['kc_sha']}
k['result']['hashes'] = {'size': new['hl_size'], 'sha256': new['hl_sha']}
k['result']['summary'] = {'size': size('kernel.kc.binds.summary'), 'sha256': new['sum_sha']}
assert json.dumps(doc['seed'], sort_keys=True) == seed_before
with open(pins, 'w', encoding='utf-8', newline='\n') as f:
    f.write(json.dumps(doc, indent=1, ensure_ascii=False) + '\n')

pairs = [(OLD['tar_sha'], new['tar_sha']), (OLD['xnu_sha'], new['xnu_sha']), (OLD['kc_sha'], new['kc_sha']), (OLD['hl_sha'], new['hl_sha']),
         (OLD['sum_sha'], new['sum_sha']), (OLD['tar_sha'][:8], new['tar_sha'][:8]),
         (f"{OLD['tar_size']}L", f"{new['tar_size']}L"), (f"{OLD['xnu_size']}L", f"{new['xnu_size']}L"),
         (f"{OLD['kc_size']}L", f"{new['kc_size']}L")]
left = []
for f in FILES[1:]:
    p = os.path.join(WT, f)
    s = open(p, encoding='utf-8', newline='').read()
    for old, nv in pairs:
        s = s.replace(old, nv)
    for key in ('tar_sha', 'xnu_sha', 'kc_sha', 'hl_sha'):
        if OLD[key][:8] in s and OLD[key][:8] != new[key][:8]:
            left.append((f, OLD[key][:8]))
    with open(p, 'w', encoding='utf-8', newline='') as out:
        out.write(s)
print('old values left in the tests:', left or 'none')
for key in sorted(new):
    print('  %-9s %s -> %s' % (key, OLD.get(key), new[key]))
