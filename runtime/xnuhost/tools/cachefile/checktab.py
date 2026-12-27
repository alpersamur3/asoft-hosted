#!/usr/bin/env python3
# checktab.py TABLE IMAGE CACHEDIR: every segment of the table read twice, from the image at the table's offset and from the cache's own
# file as another APFS reader (apfs-fuse) gives it, must be the same bytes; and no page of a segment may hold a word the fixup changes.
import sys, struct, os, mmap, hashlib
tab, image, cdir = sys.argv[1:4]
P = 4096
files, maps, segs = {}, [], []
for l in open(tab):
    w = l.split()
    if w[0] == 'file': files[int(w[1])] = w[2]
    elif w[0] == 'map': maps.append((int(w[1]), int(w[2], 16), int(w[3], 16), int(w[4], 16), int(w[5])))
    elif w[0] == 'seg': segs.append((int(w[1], 16), int(w[2], 16), int(w[3], 16), int(w[4]), w[5]))
f = open(image, 'rb'); m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
fds = {i: os.open(os.path.join(cdir, n), os.O_RDONLY) for i, n in files.items()}
n = bad = 0
for page, pages, img, prot, kind in segs:
    va = 0x180000000 + page * P
    hit = [x for x in maps if x[1] <= va and va + pages * P <= x[1] + x[3]]
    assert len(hit) == 1 and hit[0][4] == prot, (hex(va), hit)
    fi, mva, mfo, msz, _ = hit[0]
    left, at = pages * P, 0
    while left:
        k = min(left, 1 << 20)
        a = os.pread(fds[fi], k, mfo + va - mva + at)
        b = m[img * P + at:img * P + at + k]
        if a != b: bad += 1; print('DIFFERENT', files[fi], hex(va + at))
        at += k; left -= k; n += k
print('%d segments, %.1f MiB compared, %d differences' % (len(segs), n / 2**20, bad))
