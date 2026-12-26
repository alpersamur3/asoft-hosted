#!/usr/bin/env python3
"""One static archive out of everything ninja links into TARGET.

    archive.py BUILDDIR TARGET OUT.a [EXTRA.o ...]

The link must use -force_load on the result: Mesa and Turnip find entrypoints through weak tables, which pull no
archive members by themselves."""
import os
import re
import shutil
import struct
import subprocess
import sys

build, target, out = sys.argv[1], sys.argv[2], os.path.abspath(sys.argv[3])
extra = [os.path.abspath(p) for p in sys.argv[4:]]

# What ld64 took for that link (its -map, written beside the target): every object and every archive member. Taking
# whole libraries instead would bring two generated copies of the same tables, which -force_load refuses.
inputs, listing = [], False
for line in open(os.path.join(build, target + '.map'), errors='replace'):
    if line.startswith('# Object files:'):
        listing = True
    elif line.startswith('# Sections:'):
        break
    elif listing:
        m = re.match(r'\[\s*\d+\] (.*?)(?:\(([^()]*)\))?$', line.rstrip('\n'))
        if m and m.group(1).endswith(('.o', '.a')):
            inputs.append((os.path.normpath(os.path.join(build, m.group(1))), m.group(2)))

stage = out[:-2] + '.objs'
shutil.rmtree(stage, ignore_errors=True)
os.makedirs(stage)
objects = []
linked = {p for p, m in inputs}
for path, member in inputs + [(e, None) for e in extra if e not in linked]:
    name = os.path.join(stage, '%04d_%s' % (len(objects), os.path.basename(member or path)))
    if member is None:
        shutil.copyfile(path, name)
    else:
        with open(name, 'wb') as f:
            subprocess.check_call(['llvm-ar-23', 'p', path, member], stdout=f, cwd=build)
        if not os.path.getsize(name):
            sys.exit('archive: no member %s in %s' % (member, path))
    objects.append(name)

if os.path.exists(out):
    os.remove(out)
subprocess.check_call(['llvm-ar-23', '--format=darwin', 'rcs', out] + objects)
print('archive: %d objects of the link -> %s' % (len(objects), out))
shutil.rmtree(stage)

# Turnip declares every Vulkan entrypoint it might have as a weak reference and tests the address: the ones it does not
# have must be NULL. A shared library leaves them to flat-namespace lookup at load time; here they are defined as absolute
# zero symbols, so the image has no undefined symbol of its own.
weak, defined = set(), set()
for line in subprocess.check_output(['llvm-nm-23', '-m', out], text=True).split('\n'):
    words = line.split()
    if not words or 'external' not in words or 'non-external' in words:
        continue
    (weak if '(undefined)' in words and 'weak' in words else set() if '(undefined)' in words else defined).add(words[-1])
system = set()
for root, _, files in os.walk(os.environ.get('A7_TBD', '/root/ios7/gl/tbd')):
    for f in files:
        system |= set(re.findall(r"'([^']+)'", open(os.path.join(root, f)).read()))
# Only Vulkan entrypoints: any other weak reference is a system function of a newer iOS, which must fail the link.
zero = sorted(n for n in weak - defined - system if re.search(r'(tu|vk|wsi)_', n))
if zero:
    source = out[:-2] + '_weak.s'
    with open(source, 'w') as f:
        for name in zero:
            f.write('.globl %s\n.private_extern %s\n%s = 0\n' % (name, name, name))
    subprocess.check_call(['clang-23', '--target=arm64-apple-ios7.0', '-c', source, '-o', source[:-2] + '.o'])
    subprocess.check_call(['llvm-ar-23', '--format=darwin', 'rs', out, source[:-2] + '.o'])
print('archive: %d weak entrypoints defined as NULL' % len(zero))

# LC_VERSION_MIN_IPHONEOS of every member: 8.0 (the compile target, see build.sh) -> 7.0.
data = bytearray(open(out, 'rb').read())
patched = 0
start = data.find(struct.pack('<II', 0xfeedfacf, 0x0100000c))
while start >= 0:
    ncmds = struct.unpack_from('<I', data, start + 16)[0]
    p = start + 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, p)
        if cmd == 0x25 and struct.unpack_from('<I', data, p + 8)[0] == 0x00080000:
            struct.pack_into('<I', data, p + 8, 0x00070000)
            patched += 1
        p += size
    start = data.find(struct.pack('<II', 0xfeedfacf, 0x0100000c), p)
open(out, 'wb').write(data)
print('archive: %d members set to iOS 7.0' % patched)
print('archive: %s, %d bytes' % (out, os.path.getsize(out)))
