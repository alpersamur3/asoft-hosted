#!/usr/bin/env python3
"""tbds.py CACHE OUTDIR: .tbd link stubs of libSystem, IOKit, CoreFoundation, IOSurface, libc++, libc++abi, objc and libz, from the export tries of the
iOS 7 arm64 dyld cache (read with dsc7.py, DSC7_DIR). What iOS 7 does not export cannot be linked."""
import os
import struct
import sys

sys.path.insert(0, os.environ.get('DSC7_DIR', '/mnt/d/ios7/tools'))
from dsc7 import Cache  # noqa: E402


def uleb(d, p):
    r = s = 0
    while True:
        b = d[p]
        p += 1
        r |= (b & 0x7f) << s
        s += 7
        if not b & 0x80:
            return r, p


def exports(c, base):
    off = size = 0
    for cmd, p in c.lcs(base):
        if cmd in (0x22, 0x80000022):          # LC_DYLD_INFO: export_off at +40
            off, size = struct.unpack_from('<II', c.d, p + 40)
        elif cmd == 0x80000033:                # LC_DYLD_EXPORTS_TRIE
            off, size = struct.unpack_from('<II', c.d, p + 8)
    out, stack, seen = set(), [(0, b'')] if size else [], set()
    while stack:
        node, prefix = stack.pop()
        if node in seen:
            continue
        seen.add(node)
        term, p = uleb(c.d, off + node)
        if term:
            out.add(prefix.decode())
        p += term
        kids = c.d[p]
        p += 1
        for _ in range(kids):
            e = c.d.find(b'\0', p)
            edge = c.d[p:e]
            child, p = uleb(c.d, e + 1)
            stack.append((child, prefix + edge))
    return out


def write(out, rel, install, syms):
    path = os.path.join(out, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    names = ', '.join("'%s'" % s for s in sorted(syms) if not s.startswith('$ld$'))
    with open(path, 'w') as f:
        f.write("--- !tapi-tbd\ntbd-version: 4\ntargets: [ arm64-ios ]\ninstall-name: '%s'\n"
                "exports:\n  - targets: [ arm64-ios ]\n    symbols: [ %s ]\n...\n" % (install, names))
    print(rel, len(syms))


def main():
    c, out = Cache(sys.argv[1]), sys.argv[2]
    images = {n: a for a, n in c.images}
    system = set()
    for n, a in images.items():
        if n.startswith('/usr/lib/system/') or n == '/usr/lib/libSystem.B.dylib':
            system |= exports(c, a)
    write(out, 'usr/lib/libSystem.tbd', '/usr/lib/libSystem.B.dylib', system)
    write(out, 'usr/lib/libSystem.B.tbd', '/usr/lib/libSystem.B.dylib', system)
    for name, install in (('c++', '/usr/lib/libc++.1.dylib'), ('c++abi', '/usr/lib/libc++abi.dylib'),
                          ('objc', '/usr/lib/libobjc.A.dylib'),
                          ('z', '/usr/lib/libz.1.dylib')):   # what a7gl's Mesa objects need
        write(out, 'usr/lib/lib%s.tbd' % name, install, exports(c, images[install]))
    for name, install in (('IOKit', '/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit'),
                          ('IOSurface', '/System/Library/PrivateFrameworks/IOSurface.framework/IOSurface'),
                          ('CoreFoundation', '/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation')):
        sub = 'PrivateFrameworks' if 'PrivateFrameworks' in install else 'Frameworks'
        write(out, 'System/Library/%s/%s.framework/%s.tbd' % (sub, name, name), install, exports(c, images[install]))


if __name__ == '__main__':
    main()
