#!/usr/bin/env python3
"""Apply a hosted kernel patch series to XNU the way the build does, and print the git tree id of the result.

The build (external/Droid-VM-UniXNU scripts/unixnu/patches.py) takes the board's patch_series in order
(arch series, OS profile series, device series, the hosted series), resolves every line to a file, refuses a patch
that appears twice, and applies each with `git apply` (no fuzz, no rejects) to a clone of XNU at the pin. This script
does the same without a build, for one OS profile, and then writes the patched tree into a git index and prints its tree
id, so two runs can be compared exactly (a tree id equal = every file byte for byte equal, modes included).

  kernel/check-series.py --system ios|macos --root CHECKOUT --out DIR [--hosted SERIES ...] [--skip FILE]
                         [--pristine XNU_GIT] [--external DIR]

  --system    ios: profile ios-27.0.1-24A446. macos: profile macos-27.2.1-26B131.
  --root      a checkout that has kernel/unixnu/profiles/os/PROFILE and kernel/device (the base patches come from there).
  --hosted    a hosted series file (its patch files are beside it); repeatable, in order.
              default: ROOT/kernel/patches/oneios-hosted/series
  --skip      the names build-hosted.sh leaves out of the device and hosted series (default: none; the build reads
              ROOT/kernel/unixnu/profiles/os/PROFILE/device-series-skip).
  --pristine  the XNU git repository at the pin (default: the feeds mirror of the macOS checkout's build)
  --external  the checkout's external/ folder (UniXNU forks, UniXNU-droidvm, xnu-linux-toolchain)
  --out       work folder; the tree is OUT/xnu, the applied list OUT/applied.list, the tree id OUT/tree.id
"""
import argparse, os, subprocess, sys

PROFILES = {'ios': 'ios-27.0.1-24A446', 'macos': 'macos-27.2.1-26B131', 'watchos': 'watchos-27.0.1-24A446', 'ios16': 'ios16-27.0.1-24A446'}


def run(*cmd, cwd=None, check=True, env=None):
    return subprocess.run(cmd, cwd=cwd, check=check, capture_output=True, text=True, env=env)


def read_series(path):
    for line in open(path).read().splitlines():
        entry = line.strip()
        if entry and not entry.startswith('#'):
            yield entry


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--system', required=True, choices=list(PROFILES))
    ap.add_argument('--root', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--hosted', action='append')
    ap.add_argument('--skip')
    ap.add_argument('--pristine', default='/root/asoft-macos/oneios/out/kernel-hosted-macos/unixnu/feeds/xnu-3199e8bc')
    ap.add_argument('--external', default='/root/asoft-macos/oneios/external')
    ap.add_argument('--xnu-commit', default='ac9718fb1af618d5ce8678d0dc6e8a58f252216f')
    a = ap.parse_args()
    root, out, ext = os.path.abspath(a.root), os.path.abspath(a.out), os.path.abspath(a.external)
    profile = PROFILES[a.system]
    unixnu = os.path.join(ext, 'Droid-VM-UniXNU')
    arch_root = os.path.join(unixnu, 'profiles/arch/arm64e')
    os_root = os.path.join(root, 'kernel/unixnu/profiles/os', profile)
    hosted = a.hosted or [os.path.join(root, 'kernel/patches/oneios-hosted/series')]
    skip = set()
    if a.skip:
        skip = {l.split('#')[0].strip() for l in open(a.skip)} - {''}
    gone = set()

    def resolve(series, kind):
        series = os.path.abspath(series)
        base = os.path.dirname(series)
        for entry in read_series(series):
            if entry.startswith('arch:'):
                path = os.path.join(arch_root, entry[5:])
            elif entry.startswith('../../../../external/'):
                # the device series sits two levels below the checkout in a build (out/hosted-device): external/ is the checkout's
                path = os.path.join(ext, entry[len('../../../../external/'):])
            else:
                path = os.path.join(base, entry)
            path = os.path.realpath(path)
            if kind in ('device', 'hosted') and os.path.basename(path) in skip:
                gone.add(os.path.basename(path))
                continue
            if not os.path.isfile(path):
                sys.exit(f'{series}: patch missing: {path}')
            yield path

    plan = []
    for series, kind in ([(os.path.join(arch_root, 'patches/xnu/series'), 'arch'),
                          (os.path.join(os_root, 'patches/xnu/series'), 'os'),
                          (os.path.join(root, 'kernel/device/patches/xnu-12377/series'), 'device')]
                         + [(h, 'hosted') for h in hosted]):
        for path in resolve(series, kind):
            if path in plan:
                sys.exit(f'patch appears twice in the selected series: {path}')
            plan.append(path)
    if gone != skip:
        sys.exit(f'skip entries in no series: {sorted(skip - gone)}')

    os.makedirs(out, exist_ok=True)
    tree = os.path.join(out, 'xnu')
    run('rm', '-rf', tree)
    run('git', 'clone', '--quiet', '--shared', '--no-checkout', a.pristine, tree)
    run('git', 'checkout', '--quiet', '--detach', a.xnu_commit, cwd=tree)
    n = 0
    for path in plan:
        r = run('git', 'apply', path, cwd=tree, check=False)
        if r.returncode != 0:
            sys.exit(f'FAIL {path}: {r.stderr.strip()}\n(after {n} patches)')
        n += 1
    open(os.path.join(out, 'applied.list'), 'w').write(''.join(p + '\n' for p in plan))
    env = dict(os.environ, GIT_INDEX_FILE=os.path.join(out, 'index'))
    run('rm', '-f', env['GIT_INDEX_FILE'])
    run('git', 'add', '-A', '-f', '.', cwd=tree, env=env)
    tid = run('git', 'write-tree', cwd=tree, env=env).stdout.strip()
    open(os.path.join(out, 'tree.id'), 'w').write(tid + '\n')
    print(f'{a.system}: {n} patches applied with git apply (no fuzz), {len(skip)} skipped by name; tree {tid}')


main()
