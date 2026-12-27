#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# mkcachetab.py IMAGE_DIR OUT [--image systemos.img] [--cache DIR/dyld_shared_cache_arm64e] [--fixpages PROGRAM --mode x1 --codemap MAP]
# Makes the table for the engine's asoft-cache-file (runtime/xnuhost/src/cachefile.c) from the user's own image set: which parts of
# the dyld shared cache's read-only mappings are plain, unchanged blocks of the image, and where. The table holds offsets, sizes and
# hashes only, no bytes of the image. It is bound to one image by the SHA-256 of the image's chunk hash list (<image>.hashes,
# what the engine checks every chunk against) and by the cache's UUID.
#
# A page is left out when the engine or the kernel changes it (textfix.h xh_textfix_word: TPIDRRO_EL0 and TPIDR_EL0 accesses), and
# put in a segment of its own kind (flag s) when it holds `svc #0x80` (rewritten only on a host with no seccomp). The pages of the
# With --fixpages (tools/cachefile/fixpages.c, built from the engine's sources) the engine's own fixup says which pages change: needed for x1=on,
# where nearly every page of code does. Runs of text under --min-run pages are left to the kernel (each would cost a task a mapping of its own).
# /chosen text fixups depend on the settings of a run: the engine cuts them itself, from the `map` lines.
import argparse, hashlib, json, os, struct, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from apfs_extents import Apfs

try:
    import numpy
except ImportError:
    numpy = None

PAGE = 4096
REGION = 0x180000000                # SHARED_REGION_BASE_ARM64: where an unslid arm64e cache begins
FIX = ((0xffffffe0, 0xd53bd060), (0xffffffe0, 0xd53bd040), (0xffffffe0, 0xd51bd040))
SVC = 0xd4001001


def scan(view):
    """(pages with a word the host's fixup changes, pages with svc #0x80), as sets of page numbers of `view`"""
    if numpy is None:
        fix, svc = set(), set()
        for p in range(len(view) // PAGE):
            for w in struct.unpack_from('<1024I', view, p * PAGE):
                if w >> 24 == 0xd5 and any(w & m == v for m, v in FIX):
                    fix.add(p)
                elif w == SVC:
                    svc.add(p)
        return fix, svc
    w = numpy.frombuffer(view, dtype='<u4')
    hit = numpy.zeros(len(w), dtype=bool)
    for m, v in FIX:
        hit |= (w & m) == v
    return set((numpy.flatnonzero(hit) // 1024).tolist()), set((numpy.flatnonzero(w == SVC) // 1024).tolist())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir')
    ap.add_argument('out')
    ap.add_argument('--image', default='systemos.img')
    ap.add_argument('--cache', default='/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e')
    ap.add_argument('--fixpages')
    ap.add_argument('--mode', default='x1')
    ap.add_argument('--codemap', default='-')
    ap.add_argument('--min-run', type=int, default=1)
    a = ap.parse_args()
    path = os.path.join(a.dir, a.image)
    manifest = json.load(open(os.path.join(a.dir, 'manifest.json')))
    entry = next(f for f in manifest['files'] if f['path'] == a.image)
    hashes = open(os.path.join(a.dir, entry['hashes']), 'rb').read()
    digest = hashlib.sha256(hashes).hexdigest()
    listed = next(f['sha256'] for f in manifest['files'] if f['path'] == entry['hashes'])
    if digest != listed:
        raise SystemExit('%s is not the list the manifest names' % entry['hashes'])
    chunk, = struct.unpack_from('<I', hashes, 8)
    fs = Apfs(path)
    folder, base = os.path.split(a.cache)
    names = dict(fs.listing(fs.lookup(folder)))
    files = [base] + sorted(n for n in names if n.startswith(base + '.') and n[len(base) + 1:][:2].isdigit())
    uuid = None
    maps, segs, notes = [], [], []
    checked = {}
    todo, fixup, small, code = [], 0, 0, 0
    for fi, name in enumerate(files):
        extents, flags, size = fs.extents(names[name])
        if not extents:
            notes.append('%s: compressed in the image: left to the kernel' % name)
            continue

        def at(off):                 # image offset of a file offset, and how much follows it in the same extent
            for lo, img, n in extents:
                if lo <= off < lo + n:
                    return img + off - lo, lo + n - off
            raise SystemExit('%s: hole at 0x%x' % (name, off))
        img, n = at(0)
        head = fs.m[img:img + 0x240]
        if head[:7] != b'dyld_v1':
            raise SystemExit('%s: not a cache file' % name)
        if fi == 0:
            uuid = head[0x58:0x68].hex()
            region, rsize, slide = struct.unpack_from('<QQQ', head, 0xe0)
            if region != REGION:
                raise SystemExit('the cache begins at 0x%x' % region)
        mo, mc = struct.unpack_from('<II', head, 0x138)
        for i in range(mc):
            i0, left = at(mo + 56 * i)
            va, sz, fo, so, ss, fl, mx, ini = struct.unpack_from('<QQQQQQII', fs.m, i0)
            maps.append((fi, va, fo, sz, ini, mx, fl, ss))
            # read-only for good (max protection without write), no slide or signing fixups, not the page dyld fills at run time
            if ss or fl & 16 or mx & 2 or ini not in (1, 5):
                continue
            if (va | sz | fo) % PAGE:
                raise SystemExit('%s: mapping %d is not page aligned' % (name, i))
            done = 0
            while done < sz:
                i1, left = at(fo + done)
                n = min(sz - done, left) & ~(PAGE - 1)
                if i1 % PAGE or not n:
                    raise SystemExit('%s: extent not page aligned' % name)
                todo.append((fi, i, va + done, i1, n, ini, not (fo + done) % 16384))
                done += n
    if a.fixpages:                   # the engine's fixup, on every run of text at once
        text = [t for t in todo if t[5] & 4]
        out = subprocess.run([a.fixpages, path, a.codemap, a.mode], check=True, stdout=subprocess.PIPE,
                             input=''.join('%x %x %d\n' % (t[3], t[4], 16 if t[6] else 4) for t in text).encode()).stdout
        nl = out.index(b'\n')
        fixup = int(out[3:nl], 16)
        said, marks_of = nl + 1, {}
        for t in text:
            marks_of[t[3]] = out[said:said + t[4] // PAGE]
            said += t[4] // PAGE
        if said != len(out):
            raise SystemExit('fixpages said %d pages, not %d' % (len(out), said))
    cssc = 0
    for fi, i, va, i1, n, ini, _ in todo:
        if not ini & 4:
            fix, svc = set(), set()
        elif a.fixpages:
            fix = {p for p, c in enumerate(marks_of[i1]) if c in b'xc'}
            cssc += marks_of[i1].count(b'c')
            svc = {p for p, c in enumerate(marks_of[i1]) if c == ord('s')}
        else:
            fix, svc = scan(memoryview(fs.m)[i1:i1 + n])
        old = checked.get((fi, i), (0, 0))
        checked[(fi, i)] = (old[0] + len(fix), old[1] + len(svc - fix))
        kind = lambda p: None if p in fix else ('s' if p in svc else '-')
        pages = n // PAGE
        code += pages if ini & 4 else 0
        p = 0
        while p < pages:             # runs of pages that stay
            if p in fix:
                p += 1
                continue
            e = p
            while e < pages and e not in fix:
                e += 1
            if ini & 4 and e - p < a.min_run:
                small += e - p
                p = e
                continue
            while p < e:             # in it, runs of one kind
                q = p + 1
                while q < e and kind(q) == kind(p):
                    q += 1
                segs.append(((va - REGION) // PAGE + p, q - p, i1 // PAGE + p, ini, kind(p)))
                p = q
    segs.sort()
    for x, y in zip(segs, segs[1:]):
        if x[0] + x[1] > y[0]:
            raise SystemExit('segments overlap')
    lines = ['asoft-cache-file 1',
             'build %s' % manifest['build'],
             'image %s' % a.image,
             'role %s' % entry['role'],
             'image-bytes %d' % entry['size'],
             'image-hashes %s' % digest,
             'cache-uuid %s' % uuid,
             'region 0x%x 0x%x 0x%x' % (region, rsize, slide)]
    lines += ['fixup %x' % fixup] if fixup else []
    lines += ['file %d %s' % (i, n) for i, n in enumerate(files)]
    lines += ['map %d 0x%x 0x%x 0x%x %d' % (m[0], m[1], m[2], m[3], m[4]) for m in maps]
    lines += ['seg %x %x %x %d %s' % s for s in segs]
    text = '\n'.join(lines) + '\n'
    text += 'end %d %s\n' % (len(segs), hashlib.sha256(text.encode()).hexdigest())
    with open(a.out, 'w', newline='\n') as f:
        f.write(text)
    x = sum(s[1] for s in segs if s[3] == 5)
    r = sum(s[1] for s in segs if s[3] == 1)
    print('build %s, cache %s, volume %s %s' % (manifest['build'], uuid, fs.name, fs.uuid))
    for n in notes:
        print('  ' + n)
    print('  %d files, %d mappings, %d segments: text %.1f MiB, read-only %.1f MiB' % (len(files), len(maps), len(segs), x / 256, r / 256))
    print('  of %d pages of text: left out because the fixup changes them: %d; in runs under %d pages: %d' % (code, sum(c[0] for c in checked.values()), a.min_run, small))
    print('  of these only for a CSSC word: %d; svc pages apart: %d' % (cssc, sum(c[1] for c in checked.values())))
    print('  pieces after a cut at every %d KiB chunk of the image: %d' % (chunk >> 10, sum((s[2] + s[1] - 1) * PAGE // chunk - s[2] * PAGE // chunk + 1 for s in segs)))
    print('  wrote %s (%d bytes, sha256 %s)' % (a.out, len(text), hashlib.sha256(text.encode()).hexdigest()))


main()
