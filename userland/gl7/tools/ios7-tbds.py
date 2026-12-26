#!/usr/bin/env python3
"""Make .tbd link stubs from the export tries of an iOS 7 dyld shared cache (arm64).

    ios7-tbds.py CACHE OUTDIR

Only what these stubs list can be linked against, so a symbol iOS 7 does not export fails the link.
libSystem.B.tbd carries the union of libSystem.B and the /usr/lib/system libraries it re-exports."""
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
    """Names in the image's export trie (re-exports and resolvers included)."""
    off = size = 0
    for cmd, p in c.lcs(base):
        if cmd in (0x22, 0x80000022):
            off, size = struct.unpack_from('<II', c.d, p + 40)
        elif cmd == 0x80000033:
            off, size = struct.unpack_from('<II', c.d, p + 8)
    out = []
    if not size:
        return out
    stack, seen = [(0, b'')], set()
    while stack:
        node, prefix = stack.pop()
        if node in seen:
            continue
        seen.add(node)
        term, p = uleb(c.d, off + node)
        if term:
            out.append(prefix.decode())
        p += term
        kids = c.d[p]
        p += 1
        for _ in range(kids):
            e = c.d.find(b'\0', p)
            edge = c.d[p:e]
            child, p = uleb(c.d, e + 1)
            stack.append((child, prefix + edge))
    return out


def image(c, path):
    for a, n in c.images:
        if n == path:
            return a
    raise SystemExit('no image %s in the cache' % path)


def write(out, rel, install, syms):
    path = os.path.join(out, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    syms = sorted(set(s for s in syms if not s.startswith('$ld$')))
    with open(path, 'w') as f:
        f.write("--- !tapi-tbd\ntbd-version: 4\ntargets: [ arm64-ios ]\ninstall-name: '%s'\n"
                "exports:\n  - targets: [ arm64-ios ]\n    symbols: [ %s ]\n...\n"
                % (install, ', '.join("'%s'" % s for s in syms)))
    print('%-55s %6d symbols' % (rel, len(syms)))


def main():
    cache, out = sys.argv[1], sys.argv[2]
    c = Cache(cache)
    system = []
    for a, n in c.images:
        if n.startswith('/usr/lib/system/') or n == '/usr/lib/libSystem.B.dylib':
            system += exports(c, a)
    write(out, 'usr/lib/libSystem.B.tbd', '/usr/lib/libSystem.B.dylib', system)
    write(out, 'usr/lib/libSystem.tbd', '/usr/lib/libSystem.B.dylib', system)
    for name, install in (('c++', '/usr/lib/libc++.1.dylib'), ('c++abi', '/usr/lib/libc++abi.dylib'),
                          ('objc', '/usr/lib/libobjc.A.dylib'),
                          ('z', '/usr/lib/libz.1.dylib')):
        e = exports(c, image(c, install))
        write(out, 'usr/lib/lib%s.tbd' % name, install, e)
    for fw, install in (('IOKit', '/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit'),
                        ('CoreFoundation', '/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation'),
                        ('IOSurface', '/System/Library/PrivateFrameworks/IOSurface.framework/IOSurface')):
        e = exports(c, image(c, install))
        sub = 'PrivateFrameworks' if fw == 'IOSurface' else 'Frameworks'
        write(out, 'System/Library/%s/%s.framework/%s.tbd' % (sub, fw, fw), install, e)


if __name__ == '__main__':
    main()
