#!/usr/bin/env python3
"""The build record of the visionOS plug-in: NativeAdrenoMetal.build.json (`oneios-tool ios metal-record`, the iOS record's shape)
with what a visionOS build adds: the target's platform and minos from the Mach-O files, the visionOS cache's UUID and stubs, the
metal2vulkan-rt tree (HEAD and a hash of its diff), the Mesa patches of userland/metal/vision and the hooks file's hash.

  record.py ROOT STAGED BUNDLE OUT HOOKS TARGET EXT M2V_SRC M2V_RT_WORK
"""
import hashlib, json, os, struct, subprocess, sys
from pathlib import Path

root, staged, bundle, out, hooks, target, ext, m2v, rtwork = sys.argv[1:10]
bundle, out, ext = Path(bundle), Path(out), Path(ext)
rec_root = Path(staged).parent / 'recroot'          # a root whose external/ names the sources actually built
(rec_root / 'external').mkdir(parents=True, exist_ok=True)
for name in ('Droid-VM-UniXNU', 'NativeMetal', 'NativeAdreno', 'AdrenoPM4', 'mesa-droidvm'):
    link = rec_root / 'external' / name
    if link.is_symlink() or link.exists():
        link.unlink()
    link.symlink_to((ext / name).resolve())
link = rec_root / 'external' / 'metal2vulkan'      # the rt tree the bridge was built from
if link.is_symlink() or link.exists():
    link.unlink()
link.symlink_to(Path(m2v).resolve())
rec = out / 'NativeAdrenoMetal.build.json'
subprocess.run([os.environ['ONEIOS_TOOL'], 'ios', 'metal-record', str(rec_root), str(bundle), str(rec), hooks, target], check=True)
r = json.loads(rec.read_text())


def platform(path):
    data = open(path, 'rb').read(1 << 16)
    ncmds = struct.unpack_from('<I', data, 16)[0]
    at = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == 0x32:
            p, minos, sdk = struct.unpack_from('<III', data, at + 8)
            return {'platform': p, 'minos': '%d.%d' % (minos >> 16, minos >> 8 & 255), 'sdk': '%d.%d' % (sdk >> 16, sdk >> 8 & 255)}
    return None


for name in r['files']:
    r['files'][name].update(platform(bundle / name) or {})
git = lambda *a: subprocess.run(['git', '-C', m2v, *a], capture_output=True, text=True).stdout.strip()
sha = lambda b: hashlib.sha256(b).hexdigest()
vision = Path(__file__).resolve().parent
r['vision'] = {
    'product': 'RealityDevice14,1', 'build': '24N120', 'platform_name': 'visionOS', 'clang_target': os.environ.get('IOS_TARGET'),
    'link_sdk_version': os.environ.get('IOS_LINK_SDK'),
    'cache_uuid': json.loads(Path(hooks).read_text())['cache_uuid'],
    'hooks_sha256': sha(Path(hooks).read_bytes()),
    'metal2vulkan_rt': {'tree': m2v, 'head': git('rev-parse', 'HEAD'), 'branch': git('branch', '--show-current'),
                        'diff_sha256': sha(git('diff', 'HEAD').encode()), 'runtime_id_file': (Path(rtwork) / 'rt-id.txt').read_text().strip()},
    'rust_target_spec': 'userland/metal/vision/arm64e-apple-xros.json (build-std)',
    'mesa_patches': {p.name: sha(p.read_bytes()) for p in sorted((vision / 'mesa-patches').glob('*.patch'))},
    'sources_head': {n: subprocess.run(['git', '-C', str((ext / n).resolve()), 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
                     for n in ('Droid-VM-UniXNU', 'NativeMetal', 'NativeAdreno', 'AdrenoPM4', 'mesa-droidvm')},
    'recipe_head': subprocess.run(['git', '-C', str(vision), 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip(),
    'check': 'userland/metal/vision/macho-check.py --platform xros passed against the stubs of the 24N120 cache (NativeAdrenoMetal.check.txt)',
}
r['hooks'] = hooks.split('/userland/')[-1] if '/userland/' in hooks else hooks
rec.write_text(json.dumps(r, indent=2) + '\n')
print('vision-metal: wrote', rec)
