# SPDX-License-Identifier: MIT
# Read-only APFS reader for one purpose: where the blocks of a file are in a raw container image (no Apple code, no write).
# Written from Apple's published "Apple File System Reference". Container -> volume -> path -> [(file offset, image offset, length)].
import mmap, struct

MASK = 0x0fffffffffffffff
LEN = 0x00ffffffffffffff


class Apfs:
    def __init__(self, path, volume=0):
        self.f = open(path, 'rb')
        self.m = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        if self.m[32:36] != b'NXSB':
            raise SystemExit('%s: not an APFS container' % path)
        self.bs = struct.unpack_from('<I', self.m, 36)[0]
        desc_blocks, = struct.unpack_from('<I', self.m, 104)
        desc_base, = struct.unpack_from('<Q', self.m, 112)
        best = (struct.unpack_from('<Q', self.m, 16)[0], 0)
        for i in range(desc_blocks & 0x7fffffff):                # the newest checkpoint's superblock
            at = (desc_base + i) * self.bs
            if self.m[at + 32:at + 36] == b'NXSB' and self.sum_ok(at):
                best = max(best, (struct.unpack_from('<Q', self.m, at + 16)[0], at))
        nx = best[1]
        self.xid = best[0]
        omap, = struct.unpack_from('<Q', self.m, nx + 160)
        fs_oid, = struct.unpack_from('<Q', self.m, nx + 184 + 8 * volume)
        apsb = self.omap(omap, fs_oid) * self.bs
        if self.m[apsb + 32:apsb + 36] != b'APSB':
            raise SystemExit('no volume %d' % volume)
        self.incompat, = struct.unpack_from('<Q', self.m, apsb + 56)
        self.root_type, = struct.unpack_from('<I', self.m, apsb + 116)
        self.vol_omap, self.root = struct.unpack_from('<QQ', self.m, apsb + 128)
        self.uuid = self.m[apsb + 240:apsb + 256].hex()
        self.name = self.m[apsb + 704:apsb + 960].split(b'\0')[0].decode()
        self.fext, self.fext_type = struct.unpack_from('<QI', self.m, apsb + 1032)
        self.sealed = bool(self.incompat & 0x20)
        self.hashed_names = bool(self.incompat & 0x9)            # case- or normalization-insensitive: a hash in the name key

    def sum_ok(self, at):                                        # Fletcher 64 over the block, as every APFS object has it
        want, = struct.unpack_from('<Q', self.m, at)
        lo = hi = 0
        for w in struct.unpack_from('<%dI' % ((self.bs - 8) // 4), self.m, at + 8):
            lo = (lo + w) % 0xffffffff
            hi = (hi + lo) % 0xffffffff
        a = 0xffffffff - (lo + hi) % 0xffffffff
        return (0xffffffff - (lo + a) % 0xffffffff) << 32 | a == want

    # ---- B-tree nodes: (key bytes, value bytes) in order
    def node(self, paddr):
        at = paddr * self.bs
        flags, level, nkeys, toff, tlen = struct.unpack_from('<HHIHH', self.m, at + 32)
        toc = at + 56 + toff
        keys = toc + tlen
        end = at + self.bs - (40 if flags & 1 else 0)
        out = []
        for i in range(nkeys):
            if flags & 4:
                k, v = struct.unpack_from('<HH', self.m, toc + 4 * i)
                kl, vl = 16, 16
            else:
                k, kl, v, vl = struct.unpack_from('<HHHH', self.m, toc + 8 * i)
            out.append((self.m[keys + k:keys + k + kl], self.m[end - v:end - v + vl]))
        return flags, level, out

    def omap(self, omap_oid, oid):
        tree, = struct.unpack_from('<Q', self.m, omap_oid * self.bs + 48)
        while True:
            flags, level, kv = self.node(tree)
            pick = None
            for k, v in kv:
                o, x = struct.unpack_from('<QQ', k)
                if o < oid or (o == oid and x <= self.xid):
                    pick = (o, v)
                else:
                    break
            if pick is None:
                raise KeyError(oid)
            if level == 0:
                if pick[0] != oid:
                    raise KeyError(oid)
                return struct.unpack_from('<IIQ', pick[1])[2]
            tree, = struct.unpack_from('<Q', pick[1])

    def child(self, oid, tree_type):
        # OBJ_PHYSICAL 0x40000000: the oid is the block; else it is virtual, through the volume's object map
        return oid if tree_type & 0xc0000000 == 0x40000000 else self.omap(self.vol_omap, oid)

    # every record whose key (as `rank` orders it) is in [lo, hi]
    def records(self, root, tree_type, rank, lo, hi):
        def walk(paddr):
            flags, level, kv = self.node(paddr)
            if level == 0:
                for k, v in kv:
                    if lo <= rank(k) <= hi:
                        yield k, v
                return
            for i, (k, v) in enumerate(kv):
                if rank(k) > hi:
                    break
                if i + 1 < len(kv) and rank(kv[i + 1][0]) < lo:
                    continue
                oid, = struct.unpack_from('<Q', v)
                # a hashed (sealed) tree in the object map counts its nodes from the root's identifier
                yield from walk(self.child(oid + root if flags & 8 and tree_type & 0xc0000000 != 0x40000000 else oid, tree_type))
        yield from walk(self.child(root, tree_type))

    @staticmethod
    def rank(k):
        h, = struct.unpack_from('<Q', k)
        return h & MASK, h >> 60

    def listing(self, dir_id):
        for k, v in self.records(self.root, self.root_type, self.rank, (dir_id, 9), (dir_id, 9)):
            n = k[12:] if self.hashed_names else k[10:]
            yield n.split(b'\0')[0].decode(), struct.unpack_from('<Q', v)[0]

    def lookup(self, path):
        at = 2                                                   # the root directory's inode
        for part in path.strip('/').split('/'):
            at = dict(self.listing(at))[part]
        return at

    def inode(self, ino):
        for k, v in self.records(self.root, self.root_type, self.rank, (ino, 3), (ino, 3)):
            private, = struct.unpack_from('<Q', v, 8)
            flags, = struct.unpack_from('<I', v, 68)             # bsd_flags
            size = None
            n, used = struct.unpack_from('<HH', v, 92)           # extended fields: the data stream's size
            at = 96 + 4 * n
            for i in range(n):
                t, fl, sz = struct.unpack_from('<BBH', v, 96 + 4 * i)
                if t == 8:
                    size, = struct.unpack_from('<Q', v, at)
                at += (sz + 7) & ~7
            return private, flags, size
        raise KeyError(ino)

    def extents(self, ino):
        private, flags, size = self.inode(ino)
        out = []
        if self.sealed:
            rank = lambda k: struct.unpack_from('<QQ', k)
            recs = self.records(self.fext, self.fext_type, rank, (private, 0), (private, MASK))
        else:
            recs = self.records(self.root, self.root_type, self.rank, (private, 8), (private, 8))
        for k, v in recs:
            logical, = struct.unpack_from('<Q', k, 8)
            length, phys = struct.unpack_from('<QQ', v)
            if phys:
                out.append((logical, phys * self.bs, length & LEN))
        out.sort()
        return out, flags, size
