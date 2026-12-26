#!/usr/bin/env python3
"""The build record of the Mac's plug-in: NativeAdrenoMetal.build.json, in the iOS record's shape as far as it applies
(files with bytes, sha256, CDHash and LC_BUILD_VERSION; the sources' revisions), with what a macOS build has of its own:
the metal2vulkan-rt tree (HEAD and a hash of its diff), the macOS class's tree, the Mesa patches of userland/metal/macos
and Turnip's build id.

  record.py ROOT STAGED BUNDLE OUT TARGET EXT MACOS_DROIDVM M2V_SRC M2V_RT_WORK
"""
import hashlib
import json
import os
import struct
import subprocess
import sys
from pathlib import Path

root, staged, bundle, out, target, ext, droidvm, m2v, rtwork = sys.argv[1:10]
bundle, out, ext, staged = Path(bundle), Path(out), Path(ext), Path(staged)
sha = lambda b: hashlib.sha256(b).hexdigest()
head = lambda p: subprocess.run(['git', '-C', str(Path(p).resolve()), 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()


def platform(data):
    ncmds = struct.unpack_from('<I', data, 16)[0]
    at = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == 0x32:
            p, minos, sdk = struct.unpack_from('<III', data, at + 8)
            return {'platform': p, 'minos': '%d.%d' % (minos >> 16, minos >> 8 & 255), 'sdk': '%d.%d' % (sdk >> 16, sdk >> 8 & 255)}
        at += size
    return {}


def signature(path):
    text = subprocess.run(['codesign', '--display', '--verbose=4', str(path)], capture_output=True, text=True).stderr
    pick = lambda key: next((line.split('=', 1)[1] for line in text.splitlines() if line.startswith(key + '=')), None)
    return {'cdhash': pick('CDHash'), 'page_size': int(pick('Page size') or 0), 'identifier': pick('Identifier')}


files = {}
for name in ('NativeAdrenoMetal', 'libvulkan_freedreno.dylib', 'Info.plist'):
    data = (bundle / name).read_bytes()
    entry = {'bytes': len(data), 'sha256': sha(data)}
    if name != 'Info.plist':
        entry.update(signature(bundle / name))
        entry.update(platform(data))
        if not entry.get('cdhash') or entry.get('page_size') != 4096:
            sys.exit(f'macos-metal: {name} has no signature with 4 KiB pages')
    files[name] = entry
git = lambda *a: subprocess.run(['git', '-C', m2v, *a], capture_output=True, text=True).stdout.strip()
here = Path(__file__).resolve().parent
tu_id = staged / 'build/mesa-tu-ios27/oneios-tu-build-id.txt'
record = {
    'bundle': 'NativeAdrenoMetal.bundle',
    'target': target,
    'runtime': 'rt',
    'clang_target': os.environ.get('IOS_TARGET'),
    'deployment_target': os.environ.get('IOS_MIN'),
    'sdk': {'path': os.environ.get('IOS_SDK'), 'version': os.environ.get('IOS_SDK_VERSION')},
    'stubs': os.environ.get('IOS_TBD'),
    'files': files,
    'cdhashes': sorted(f['cdhash'] for f in files.values() if f.get('cdhash')),
    'turnip_build_id': tu_id.read_text().strip() if tu_id.is_file() else None,
    'metal2vulkan_rt': {'tree': m2v, 'head': git('rev-parse', 'HEAD'), 'diff_sha256': sha(git('diff', 'HEAD').encode()),
                        'runtime_id_file': (Path(rtwork) / 'rt-id.txt').read_text().strip()},
    'rust_target': 'arm64e-apple-darwin (build-std)',
    'macos_class': {'tree': droidvm, 'head': head(droidvm),
                    'sha256': sha((Path(droidvm) / 'overlay/metal/NativeAdrenoMetalPlugin.mm').read_bytes())},
    'mesa_patches': {p.name: sha(p.read_bytes()) for p in sorted((here / 'mesa-patches').glob('*.patch'))},
    'mesa_patch_list': json.loads((staged / 'scripts/data/adreno-compiler-inputs.json').read_text())['patches'],
    'sources_head': {n: head(ext / n) for n in ('Droid-VM-UniXNU', 'NativeMetal', 'NativeAdreno', 'AdrenoPM4', 'mesa-droidvm')},
    'recipe_head': head(here),
    'check': 'userland/metal/macos/macho-check.py --platform macos passed against the stubs of the 26B131 cache (NativeAdrenoMetal.check.txt)',
}
(out / 'NativeAdrenoMetal.build.json').write_text(json.dumps(record, indent=2) + '\n')
print('macos-metal: built for', target)
for name, f in files.items():
    if f.get('cdhash'):
        print(f'macos-metal:   {name}: {f["bytes"]} bytes, CDHash {f["cdhash"]} (platform {f.get("platform")}, minos {f.get("minos")})')
print('macos-metal: wrote', out / 'NativeAdrenoMetal.build.json')
