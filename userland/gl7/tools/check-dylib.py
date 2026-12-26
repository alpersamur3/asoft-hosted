#!/usr/bin/env python3
"""Can iOS 7.1.2 load this arm64 dylib?

    check-dylib.py CACHE DYLIB [--export-prefix _a7gl_]

Checks the load commands (minimum version, binding format, no TLV, segment alignment, no writable+executable
segment), that every dependency is an image of the cache, that every undefined symbol is exported by the library it is
bound to (two-level namespace; libSystem with what it re-exports), and that only the API is exported."""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.environ.get('DSC7_DIR', '/mnt/d/ios7/tools'))
from dsc7 import Cache  # noqa: E402
import importlib.util  # noqa: E402

spec = importlib.util.spec_from_file_location('tbds', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'ios7-tbds.py'))
tbds = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tbds)

cache = Cache(sys.argv[1])
data = open(sys.argv[2], 'rb').read()
prefix = sys.argv[sys.argv.index('--export-prefix') + 1] if '--export-prefix' in sys.argv else '_a7gl_'
failures = []


def check(ok, what):
    print('%s  %s' % ('ok  ' if ok else 'FAIL', what))
    if not ok:
        failures.append(what)


magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<8I', data, 0)
check(magic == 0xfeedfacf and cputype == 0x0100000c and cpusubtype == 0, 'arm64, subtype 0 (no pointer authentication)')
check(filetype == 6, 'a dylib')
names = {0x25: 'LC_VERSION_MIN_IPHONEOS', 0x32: 'LC_BUILD_VERSION', 0x22: 'LC_DYLD_INFO', 0x80000022: 'LC_DYLD_INFO_ONLY',
         0x80000033: 'LC_DYLD_EXPORTS_TRIE', 0x80000034: 'LC_DYLD_CHAINED_FIXUPS'}
p, cmds, deps, symtab, minver, weakdeps = 32, [], [], None, None, []
segments, sections = [], []
for _ in range(ncmds):
    cmd, size = struct.unpack_from('<II', data, p)
    cmds.append(cmd)
    if cmd == 0x25:
        minver = struct.unpack_from('<II', data, p + 8)
    elif cmd in (0xc, 0x80000018, 0x8000001f, 0x20):
        off = struct.unpack_from('<I', data, p + 8)[0]
        name = data[p + off:data.index(b'\0', p + off)].decode()
        deps.append(name)
        if cmd == 0x80000018:
            weakdeps.append(name)
    elif cmd == 2:
        symtab = struct.unpack_from('<IIII', data, p + 8)
    elif cmd == 0x19:
        seg = data[p + 8:p + 24].rstrip(b'\0').decode()
        va, vs, fo, fs, maxp, initp, nsect = struct.unpack_from('<QQQQiiI', data, p + 24)
        segments.append((seg, va, vs, fo, fs, maxp, initp))
        for i in range(nsect):
            q = p + 72 + 80 * i
            sect = data[q:q + 16].rstrip(b'\0').decode()
            ssize = struct.unpack_from('<Q', data, q + 40)[0]
            sflags = struct.unpack_from('<I', data, q + 64)[0]
            sections.append((seg, sect, ssize, sflags))
    p += size

print('load commands: ' + ', '.join(names[c] for c in cmds if c in names))
check(minver is not None and minver[0] == 0x00070000, 'LC_VERSION_MIN_IPHONEOS 7.0')
check(0x32 not in cmds, 'no LC_BUILD_VERSION')
check(0x22 in cmds or 0x80000022 in cmds, 'LC_DYLD_INFO binding')
check(0x80000034 not in cmds and 0x80000033 not in cmds, 'no chained fixups, no export trie command')
tlv = [s for s in sections if (s[3] & 0xff) in (0x11, 0x12, 0x13, 0x14, 0x15)]
check(not tlv, 'no thread-local variable sections %s' % [s[1] for s in tlv])
check(all(va % 0x4000 == 0 and fo % 0x4000 == 0 for _, va, vs, fo, fs, _, _ in segments if vs), 'segments 16 KiB aligned')
check(not any((ip & 6) == 6 or (mp & 6) == 6 for *_, mp, ip in segments), 'no writable and executable segment')
images = {n for _, n in cache.images}
aliases = {'/usr/lib/libSystem.B.dylib', '/usr/lib/libc++.1.dylib'}
for d in deps:
    check(d in images or d in aliases, 'dependency in the cache: %s%s' % (d, ' (weak)' if d in weakdeps else ''))


def provided(path):
    if path == '/usr/lib/libSystem.B.dylib':
        out = set()
        for a, n in cache.images:
            if n == path or n.startswith('/usr/lib/system/'):
                out |= set(tbds.exports(cache, a))
        return out
    for a, n in cache.images:
        if n == path:
            return set(tbds.exports(cache, a))
    return set()


exports = {d: provided(d) for d in deps}
symoff, nsyms, stroff, _ = symtab
undefined, exported, weak = [], [], []
for i in range(nsyms):
    strx, ntype, nsect, desc, value = struct.unpack_from('<IBBHQ', data, symoff + 16 * i)
    if ntype & 0xe0:
        continue
    name = data[stroff + strx:data.index(b'\0', stroff + strx)].decode()
    if ntype & 1 and (ntype & 0xe) == 0:
        undefined.append((name, (desc >> 8) & 0xff))
        if desc & 0x40:
            weak.append(name)
    elif ntype & 1 and not ntype & 0x10:
        exported.append(name)

bad = []
for name, ordinal in undefined:
    lib = deps[ordinal - 1] if 1 <= ordinal <= len(deps) else None
    if lib is None or name not in exports[lib]:
        bad.append('%s (%s)' % (name, lib or 'ordinal %d: flat/dynamic lookup' % ordinal))
print('undefined symbols: %d, from %s' % (len(undefined), ', '.join(
    '%s %d' % (os.path.basename(d), sum(1 for _, o in undefined if o == i + 1)) for i, d in enumerate(deps))))
check(not bad, 'every undefined symbol is exported by its iOS 7 library%s' % ('' if not bad else ': ' + ', '.join(bad)))
missing_weak = [n for n, o in undefined if n in weak and not (1 <= o <= len(deps) and n in exports[deps[o - 1]])]
check(not missing_weak, 'every weak import exists on iOS 7 (weak imports: %s)' % (' '.join(weak) or 'none'))
check(bool(exported) and all(n.startswith(prefix) for n in exported), 'exports only %s*: %s' % (prefix, ' '.join(sorted(exported))))

# Rebased pointers must point into the image: a NULL that carried a rebase (the absolute-zero weak entrypoints of
# archive.py) would become the slide at load time and be called.
def uleb(p):
    r = sh = 0
    while True:
        b = data[p]
        p += 1
        r |= (b & 0x7f) << sh
        sh += 7
        if not b & 0x80:
            return r, p


rebased, p, seg, off = [], 0, 0, 0
q = 32
for _ in range(ncmds):
    cmd, size = struct.unpack_from('<II', data, q)
    if cmd in (0x22, 0x80000022):
        p, length = struct.unpack_from('<II', data, q + 8)
    q += size
end = p + length
while p < end:
    op, imm = data[p] & 0xf0, data[p] & 0x0f
    p += 1
    if op == 0x00:
        break
    elif op == 0x20:
        seg = imm
        off, p = uleb(p)
    elif op == 0x30:
        v, p = uleb(p)
        off += v
    elif op == 0x40:
        off += imm * 8
    elif op in (0x50, 0x60):
        n = imm
        if op == 0x60:
            n, p = uleb(p)
        for _ in range(n):
            rebased.append((seg, off))
            off += 8
    elif op == 0x70:
        rebased.append((seg, off))
        v, p = uleb(p)
        off += 8 + v
    elif op == 0x80:
        n, p = uleb(p)
        skip, p = uleb(p)
        for _ in range(n):
            rebased.append((seg, off))
            off += 8 + skip
low = min(va for _, va, vs, *_ in segments if vs)
high = max(va + vs for _, va, vs, *_ in segments)
outside = [(s_, o) for s_, o in rebased
           if not low <= struct.unpack_from('<Q', data, segments[s_][3] + o)[0] <= high]
nulls = [(s_, o) for s_, o in outside if struct.unpack_from('<Q', data, segments[s_][3] + o)[0] == 0]
# address 0 is this dylib's own base: a rebased 0 is legitimate only for a pointer to the mach header
check(not outside or (low == 0 and not nulls), 'all %d rebased pointers point into the image (%d outside, %d zero)'
      % (len(rebased), len(outside), len(nulls)))
zeros = sum(1 for s_, o in rebased if struct.unpack_from('<Q', data, segments[s_][3] + o)[0] == 0)
check(zeros == 0, 'no rebased pointer holds 0 (%d)' % zeros)

inits = sum(s[2] // 8 for s in sections if (s[3] & 0xff) == 9)
print('static initialisers: %d' % inits)
print('%s: %d failures' % (sys.argv[2], len(failures)))
sys.exit(1 if failures else 0)
