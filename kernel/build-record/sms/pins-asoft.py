#!/usr/bin/env python3
"""Branch sms-asoft (on try-1206-sync b7cee5d): kernel kit 7b51914e (hosted 0082 + our names asoft-) in place of 8e7a90dc,
and engine asoft-names 5f28f495 (our env names ASOFT_) in place of 4a345e85.
  python -I pins-asoft.py WORKTREE KITDIR ENGINEDIR
KITDIR holds the tar, kit.json, xnu.macho, kernel.kc, kernel.kc.hashes, kernel.kc.binds.summary;
ENGINEDIR holds libxnuhost.so and liboneiosaudio.so. Run rename-ours.py app WORKTREE before this.
"""
import hashlib, json, os, sys

WT, SRC, ENG = sys.argv[1], sys.argv[2], sys.argv[3]
FILES = ['setup/hosted27.json',
         'app/src/test/java/com/asoft/ios/HostedKernelJobTest.java',
         'app/src/test/java/com/asoft/ios/HostedKernelKitPlanTest.java']
OLD = {
    'tar_size': 39618560, 'tar_sha': '8e7a90dc7d47fce8ff7ff8d7f81a3e9e04e19516775f863aa9a8e1f34abb54c7',
    'xnu_size': 24487144, 'xnu_sha': 'c53396be6103ea6c9f750ef6507156f926bce898fc14703d4b4db9c88d67f603',
    'kc_size': 93683712, 'kc_sha': '2592a7c8319d8d51912282758f776b1ae8324012ae36093bdee7a5ac0d4d0fcd',
    'hl_size': 2912, 'hl_sha': '247e8772b46c83fb45a3ee959594461b2a895fa88603d8091552a102ff4e67d9',
    'sum_sha': '029a631cc26728da09f43d745219970c40808acbd441d4eea846f8fb609f6a4f',
}


def sha(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for c in iter(lambda: f.read(1 << 20), b''):
            h.update(c)
    return h.hexdigest()


def k(name):
    return os.path.join(SRC, name)


TAR = 'hosted27-kernel-kit-24A446.tar'
new = {
    'tar_size': os.path.getsize(k(TAR)), 'tar_sha': sha(k(TAR)), 'xnu_size': os.path.getsize(k('xnu.macho')),
    'xnu_sha': sha(k('xnu.macho')), 'kc_size': os.path.getsize(k('kernel.kc')), 'kc_sha': sha(k('kernel.kc')),
    'hl_size': os.path.getsize(k('kernel.kc.hashes')), 'hl_sha': sha(k('kernel.kc.hashes')),
    'sum_sha': sha(k('kernel.kc.binds.summary')),
}
kit = json.load(open(k('kit.json'), encoding='utf-8'))

# --- setup/hosted27.json: the kernel kit, and one sentence on it in "about"
pins = os.path.join(WT, FILES[0])
text = open(pins, encoding='utf-8', newline='').read()
doc = json.loads(text)
assert json.dumps(doc, indent=1, ensure_ascii=False) + '\n' == text, 'hosted27.json does not round trip'
seed_before = json.dumps(doc['seed'], sort_keys=True)
kk = doc['kernelKit']
assert kk['sha256'] == OLD['tar_sha'] and kk['size'] == OLD['tar_size'], 'the branch does not pin 8e7a90dc'
assert kk['result']['kernel'] == {'size': OLD['kc_size'], 'sha256': OLD['kc_sha']}
assert kk['result']['hashes'] == {'size': OLD['hl_size'], 'sha256': OLD['hl_sha']}
table = {f['path']: f for f in kk['files']}
assert sorted(table) == sorted(f['path'] for f in kit['files'])
changed = []
for f in kit['files']:
    t = table[f['path']]
    if (t['size'], t['sha256']) != (f['bytes'], f['sha256']):
        changed.append(f['path'])
        t['size'], t['sha256'] = f['bytes'], f['sha256']
assert changed == ['kernel/xnu.macho'], changed
assert OLD['tar_sha'][:8] in kk['url']
kk['url'] = kk['url'].replace(OLD['tar_sha'][:8], new['tar_sha'][:8])
kk['size'], kk['sha256'] = new['tar_size'], new['tar_sha']
kk['result']['kernel'] = {'size': new['kc_size'], 'sha256': new['kc_sha']}
kk['result']['hashes'] = {'size': new['hl_size'], 'sha256': new['hl_sha']}
kk['result']['summary'] = {'size': os.path.getsize(k('kernel.kc.binds.summary')), 'sha256': new['sum_sha']}
assert json.dumps(doc['seed'], sort_keys=True) == seed_before
ANCHOR = 'The kit of 2026-12-06 (2cc01be7)'
assert doc['about'].count(ANCHOR) == 1 and '7b51914e' not in doc['about']
doc['about'] = doc['about'].replace(ANCHOR, (
    "The kit of 2026-12-07 (" + new['tar_sha'][:8] + ") adds hosted 0082 to the one of 8e7a90dc: before launchd the stand-in "
    "kernel writes Messages' kIMDPersistenceLastBuild into mobile's com.apple.imdsmsrecordstore when the seed skipped "
    "DataMigration (without it an incoming message posts no banner and no sound; asoft-messages-migrated=0 turns it off; not "
    "run on a phone when it was made), and from this kit on the boot arguments that are ours and never OneiOS's say asoft- "
    "instead of oneios- (asoft-disk-unmap, asoft-bl-zero-off, asoft-display-pipe-align, asoft-root-domain-grant, "
    "asoft-hid-buttons, asoft-baseband, the audio switches asoft-audio-*); OneiOS's own names stay (oneios-madv-reusable-skip, "
    "oneios-dyld-rw-data-const, oneios-hid-buttons-builtin, ...). " + ANCHOR), 1)
with open(pins, 'w', encoding='utf-8', newline='\n') as f:
    f.write(json.dumps(doc, indent=1, ensure_ascii=False) + '\n')

# --- the two kit tests
pairs = [(OLD['tar_sha'], new['tar_sha']), (OLD['xnu_sha'], new['xnu_sha']), (OLD['kc_sha'], new['kc_sha']),
         (OLD['hl_sha'], new['hl_sha']), (OLD['sum_sha'], new['sum_sha']), (OLD['tar_sha'][:8], new['tar_sha'][:8]),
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
print('old kit values left in the tests:', left or 'none')
for key in sorted(new):
    print('  %-9s %s -> %s' % (key, OLD.get(key), new[key]))

# --- the engine: runtime.json (hand formatted: exact replacements) and ROOTED-MODE-CREDITS.md
E_OLD = {'size': 13351680, 'sha': '4f02e8ada5fcd1b9c91046ede5a457463144611c18550fbacb4bc1c8594b3a0e',
         'commit': '4a345e857983432dfe776845e37f3279789d10c3',
         'subject': "gpu: sync-file fences without virglrenderer's export table, and gpu-fence= to choose the fence wait"}
A_OLD = {'size': 30264, 'sha': '48f9c3957ecdc9c8f0658c15cb920f25eeca15b4d3312e485c6eaf0678294442'}
E_NEW = {'size': os.path.getsize(os.path.join(ENG, 'libxnuhost.so')), 'sha': sha(os.path.join(ENG, 'libxnuhost.so')),
         'commit': open(os.path.join(ENG, 'commit.txt')).read().strip(),
         'subject': 'our env names and switches: ASOFT_/asoft- instead of ONEIOS_/oneios-'}
A_NEW = {'size': os.path.getsize(os.path.join(ENG, 'liboneiosaudio.so')), 'sha': sha(os.path.join(ENG, 'liboneiosaudio.so'))}
assert E_NEW['commit'].startswith('5f28f495'), E_NEW['commit']

rp = os.path.join(WT, 'app/src/main/assets/hosted/runtime.json')
r = open(rp, encoding='utf-8', newline='').read()
before = json.loads(r)


def one(s, old, nv):
    assert s.count(old) == 1, (old[:80], s.count(old))
    return s.replace(old, nv)


eng = before['engine']
r = one(r, '"size": %d,\n    "sha256": "%s"' % (E_OLD['size'], E_OLD['sha']), '"size": %d,\n    "sha256": "%s"' % (E_NEW['size'], E_NEW['sha']))
r = one(r, '"commit": "%s"' % E_OLD['commit'], '"commit": "%s"' % E_NEW['commit'])
r = one(r, '"subject": "%s"' % E_OLD['subject'], '"subject": "%s"' % E_NEW['subject'])
tree = eng['source']['tree']
r = one(r, json.dumps(tree, ensure_ascii=False)[1:-1], json.dumps(tree.rstrip('.') + (
    '; then 5f28f495 in a clone of the oneios-sync-all clone, /root/oneios-sms-engine/engine, branch asoft-names: the env names '
    'and switches that are ours say ASOFT_/asoft- instead of ONEIOS_/oneios- (ASOFT_PORT, ASOFT_THERMAL_HEAT(_FILE), '
    'ASOFT_THERMAL_SKIN_ON_POWER, ASOFT_AUDIO_MIC_KEEP, ASOFT_AUDIO_MIC_AHEAD_S, ASOFT_AUDIO_MEDIA_VOLUME, ASOFT_KGSL_NODE, '
    'ASOFT_DISPLAY_CPU), with kernel kit 7b51914e'), ensure_ascii=False)[1:-1])
r = one(r, json.dumps(eng['build'], ensure_ascii=False)[1:-1], json.dumps(
    'tmp-rooted-d2\\sms-engine\\e01-build.sh (the steps of D:\\asoft-android\\k2\\build-k2.sh in /root/oneios-sms-engine/engine, '
    'with a copy of the oneios-sync-all clone\'s git-ignored external/ (virglrenderer, the GPU)): make build/android/xnuhost '
    'SLIRP=/root/asoft-rootless/slirp-deps/prefix (runtime/bridges/user/deps/build-deps.sh: libffi 3.4.6, pcre2 10.44, glib 2.80.5, '
    'libslirp 4.8.0 + patch 0001, static, NDK r29 API 30), llvm-strip; two clean builds gave the same hash, and 4a345e85 built '
    'the same way gives its pinned 4f02e8ad', ensure_ascii=False)[1:-1])
r = one(r, '"size": %d,\n    "sha256": "%s"' % (A_OLD['size'], A_OLD['sha']), '"size": %d,\n    "sha256": "%s"' % (A_NEW['size'], A_NEW['sha']))
src = before['audio_helper']['source']
r = one(r, json.dumps(src, ensure_ascii=False)[1:-1], json.dumps(src.replace(
    'and 4a345e85, the same bytes as from 28fc46e2',
    'and 4a345e85 and asoft-names 5f28f495 (ASOFT_AUDIO_* instead of ONEIOS_AUDIO_*; 4a345e85 gave 48f9c395, the bytes of 28fc46e2)'),
    ensure_ascii=False)[1:-1])
after = json.loads(r)
assert after['engine']['sha256'] == E_NEW['sha'] and after['audio_helper']['sha256'] == A_NEW['sha']
for key in before:
    if key not in ('engine', 'audio_helper'):
        assert before[key] == after[key], key
open(rp, 'w', encoding='utf-8', newline='').write(r)

cp = os.path.join(WT, 'ROOTED-MODE-CREDITS.md')
c = open(cp, encoding='utf-8', newline='').read()
c = one(c, "the engine with our changes (`4a345e85` on the `oneios-sync-all` branch: 25 commits,",
        "the engine with our changes (`5f28f495` on the `asoft-names` branch: `4a345e85` of `oneios-sync-all` with our own env "
        "names saying ASOFT_ instead of ONEIOS_; `4a345e85` is 25 commits,")
c = one(c, "the sound helper's bytes are the same as from `28fc46e2`)", "the sound helper is built with the engine)")
open(cp, 'w', encoding='utf-8', newline='').write(c)
print('engine %s %d -> %s %d (%s)' % (E_OLD['sha'][:16], E_OLD['size'], E_NEW['sha'][:16], E_NEW['size'], E_NEW['commit'][:8]))
print('audio  %s %d -> %s %d' % (A_OLD['sha'][:16], A_OLD['size'], A_NEW['sha'][:16], A_NEW['size']))
