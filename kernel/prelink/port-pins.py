#!/usr/bin/env python3
"""port-pins: carry reviewed kernelcache pins from one build to another.

  port-pins.py map    --old KC --new KC --repo CHECKOUT --out DIR [--report FILE]
  port-pins.py test   --old KC --new KC [--hide 0.1] [--seed 1]

Every old address gets a new one only with a stated reason: the function's instructions with address
fields masked (unique in its fileset entry), or independent evidence (calls and references of matched
functions, the import slots of a kext, vtable slots by class name and discriminator, link order).
One strong source or two agreeing weak ones; anything else goes to the unresolved list.
Reads Apple's kernelcaches in place; writes addresses, names and hashes only.  Python 3 stdlib.
"""
import argparse, collections, difflib, hashlib, json, os, pickle, random, re, struct, sys
from bisect import bisect_right

u32 = struct.Struct('<I').unpack_from
u64 = struct.Struct('<Q').unpack_from


class Cache:
    def __init__(self, path):
        self.path = path
        self.d = d = open(path, 'rb').read()
        self.sha = hashlib.sha256(d).hexdigest()
        self.entries, self.segs, fix = {}, [], None
        off = 32
        for _ in range(u32(d, 16)[0]):
            c, s = u32(d, off)[0], u32(d, off + 4)[0]
            if c == 0x80000035:
                fo, sid = u64(d, off + 16)[0], u32(d, off + 24)[0]
                self.entries[d[off + sid:off + s].split(b'\0')[0].decode()] = fo
            elif c == 0x19:
                va, vs, fo, fs = struct.unpack_from('<QQQQ', d, off + 24)
                self.segs.append((va, fs, fo))
            elif c == 0x80000034:
                fix = u32(d, off + 8)[0]
            off += s
        self.segs.sort()
        self.base = min(v for v, fs, fo in self.segs if fo == 0 and fs)
        self.fix = self._fixups(fix)
        self.sections = []          # (va, end, entry, "seg,sect")
        self.funcs = {}             # start -> (entry, end)
        self.order = {}             # entry -> [start...]
        for name, at in self.entries.items():
            self._entry(name, at)
        self.sections.sort()
        self.secva = [s[0] for s in self.sections]
        self.starts = sorted(self.funcs)

    def off(self, va, n=1):
        for v, fs, fo in self.segs:
            if v <= va and va + n <= v + fs:
                return fo + va - v
        return None

    def read(self, va, n):
        o = self.off(va, n)
        return None if o is None else self.d[o:o + n]

    def _fixups(self, at):
        d, res = self.d, {}
        table = at + u32(d, at + 4)[0]
        for i in range(u32(d, table)[0]):
            rel = u32(d, table + 4 + 4 * i)[0]
            if not rel:
                continue
            a = table + rel
            page, fmt = struct.unpack_from('<HH', d, a + 4)
            segoff = u64(d, a + 8)[0]
            pages = struct.unpack_from('<H', d, a + 20)[0]
            if fmt != 8:
                raise SystemExit('unsupported chained format %d' % fmt)
            for p in range(pages):
                st = struct.unpack_from('<H', d, a + 22 + 2 * p)[0]
                if st == 0xffff:
                    continue
                site = self.base + segoff + p * page + st
                f = self.off(site, 8)
                while True:
                    v = u64(d, f)[0]
                    auth = v >> 63
                    res[site] = (self.base + (v & 0x3fffffff), (v >> 32) & 0xffff if auth else None,
                                 (v >> 49) & 3 if auth else None, (v >> 48) & 1 if auth else 0)
                    step = (v >> 51) & 0xfff
                    if not step:
                        break
                    site += step * 4
                    f += step * 4
        return res

    def _entry(self, name, at):
        d = self.d
        off = at + 32
        text = None
        code, fstarts = [], None
        for _ in range(u32(d, at + 16)[0]):
            c, s = u32(d, off)[0], u32(d, off + 4)[0]
            if c == 0x19:
                seg = d[off + 8:off + 24].rstrip(b'\0').decode()
                if seg == '__TEXT':
                    text = u64(d, off + 24)[0]
                for k in range(u32(d, off + 64)[0]):
                    q = off + 72 + 80 * k
                    sect = d[q:q + 16].rstrip(b'\0').decode()
                    va, size = u64(d, q + 32)[0], u64(d, q + 40)[0]
                    if size and seg != '__LINKEDIT':
                        self.sections.append((va, va + size, name, seg + ',' + sect))
                        if seg in ('__TEXT_EXEC', '__TEXT_BOOT_EXEC', '__KLD', '__LAST') and sect != '__last':
                            code.append((va, va + size, sect))
            elif c == 0x26:
                fstarts = (u32(d, off + 8)[0], u32(d, off + 12)[0])
            off += s
        starts = []
        if fstarts:
            p, end = fstarts[0], fstarts[0] + fstarts[1]
            a = text
            while p < end:
                v = sh = 0
                while True:
                    b = d[p]
                    p += 1
                    v |= (b & 0x7f) << sh
                    sh += 7
                    if not b & 0x80:
                        break
                if not v:
                    break
                a += v
                starts.append(a)
        starts = set(starts)
        for lo, hi, sect in code:
            if sect == '__auth_stubs':
                starts.update(range(lo, hi, 16))
            else:
                starts.add(lo)
        order = []
        for lo, hi, sect in sorted(code):
            ss = sorted(x for x in starts if lo <= x < hi)
            for i, x in enumerate(ss):
                self.funcs[x] = (name, ss[i + 1] if i + 1 < len(ss) else hi)
                order.append(x)
        self.order[name] = order

    def section(self, va):
        i = bisect_right(self.secva, va) - 1
        if i >= 0 and va < self.sections[i][1]:
            return self.sections[i]
        return None

    def func_of(self, va):
        i = bisect_right(self.starts, va) - 1
        if i >= 0 and va < self.funcs[self.starts[i]][1]:
            return self.starts[i]
        return None

    def cstring(self, va):
        s = self.section(va)
        if not s or not (s[3].endswith(',__cstring') or s[3].endswith(',__os_log')):
            return None
        o = self.off(va)
        e = self.d.find(b'\0', o, o + 4096)
        return self.d[o:e] if e > o else None


def sx(v, bits):
    return v - (1 << bits) if v >> (bits - 1) else v


NOP = 0xd503201f


def tokens(c, start, end):
    """(tokens, refs): address fields masked; refs = [(token index, kind, target)] in order."""
    o = c.off(start, end - start)
    if o is None:
        return (), []
    words = struct.unpack_from('<%dI' % ((end - start) // 4), c.d, o)
    toks, refs, pages = [], [], {}
    n = len(words)
    # trailing padding
    while n and words[n - 1] in (0, NOP):
        n -= 1
    for i in range(n):
        w = words[i]
        pc = start + 4 * i
        rd = w & 31
        rn = (w >> 5) & 31
        if w == NOP:
            # linker relaxation puts a nop beside adr / ldr-literal
            prev = words[i - 1] if i else 0
            nxt = words[i + 1] if i + 1 < n else 0
            if any((x & 0x9f000000) == 0x10000000 or (x & 0xbf000000) in (0x18000000, 0x98000000) for x in (prev, nxt)):
                continue
        if w & 0x7c000000 == 0x14000000:
            t = pc + 4 * sx(w & 0x3ffffff, 26)
            if start <= t < end:
                toks.append(w)
            else:
                refs.append((len(toks), 'call', t))
                toks.append(w & 0xfc000000)
            continue
        if w & 0x9f000000 == 0x90000000:
            pages[rd] = (pc & ~4095) + (sx(((w >> 5) & 0x7ffff) << 2 | (w >> 29) & 3, 21) << 12)
            toks.append(0x90000000 | rd)
            continue
        if w & 0x9f000000 == 0x10000000:
            t = pc + sx(((w >> 5) & 0x7ffff) << 2 | (w >> 29) & 3, 21)
            toks.append(0x90000000 | rd)
            refs.append((len(toks), 'addr', t))
            toks.append(0x91000000 | rd << 5 | rd)
            pages.pop(rd, None)
            continue
        if w & 0xbf000000 in (0x18000000, 0x98000000):
            t = pc + 4 * sx((w >> 5) & 0x7ffff, 19)
            toks.append(0x90000000 | rd)
            refs.append((len(toks), 'addr', t))
            base = 0xb9800000 if w >> 24 == 0x98 else (0xf9400000 if w & 0x40000000 else 0xb9400000)
            toks.append(base | rd << 5 | rd)
            continue
        if w & 0x7f800000 == 0x11000000 and w >> 31 and rn in pages:
            imm = (w >> 10) & 0xfff
            if w & 0x400000:
                imm <<= 12
            refs.append((len(toks), 'addr', pages[rn] + imm))
            toks.append(w & 0xffc003ff)
            pages.pop(rd, None)
            continue
        if w & 0x3b000000 == 0x39000000 and rn in pages:
            size = w >> 30
            if w & 0x04800000 == 0x04800000:
                size = 4
            refs.append((len(toks), 'addr', pages[rn] + (((w >> 10) & 0xfff) << size)))
            toks.append(w & 0xffc003ff)
            if w & 0x00c00000 and not w & 0x04000000:
                pages.pop(rd, None)
            continue
        if w & 0xff000010 == 0x54000000 or w & 0x7e000000 == 0x34000000:
            t = pc + 4 * sx((w >> 5) & 0x7ffff, 19)
            toks.append(w if start <= t < end else w & 0xff00001f)
            continue
        if w & 0x7e000000 == 0x36000000:
            t = pc + 4 * sx((w >> 5) & 0x3fff, 14)
            toks.append(w if start <= t < end else w & 0xfff8001f)
            continue
        toks.append(w)
        # the destination of a data-processing or load instruction no longer holds a page
        if rd in pages and (w & 0x3a400000) != 0x28000000:
            if (w & 0x0e000000) != 0x08000000 or w & 0x00400000:
                pages.pop(rd, None)
    return tuple(toks), refs


def loose_word(w):
    """w with the immediates that move with a layout or a source line cleared."""
    if w & 0x3b000000 == 0x39000000:            # ldr/str unsigned offset
        return w & 0xffc003ff
    if w & 0x1f800000 == 0x11000000:            # add/sub immediate
        return w & 0xffc003ff
    if w & 0x1f800000 == 0x12800000:            # movn/movz/movk
        if w & 0x7f800000 == 0x72800000 and (w >> 21) & 3 == 3:   # movk lsl #48: a PAC discriminator
            return w
        return w & 0xffe0001f
    if w & 0x3a000000 == 0x28000000:            # ldp/stp
        return w & 0xffc07fff
    if w & 0x3b200000 == 0x38000000:            # ldur/stur, pre/post index
        return w & 0xffe00fff
    return w


class Side:
    def __init__(self, c):
        self.c = c
        self.tok, self.refs, self.key, self.loose, self.lkey = {}, {}, {}, {}, {}
        for f, (entry, end) in c.funcs.items():
            t, r = tokens(c, f, end)
            self.tok[f], self.refs[f] = t, r
            strs = tuple(s for s in (c.cstring(x) for _, k, x in r if k == 'addr') if s)
            self.key[f] = hash((t, strs))
            self.loose[f] = hash(tuple(map(loose_word, t)))
            self.lkey[f] = hash((self.loose[f], strs))
        self.index = {f: i for entry, l in c.order.items() for i, f in enumerate(l)}
        self.vtables = self._vtables()

    def _vtables(self):
        """class name -> (vtable base, [(slot site, target, diversity)]), per entry."""
        c = self.c
        getters = {}
        metas = {}
        for f, refs in self.refs.items():
            # a static initializer: x0 = metaclass, x1 = name, then a call
            t = self.tok[f]
            for idx, kind, x in refs:
                if kind != 'addr' or t[idx] & 31 != 1:
                    continue
                name = c.cstring(x)
                if not name or not re.fullmatch(rb'[A-Za-z_][A-Za-z0-9_:]{2,}', name):
                    continue
                meta = None
                for j, k2, x2 in refs:
                    if k2 == 'addr' and idx - 6 <= j < idx + 2 and j != idx and t[j] & 31 == 0:
                        meta = x2
                if meta is not None and any(k3 == 'call' and idx < j3 <= idx + 9 for j3, k3, _ in refs):
                    s = c.section(meta)
                    if s and s[3].startswith('__DATA'):
                        metas.setdefault(meta, name.decode())
        for f, refs in self.refs.items():
            t = self.tok[f]
            if len(refs) == 1 and refs[0][1] == 'addr' and refs[0][2] in metas and t[-1] == 0xd65f03c0 and len(t) <= 4:
                getters[f] = refs[0][2]
        out, self.meta_name = {}, metas
        for site, fx in c.fix.items():
            g = fx[0]
            if g in getters:
                base = site - 16 - 56
                if base in c.fix or base + 8 in c.fix or base + 16 not in c.fix:
                    continue
                s = c.section(base)
                if not s:
                    continue
                slots, a = [], base + 16
                while a in c.fix:
                    slots.append((a, c.fix[a][0], c.fix[a][1]))
                    a += 8
                k = (s[2], metas[getters[g]])
                out[k] = None if k in out else (base, slots, getters[g])
        return {k: v for k, v in out.items() if v}


class Matcher:
    STRONG = ('exact', 'vtable', 'slot', 'class', 'string')

    def __init__(self, a, b, hidden=frozenset(), cache=None):
        self.a, self.b = a, b
        self.hidden = hidden
        self.fm = {}        # old func -> (new func, reasons, changed)
        self.dm = {}        # old data -> (new data, reasons)
        self.fcand = {}
        self.dcand = {}
        self.conflicts = {}
        stamp = (a.c.sha, b.c.sha, hashlib.sha256(open(__file__, 'rb').read().split(b'class Pointers')[0]).hexdigest())
        if cache and os.path.exists(cache):
            with open(cache, 'rb') as f:
                got = pickle.load(f)
            if got[0] == stamp:
                _, self.fm, self.dm, self.conflicts = got
                self.fcand, self.dcand = self.votes()
                print('  matching read from %s' % cache, file=sys.stderr)
                return
        self.run()
        if cache:
            with open(cache, 'wb') as f:
                pickle.dump((stamp, self.fm, self.dm, self.conflicts), f, 4)

    def exact_anchors(self):
        a, b = self.a, self.b
        out = {}
        label = {}
        for entry, olds in a.c.order.items():
            news = b.c.order.get(entry, [])
            for keys_a, keys_b, how, least in ((a.key, b.key, 'exact', 6), (a.tok, b.tok, 'exact', 6),
                                               (a.lkey, b.lkey, 'exact-imm', 12)):
                ca, cb = collections.defaultdict(list), collections.defaultdict(list)
                for f in olds:
                    ca[keys_a[f]].append(f)
                for f in news:
                    cb[keys_b[f]].append(f)
                for k, l in ca.items():
                    m = cb.get(k)
                    if m and len(l) == 1 and len(m) == 1 and len(a.tok[l[0]]) >= least:
                        if l[0] not in out:
                            out[l[0]], label[l[0]] = m[0], how
        inv = collections.Counter(out.values())
        return {f: (g, label[f]) for f, g in out.items() if inv[g] == 1}

    def aligned_refs(self, f, g):
        """pairs (kind, old target, new target) of two functions held to be the same."""
        a, b = self.a, self.b
        ta, tb = a.tok[f], b.tok[g]
        rb = {i: (k, x) for i, k, x in b.refs[g]}
        if ta == tb:
            for i, k, x in a.refs[f]:
                y = rb.get(i)
                if y and y[0] == k:
                    yield k, x, y[1]
            return
        sm = difflib.SequenceMatcher(None, [loose_word(w) for w in ta], [loose_word(w) for w in tb], autojunk=False)
        where = {}
        for i, j, n in sm.get_matching_blocks():
            if n >= 4:
                for d in range(n):
                    where[i + d] = j + d
        for i, k, x in a.refs[f]:
            j = where.get(i)
            if j is not None and j in rb and rb[j][0] == k:
                yield k, x, rb[j][1]

    def votes(self):
        """(code votes, data votes): old -> new -> {source kind -> set of witnesses}."""
        a, b = self.a, self.b
        code = collections.defaultdict(lambda: collections.defaultdict(lambda: collections.defaultdict(set)))
        data = collections.defaultdict(lambda: collections.defaultdict(lambda: collections.defaultdict(set)))
        for f, (g, why, changed) in self.fm.items():
            src = 'near' if changed else 'ref'
            for k, x, y in self.aligned_refs(f, g):
                if x in a.c.funcs:
                    if y in b.c.funcs:
                        code[x][y][src].add(f)
                else:
                    data[x][y][src].add(f)
        # function pointers and variables held in mapped data: GOT slots, pointer variables
        for x, (y, why) in self.dm.items():
            fa, fb = a.c.fix.get(x), b.c.fix.get(y)
            if fa and fb and fa[1:] == fb[1:]:
                s = a.c.section(x)
                kind = 'slot' if s and s[3].endswith(('got',)) else 'ptr'
                t = code if fa[0] in a.c.funcs else data
                if (fb[0] in b.c.funcs) == (fa[0] in a.c.funcs):
                    t[fa[0]][fb[0]][kind].add(x)
        # metaclass objects by the class name their static initializer registers
        na = collections.Counter(a.meta_name.values())
        nb = collections.Counter(b.meta_name.values())
        new_meta = {n: x for x, n in b.meta_name.items() if nb[n] == 1}
        for x, n in a.meta_name.items():
            if na[n] == 1 and n in new_meta:
                data[x][new_meta[n]]['class'].add(n)
        # vtables by class name, slot by slot
        for k, (base, slots, meta) in a.vtables.items():
            other = b.vtables.get(k)
            if not other:
                continue
            nbase, nslots, nmeta = other
            data[base][nbase]['class'].add(k)
            data[meta][nmeta]['class'].add(k)
            data[base + 16][nbase + 16]['class'].add(k)
            for i, j in align_slots(slots, nslots):
                x, y = slots[i][1], nslots[j][1]
                if (x in a.c.funcs) and (y in b.c.funcs):
                    code[x][y]['vtable'].add(slots[i][0])
                data[slots[i][0]][nslots[j][0]]['class'].add(k)
        return code, data

    def order_votes(self):
        """link order: unmatched functions between two matched neighbours, aligned by their instructions."""
        a, b = self.a, self.b
        out = {}
        for entry, olds in a.c.order.items():
            news = b.c.order.get(entry, [])
            anchors = [(i, b.index[self.fm[f][0]]) for i, f in enumerate(olds)
                       if f in self.fm and b.c.funcs[self.fm[f][0]][0] == entry]
            keep = lis(anchors)
            keep = [(-1, -1)] + keep + [(len(olds), len(news))]
            for (i0, j0), (i1, j1) in zip(keep, keep[1:]):
                l, m = olds[i0 + 1:i1], news[j0 + 1:j1]
                if not l or not m or len(l) > 3000 or len(m) > 3000:
                    continue
                sm = difflib.SequenceMatcher(None, [hash(a.tok[f]) for f in l], [hash(b.tok[f]) for f in m], autojunk=False)
                for tag, p, q, r, s in sm.get_opcodes():
                    if tag == 'equal':
                        for d in range(q - p):
                            out[l[p + d]] = (m[r + d], 'order')
                    elif tag == 'replace' and q - p == s - r:
                        for d in range(q - p):
                            out[l[p + d]] = (m[r + d], 'slot-order')
        return out

    def similarity(self, f, g):
        return difflib.SequenceMatcher(None, [loose_word(w) for w in self.a.tok[f]],
                                       [loose_word(w) for w in self.b.tok[g]], autojunk=False).ratio()

    def decide(self, x, cands, is_code):
        """cands: new -> {kind -> witnesses}.  -> (new, reasons) or None."""
        def score(kinds):
            strong = independent = 0
            for k, w in kinds.items():
                independent += 1
                if k in self.STRONG or (k == 'ref' and len(w) >= 2) or (k == 'ptr' and len(w) >= 2):
                    strong += 1
            if kinds.get('ref') and len(kinds['ref']) >= 2:
                independent += 1
            return strong, independent
        ranked = sorted(((score(k), y) for y, k in cands.items()), reverse=True)
        (strong, indep), y = ranked[0]
        if not (strong or indep >= 2):
            return None
        total = sum(len(w) for k, w in cands[y].items())
        for (s2, i2), y2 in ranked[1:]:
            other = sum(len(w) for w in cands[y2].values())
            # a rival is ignored only when it is weak and far outnumbered
            if s2 or i2 >= 2 or other * 4 > total:
                return None
        return y, '+'.join('%s:%d' % (k, len(w)) for k, w in sorted(cands[y].items()))

    def run(self):
        a, b = self.a, self.b
        for f, (g, how) in self.exact_anchors().items():
            if f not in self.hidden:
                self.fm[f] = (g, how, a.tok[f] != b.tok[g])
        for it in range(12):
            code, data = self.votes()
            order = self.order_votes()
            for f, (g, kind) in order.items():
                code[f][g][kind].add('order')
            # data first: it feeds the slots
            ndm = {}
            for x, cands in data.items():
                sa = a.c.section(x)
                if not sa:
                    continue
                cands = {y: k for y, k in cands.items() if (sb := b.c.section(y)) and sb[3] == sa[3] and sb[2] == sa[2]}
                s = a.c.cstring(x)
                if s is not None:
                    cands = {y: k for y, k in cands.items() if b.c.cstring(y) == s}
                    for y in cands:
                        cands[y]['string'] = {x}
                if not cands:
                    continue
                r = self.decide(x, cands, False)
                if not r and len(cands) == 1:
                    # one reference and the same content
                    (y, k), = cands.items()
                    fa, fb = a.c.fix.get(x), b.c.fix.get(y)
                    if fa and fb and fa[1:] == fb[1:] and self.fm.get(fa[0], (None,))[0] == fb[0]:
                        r = y, '+'.join(sorted(k)) + '+content'
                if r:
                    ndm[x] = r
            inv = collections.Counter(y for y, _ in ndm.values())
            ndm = {x: v for x, v in ndm.items() if inv[v[0]] == 1}
            # code
            nfm = {}
            claimed = {g: f for f, (g, _, _) in self.fm.items()}
            for f, cands in code.items():
                if f not in a.tok:
                    continue
                cands = {g: k for g, k in cands.items() if g in b.tok and b.c.funcs[g][0] == a.c.funcs[f][0]}
                if not cands:
                    continue
                if f in self.fm:
                    continue
                # identical code proposed by one source only is its own weak evidence
                for g, k in cands.items():
                    if a.tok[f] == b.tok[g] and ('ref' in k or 'order' in k or 'near' in k):
                        k['code'] = {f}
                    elif a.tok[f] != b.tok[g] and a.loose[f] == b.loose[g]:
                        k['shape'] = {f}
                r = self.decide(f, cands, True)
                if not r:
                    continue
                g, why = r
                if claimed.get(g, f) != f:
                    continue
                changed = a.tok[f] != b.tok[g]
                if changed:
                    kinds = {k for k in cands[g] if k != 'slot-order' or a.loose[f] == b.loose[g]}
                    sim = self.similarity(f, g)
                    independent = len(kinds) + (1 if len(cands[g].get('ref', ())) >= 2 else 0)
                    if not (independent >= 2 and sim >= 0.6) and not ('vtable' in kinds or 'slot' in kinds):
                        continue
                    why += ' similarity=%.3f' % sim
                nfm[f] = (g, why, changed)
            # what was decided stays; only additions (the check at the end drops what later evidence contradicts)
            inv = collections.Counter(g for g, _, _ in nfm.values())
            nfm = {f: v for f, v in nfm.items() if inv[v[0]] == 1}
            taken = {v[0] for v in self.dm.values()}
            ndm = {x: v for x, v in ndm.items() if x not in self.dm and v[0] not in taken}
            self.fm.update(nfm)
            self.dm.update(ndm)
            same = not nfm and not ndm
            self.fcand, self.dcand = code, data
            print('  round %d: %d functions, %d data' % (it + 1, len(self.fm), len(self.dm)), file=sys.stderr, flush=True)
            if same:
                break
        # anything the calls of two or more others, a slot or a vtable contradict is taken out
        code, data = self.votes()
        for f, (g, why, ch) in list(self.fm.items()):
            against = [(g2, k) for g2, k in code.get(f, {}).items()
                       if g2 != g and (len(k.get('ref', ())) >= 2 or 'vtable' in k or 'slot' in k)]
            n_for = sum(len(w) for w in code.get(f, {}).get(g, {}).values())
            if against and sum(len(w) for w in against[0][1].values()) * 4 > n_for:
                self.conflicts[f] = (g, against[0][0])
                del self.fm[f]
        for x, (y, why) in list(self.dm.items()):
            cands = data.get(x, {})
            other = [(sum(len(w) for w in k.values()), y2) for y2, k in cands.items() if y2 != y]
            mine = sum(len(w) for w in cands.get(y, {}).values())
            if other and max(other)[0] * 4 > mine and 'string' not in why:
                self.conflicts[x] = (y, max(other)[1])
                del self.dm[x]


def align_slots(s, t):
    """vtable slots by discriminator (a hash of the method's name): [(old index, new index)]."""
    x = [d for _, _, d in s]
    y = [d for _, _, d in t]
    if x == y:
        return [(i, i) for i in range(len(x))]
    sm = difflib.SequenceMatcher(None, x, y, autojunk=False)
    return [(i + d, j + d) for i, j, n in sm.get_matching_blocks() for d in range(n)]


def lis(pairs):
    """the longest subsequence with increasing second members."""
    tails, idx, prev = [], [], [None] * len(pairs)
    for k, (_, j) in enumerate(pairs):
        p = bisect_right(tails, j)
        if p == len(tails):
            tails.append(j)
            idx.append(k)
        else:
            tails[p] = j
            idx[p] = k
        prev[k] = idx[p - 1] if p else None
    out, k = [], idx[-1] if idx else None
    while k is not None:
        out.append(pairs[k])
        k = prev[k]
    return out[::-1]


class Pointers:
    """the reverse of one cache's fixups."""

    def __init__(self, c):
        self.c = c
        self.to = collections.defaultdict(list)
        self.to_string = collections.defaultdict(list)
        for site, fx in c.fix.items():
            self.to[fx[0]].append(site)
            st = c.cstring(fx[0])
            if st is not None:
                self.to_string[st].append(site)

    def key(self, va):
        s = self.c.section(va)
        return s and (s[2], s[3])

    def around(self, site):
        """the strings an object holds beside a pointer: ((distance, text), ...)."""
        out = []
        for d in range(-64, 72, 8):
            fx = self.c.fix.get(site + d)
            st = self.c.cstring(fx[0]) if fx else None
            if st is not None:
                out.append((d, st))
        return tuple(out)


class Port:
    """one address at a time, with its reason; the unresolved are kept with their candidates."""

    def __init__(self, m):
        self.m = m
        self.a, self.b = m.a.c, m.b.c
        self.pa, self.pb = Pointers(self.a), Pointers(self.b)

    def aligned(self, x):
        """an instruction inside a matched function whose body changed, through the alignment of the two."""
        m = self.m
        f = self.a.func_of(x)
        if f not in m.fm:
            return None, 'function not identified'
        g = m.fm[f][0]
        i = (x - f) // 4
        sm = difflib.SequenceMatcher(None, [loose_word(w) for w in m.a.tok[f]], [loose_word(w) for w in m.b.tok[g]], autojunk=False)
        for p, q, n in sm.get_matching_blocks():
            if p <= i < p + n and n >= 4:
                return g + 4 * (q + i - p), m.fm[f][1] + ' (aligned inside)'
        return None, 'inside a function whose body changed'

    def content(self, x, sec):
        """data with no (or too few) code references: by what it holds and by who points at it."""
        m, a, b, pa, pb = self.m, self.a, self.b, self.pa, self.pb
        where = (sec[2], sec[3])
        # the only pointer in this section to a mapped target
        fx = a.fix.get(x)
        if fx:
            t = fx[0]
            u = m.fm[t][0] if t in m.fm else m.dm[t][0] if t in m.dm else None
            if u is not None:
                old = [p for p in pa.to[t] if pa.key(p) == where]
                new = [p for p in pb.to[u] if pb.key(p) == where]
                if old == [x] and len(new) == 1 and b.fix[new[0]][1:] == fx[1:]:
                    return new[0], 'the only pointer of the section to the mapped target'
        # a pointer told by the mapped pointers around it
        if fx:
            def around(c, va, names):
                out = []
                for d in (-16, -8, 0, 8, 16):
                    f3 = c.fix.get(va + d)
                    t3 = f3 and f3[0]
                    if names is not None and t3 is not None:
                        t3 = m.fm[t3][0] if t3 in m.fm else m.dm[t3][0] if t3 in m.dm else ('?', t3)
                    out.append(t3)
                return out
            want = around(a, x, True)
            t = want[2]
            if not isinstance(t, tuple) and sum(v is not None and not isinstance(v, tuple) for v in want) >= 2:
                hits = [p for p in pb.to[t] if pb.key(p) == where
                        and all(isinstance(w, tuple) or w == g for w, g in zip(want, around(b, p, None)))]
                if len(hits) == 1:
                    return hits[0], 'pointed at by and among the mapped pointers around it'
        # a descriptor that names itself: a string pointer at +0 or +8 that no other object of the section has
        for d in (8, 0):
            f2 = a.fix.get(x + d)
            st = a.cstring(f2[0]) if f2 else None
            if st is None or len(st) < 5:
                continue
            old = [p for p in pa.to_string[st] if pa.key(p) == where]
            new = [p for p in pb.to_string[st] if pb.key(p) == where]
            if old == [x + d] and len(new) == 1:
                return new[0] - d, 'name string %s' % st.decode('ascii', 'replace')
        # the objects that point at it, told by the strings beside their pointer
        votes = collections.Counter()
        for p in pa.to.get(x, ())[:40]:
            sig, k = pa.around(p), pa.key(p)
            if not sig:
                continue
            old = [q for st in [sig[0][1]] for q in pa.to_string[st] if pa.key(q - sig[0][0]) == k and pa.around(q - sig[0][0]) == sig]
            new = [q - sig[0][0] for q in pb.to_string[sig[0][1]] if pb.key(q - sig[0][0]) == k and pb.around(q - sig[0][0]) == sig]
            if len(old) == 1 and len(new) == 1 and new[0] in b.fix:
                votes[b.fix[new[0]][0]] += 1
        if len(votes) == 1:
            y, n = votes.popitem()
            sb = b.section(y)
            if n >= 2 and sb and (sb[2], sb[3]) == where:
                return y, 'pointed at by %d named objects' % n
        return None

    def map(self, x):
        """-> (new, reason, changed) or (None, why not, candidates)"""
        m, a, b = self.m, self.a, self.b
        f = a.func_of(x)
        if f is not None:
            if f in m.fm:
                g, why, changed = m.fm[f]
                if x == f:
                    return g, why, changed
                i = (x - f) // 4
                if m.a.tok[f] == m.b.tok[g] and m.a.c.read(f, a.funcs[f][1] - f) is not None and a.funcs[f][1] - f == b.funcs[g][1] - g:
                    return g + 4 * i, why + ' (+%#x inside)' % (x - f), changed
                return None, 'inside a function whose body changed', [describe(m, f, g)]
            return None, 'function not identified', candidates(m, f)
        if x in m.dm:
            y, why = m.dm[x]
            return y, why, False
        s = a.section(x)
        if s is None:
            return None, 'outside every section', []
        cands = m.dcand.get(x, {})
        cl = [{'new': hex(y), 'evidence': {k: len(w) for k, w in v.items()}} for y, v in list(cands.items())[:4]]
        # a string: its content, when it is there once
        st = a.cstring(x)
        if st is not None:
            hits = [y for lo, hi, e, n in b.sections if e == s[2] and n == s[3]
                    for y in find_all(b, lo, hi, st)]
            if len(hits) == 1:
                return hits[0], 'string content', False
        r = self.content(x, s)
        if r:
            return r[0], r[1], False
        return None, 'data not identified', cl


def find_all(c, lo, hi, s):
    o = c.off(lo, hi - lo)
    blob = b'\0' + c.d[o:o + hi - lo]
    needle = b'\0' + s + b'\0'
    at = blob.find(needle)
    while at >= 0:
        yield lo + at
        at = blob.find(needle, at + 1)


def describe(m, f, g):
    ta, tb = m.a.tok[f], m.b.tok[g]
    return {'new': hex(g), 'similarity': round(m.similarity(f, g), 3), 'instructions': [len(ta), len(tb)],
            'differs': 'nothing' if ta == tb else 'immediates only' if list(map(loose_word, ta)) == list(map(loose_word, tb)) else 'body'}


def candidates(m, f):
    entry = m.a.c.funcs[f][0]
    pool = list(m.fcand.get(f, {}))[:6]
    claimed = {g for g, _, _ in m.fm.values()}
    n = len(m.a.tok[f])
    same = [g for g in m.b.c.order.get(entry, []) if m.b.loose[g] == m.a.loose[f] and g not in claimed]
    pool += same[:6]
    if not pool:
        near = [g for g in m.b.c.order.get(entry, []) if g not in claimed and abs(len(m.b.tok[g]) - n) <= n // 4 + 2]
        sa = collections.Counter(map(loose_word, m.a.tok[f]))
        near.sort(key=lambda g: -sum((sa & collections.Counter(map(loose_word, m.b.tok[g]))).values()))
        pool = near[:4]
    out = []
    for g in dict.fromkeys(pool):
        d = describe(m, f, g)
        d['evidence'] = {k: len(w) for k, w in m.fcand.get(f, {}).get(g, {}).items()}
        out.append(d)
    out.sort(key=lambda d: -d['similarity'])
    return out[:4]


def category(reason):
    r = reason.split(' similarity')[0].split(' (+')[0]
    if r == 'exact':
        return 'exact'
    if r == 'string content':
        return 'string'
    if r.startswith(('the only pointer', 'name string', 'pointed at by')):
        return 'content'
    return '+'.join(sorted({p.split(':')[0] for p in r.split('+')}))


# ---------------------------------------------------------------- the files

def load(path):
    with open(path, encoding='utf-8') as f:
        return json.load(f)


def dump(path, obj, indent=1):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        json.dump(obj, f, indent=indent, ensure_ascii=False)
        f.write('\n')


class Files:
    def __init__(self, port, repo, out, new_build):
        self.p, self.repo, self.out, self.build = port, repo, out, new_build
        self.stats = collections.OrderedDict()
        self.unresolved = collections.OrderedDict()

    def one(self, fname, address, label, need_same=False):
        """map one address for a file; counts it."""
        x = int(address, 16)
        y, why, extra = self.p.map(x)
        st = self.stats.setdefault(fname, collections.Counter())
        if y is not None and need_same and extra:
            y, why, extra = None, 'body changed, the reviewed evidence must be read again', \
                [describe(self.p.m, self.p.a.func_of(x), self.p.m.fm[self.p.a.func_of(x)][0])]
        if y is None:
            st['UNRESOLVED'] += 1
            st['unresolved: ' + why] += 1
            self.unresolved.setdefault(fname, []).append({'old': address, 'what': label, 'why': why, 'candidates': extra})
            return None, why
        st[category(why) + (' (body changed)' if extra else '')] += 1
        return '%#x' % y, why

    def check(self, fname, chk, label, deltas=None):
        """a {address,size,sha256} of original bytes: map it and hash the new bytes, when only addresses differ."""
        a, b = self.p.a, self.p.b
        x, size = int(chk['address'], 16), chk['size']
        old = a.read(x, size)
        if old is None or hashlib.sha256(old).hexdigest() != chk['sha256']:
            raise SystemExit('%s: the old check at %s does not hold' % (fname, chk['address']))
        y, why, changed = self.p.map(x)
        if y is None and deltas:
            y, why = self.p.aligned(x)
        if y is None:
            return None, why
        if deltas and words(a, x, size) != words(b, y, size):
            for i in range(0, size, 4):
                p, q = u32(a.read(x + i, 4), 0)[0], u32(b.read(y + i, 4), 0)[0]
                if p != q and (loose_word(p) != loose_word(q) or deltas.get(access_imms(p)) != access_imms(q)):
                    return None, 'the checked bytes changed beyond the re-read field offsets'
            return ({'address': '%#x' % y, 'size': size, 'sha256': hashlib.sha256(b.read(y, size)).hexdigest()},
                    why + ', field offsets moved as re-read')
        # every function the range covers must be instruction-for-instruction the same
        ta, _ = tokens(a, x, x + size)
        tb, _ = tokens(b, y, y + size)
        if ta != tb:
            if list(map(loose_word, ta)) != list(map(loose_word, tb)):
                return None, 'the checked bytes changed beyond addresses (body)'
            # the same instructions with other constants (field offsets, source line numbers): carried, and said
            moved = sorted({(access_imms(p), access_imms(q)) for p, q in zip(ta, tb) if p != q}, key=repr)
            why += ', %d instructions have other immediates (%s), not re-reviewed' % (
                sum(p != q for p, q in zip(ta, tb)), ' '.join('%s->%s' % m for m in moved[:6]))
            self.stats.setdefault(fname, collections.Counter())['(of these, checks re-hashed over changed immediates)'] += 1
        return {'address': '%#x' % y, 'size': size, 'sha256': hashlib.sha256(b.read(y, size)).hexdigest()}, why

    def records(self, fname, items):
        out = []
        for r in items:
            label = r.get('native_symbol') or r.get('native')
            y, why = self.one(fname, r.get('original') or r['site'], label)
            if y is None:
                continue
            r = dict(r)
            k = 'original' if 'original' in r else 'site'
            r[k] = y
            if 'check' in r:
                chk, cwhy = self.check(fname, r['check'], label)
                if chk is None:
                    st = self.stats[fname]
                    st[category(why)] -= 1
                    st['UNRESOLVED'] += 1
                    st['unresolved: check'] += 1
                    self.unresolved.setdefault(fname, []).append(
                        {'old': r['check']['address'], 'what': label, 'why': cwhy, 'identified_as': y, 'by': why})
                    continue
                r['check'] = chk
                why = cwhy
            for t in ('why', 'evidence'):
                if t in r:
                    r[t] = 'ported from 24A446 by port-pins (%s); 24A446 record: %s' % (why, r[t])
            out.append(r)
        return out

    def reviewed(self, rel, newrel):
        d = load(os.path.join(self.repo, rel))
        out = collections.OrderedDict()
        for k, v in d.items():
            if k == 'kernelcache_sha256':
                out[k] = self.p.b.sha
            elif k in ('functions', 'data', 'sites'):
                out[k] = self.records(rel, v)
            elif k == 'early_security_init':
                y, why = self.one(rel, v['original'], k)
                chk, cwhy = self.check(rel, v['check'], k) if y else (None, None)
                if chk:
                    why = cwhy
                    out[k] = dict(v, original=y, check=chk,
                                  evidence='ported from 24A446 by port-pins (%s); 24A446 record: %s' % (why, v['evidence']))
                else:
                    self.unresolved.setdefault(rel, []).append({'what': k, 'why': 'not ported'})
            else:
                out[k] = v
        if 'about' in out:
            out['about'] = ('Kernelcache %s: ported from the 24A446 file by port-pins.py; nothing built from it has been run. '
                            'What follows is the 24A446 text: %s' % (self.build, out['about']))
        dump(os.path.join(self.out, newrel), out)

    def iosurface(self, rel, newrel):
        d = load(os.path.join(self.repo, rel))
        fns = collections.OrderedDict()
        for name, x in d['functions'].items():
            fns[name] = self.one(rel, x, name)[0] if x else None
        d['functions'] = fns
        d['kernelcache_sha256'] = self.p.b.sha
        d['about'] = 'Ported from the 24A446 record by port-pins.py (addresses only). 24A446: ' + d['about']
        dump(os.path.join(self.out, newrel), d)

    def display(self, rel, newrel):
        d = load(os.path.join(self.repo, rel))
        m, a, b = self.p.m, self.p.a, self.p.b
        notes = {}
        d['kernelcache_sha256'] = b.sha
        fam = 'com.apple.iokit.IOMobileGraphicsFamily'
        def text(c):
            code = [(lo, hi) for lo, hi, e, n in c.sections if e == fam and n.startswith('__TEXT_EXEC,')]
            return [min(lo for lo, _ in code), max(hi for _, hi in code)]
        ot = text(a)
        if [int(v, 16) for v in d['family_text']] != ot:
            notes['family_text'] = 'the old record is not the __text range: %s' % [hex(v) for v in ot]
        d['family_text'] = [hex(v) for v in text(b)]
        key = (fam, 'IOMobileFramebufferLegacy')
        obase, oslots, ometa = m.a.vtables[key]
        nbase, nslots, nmeta = m.b.vtables[key]
        assert int(d['vtable'], 16) in (obase, obase + 16), 'vtable base'
        d['vtable'] = hex(nbase + (int(d['vtable'], 16) - obase))
        amap = dict(align_slots(oslots, nslots))
        notes['slots'] = {'old': len(oslots), 'new': len(nslots), 'moved': {i: j for i, j in amap.items() if i != j},
                          'removed': [i for i in range(len(oslots)) if i not in amap],
                          'added': [(j, hex(nslots[j][2] or 0)) for j in range(len(nslots)) if j not in set(amap.values())]}
        differ = []
        for i, j in amap.items():
            x, y = oslots[i][1], nslots[j][1]
            if x in m.fm and m.fm[x][0] != y:
                differ.append([i, j, hex(x), hex(y), hex(m.fm[x][0])])
        notes['slot targets that disagree with the matching'] = differ
        d['slots'] = [['%#x' % t, '%#x' % (div or 0)] for _, t, div in nslots]
        d['methods'] = {k: amap.get(v) for k, v in d['methods'].items()}
        d['leaves'] = [amap.get(v) for v in d['leaves']]
        d['names'] = d['names']
        cd = {}
        for i, v in d['caller_diversity'].items():
            j = amap.get(int(i))
            entry = dict(v)
            if j is not None:
                entry['table_entry'] = '%#x' % nslots[j][2]
                movk = 0xf2e00000 | int(v['diversity'], 16) << 5
                lo, hi = text(b)
                o = b.off(lo, hi - lo)
                if not any(w & 0xffffffe0 == movk for w in struct.unpack_from('<%dI' % ((hi - lo) // 4), b.d, o)):
                    notes['caller_diversity %s' % i] = 'the family text has no movk of %s' % v['diversity']
            cd[str(j)] = entry
            if j is not None:
                d['slots'][j][1] = v['diversity']  # a pure slot is declared with the callers' diversity, not the table's
        d['caller_diversity'] = cd
        bind = collections.OrderedDict()
        for name, x in d['bindings'].items():
            y = self.one(rel, x, name)[0]
            bind[name] = y
        d['bindings'] = bind
        old_display = dict(d['display'])
        d['display'], notes['display offsets'] = offsets(m, fam, d['display'])
        d['request'], notes['request offsets'] = offsets(m, fam, d['request'])
        if 'user_client' in d:
            d['user_client'], notes['user client offsets'] = offsets(m, fam, d['user_client'])
        deltas = {v: d['display'][k] for k, v in old_display.items() if d['display'].get(k) is not None}
        checks = []
        for addr, size, sha in d['checks']:
            chk, why = self.check(rel, {'address': addr, 'size': size, 'sha256': sha}, 'check', deltas)
            if chk:
                checks.append([chk['address'], size, chk['sha256']])
            else:
                y = self.p.aligned(int(addr, 16))[0]
                notes.setdefault('checks not carried', []).append(
                    {'old': addr, 'size': size, 'why': why, 'new': y and hex(y),
                     'old_words': words(a, int(addr, 16), size), 'new_words': y and words(b, y, size)})
        d['checks'] = checks
        size = class_size(m.b, key)
        notes['instance_size'] = {'old': d['instance_size'], 'new': size and hex(size)}
        d['instance_size'] = size and hex(size)
        d['about'] = 'Ported from the 24A446 record by port-pins.py. 24A446: ' + d['about']
        dump(os.path.join(self.out, newrel), d)
        return notes


def words(c, va, size):
    return ['%08x' % u32(c.read(va, size), i)[0] for i in range(0, size, 4)]


def class_size(side, key):
    c = side.c
    meta = side.vtables[key][2]
    for f, refs in side.refs.items():
        t = side.tok[f]
        for idx, kind, x in refs:
            if kind == 'addr' and x == meta and t[idx] & 31 == 0:
                for i in range(idx, min(idx + 12, len(t))):
                    if t[i] & 0xffe0001f == 0x52800003:
                        return (t[i] >> 5) & 0xffff
    return None


def access_imms(w):
    """(kind, byte offset) of an instruction that carries a field offset."""
    if w & 0x3b000000 == 0x39000000:
        size = w >> 30
        if w & 0x04800000 == 0x04800000:
            size = 4
        return ((w >> 10) & 0xfff) << size
    if w & 0x7f800000 == 0x11000000:
        return ((w >> 10) & 0xfff) << (12 if w & 0x400000 else 0)
    if w & 0x7f800000 == 0x52800000:
        return (w >> 5) & 0xffff
    if w & 0x3a000000 == 0x28000000:
        imm = sx((w >> 15) & 0x7f, 7)
        scale = 3 if w >> 31 else 2
        return imm << scale
    return None


def offset_table(m, entry):
    """old immediate -> Counter(new immediate), over the aligned instructions of the entry's matched functions."""
    table = collections.defaultdict(collections.Counter)
    for f in m.a.c.order[entry]:
        if f not in m.fm:
            continue
        g = m.fm[f][0]
        ta, tb = m.a.tok[f], m.b.tok[g]
        sm = difflib.SequenceMatcher(None, [loose_word(w) for w in ta], [loose_word(w) for w in tb], autojunk=False)
        for i, j, n in sm.get_matching_blocks():
            for d in range(n):
                p = access_imms(ta[i + d])
                if p is not None:
                    table[p][access_imms(tb[j + d])] += 1
    return table


def offsets(m, entry, fields):
    table = offset_table(m, entry)
    out, notes = {}, {}
    for name, v in fields.items():
        votes = table.get(v)
        if v < 0x100:
            out[name] = v
            notes[name] = {'old': v, 'new': v, 'votes': dict(votes or {}), 'note': 'small: an index, not re-read'}
            continue
        if not votes or votes.most_common(1)[0][1] < 2:
            beside = collections.Counter()
            for d in (-12, -8, -4, 4, 8, 12):
                got = table.get(v + d)
                if got:
                    new, n = got.most_common(1)[0]
                    if n >= 2 and n / sum(got.values()) >= 0.8 and new is not None:
                        beside[new - (v + d)] += 1
            if len(beside) == 1 and sum(beside.values()) >= 2:
                shift, n = beside.popitem()
                out[name] = v + shift
                notes[name] = {'old': v, 'new': v + shift,
                               'note': 'inferred: %d words within 12 bytes all moved by %d' % (n, shift)}
                continue
        if not votes:
            out[name] = None
            notes[name] = {'old': v, 'new': None, 'note': 'no instruction of a matched function carries it'}
            continue
        new, n = votes.most_common(1)[0]
        total = sum(votes.values())
        out[name] = new if n >= 2 and n / total >= 0.8 else None
        notes[name] = {'old': v, 'new': out[name], 'votes': dict(votes.most_common(4))}
    return out, notes


# ---------------------------------------------------------------- the commands

def build_sides(args):
    a = Side(Cache(args.old))
    print('old: %d functions, %d vtables' % (len(a.c.funcs), len(a.vtables)), file=sys.stderr, flush=True)
    b = Side(Cache(args.new))
    print('new: %d functions, %d vtables' % (len(b.c.funcs), len(b.vtables)), file=sys.stderr, flush=True)
    return a, b


def pinned_addresses(repo, files):
    out = set()
    for rel in files:
        d = load(os.path.join(repo, rel))
        for k in ('functions', 'data'):
            v = d.get(k, [])
            if isinstance(v, list):
                out.update(int(r['original'], 16) for r in v)
            else:
                out.update(int(x, 16) for x in v.values() if x)
    return out


def test(args):
    a, b = build_sides(args)
    base = Matcher(a, b)
    truth = {f: g for f, (g, _) in base.exact_anchors().items()}
    if args.old == args.new:
        wrong = [f for f, v in base.fm.items() if v[0] != f]
        dwrong = [x for x, v in base.dm.items() if v[0] != x]
        print('identity: %d functions of %d mapped, %d not to itself; %d data, %d not to itself'
              % (len(base.fm), len(a.c.funcs), len(wrong), len(base.dm), len(dwrong)))
    rng = random.Random(args.seed)
    hidden = frozenset(f for f in sorted(truth) if rng.random() < args.hide)
    m = Matcher(a, b, hidden)
    res = collections.Counter()
    per = collections.defaultdict(collections.Counter)
    for f in hidden:
        t = f if args.old == args.new else truth[f]
        if f not in m.fm:
            res['unresolved'] += 1
            continue
        g, why, _ = m.fm[f]
        ok = 'right' if g == t else 'wrong'
        res[ok] += 1
        per[category(why)][ok] += 1
    n = res['right'] + res['wrong']
    print('hidden %d unique matches: %d right, %d wrong, %d unresolved; error rate %.3f %%'
          % (len(hidden), res['right'], res['wrong'], res['unresolved'], 100.0 * res['wrong'] / max(n, 1)))
    for k, v in sorted(per.items(), key=lambda kv: -sum(kv[1].values())):
        print('  %-32s right %6d wrong %4d' % (k, v['right'], v['wrong']))


FILES = {
    'reviewed': ['kernel/prelink/pairs-24A446.json', 'kernel/prelink/stubs-24A446.json',
                 'kernel/prelink/reviewed-24A446-v54.json', 'kernel/prelink/lead/reviewed-lead-24A446-v54.json',
                 'kernel/prelink/user/reviewed-user-24A446-v54.json'],
    'iosurface': ['kernel/patches/oneios-hosted/gpu/reims/iosurface-24A446-v54.json'],
    'display': ['kernel/patches/oneios-hosted/display/legacy-display-24A446-v54.json',
                'kernel/patches/oneios-hosted/display/legacy-display-24A446-v54-novsync.json'],
}


def renamed(rel, build):
    return rel.replace('24A446', build)


def run_map(args):
    a, b = build_sides(args)
    m = Matcher(a, b, cache=args.cache)
    p = Port(m)
    files = Files(p, args.repo, args.out, args.build)
    for rel in FILES['reviewed']:
        files.reviewed(rel, renamed(rel, args.build))
    for rel in FILES['iosurface']:
        files.iosurface(rel, renamed(rel, args.build))
    notes = {}
    for rel in FILES['display']:
        notes[rel] = files.display(rel, renamed(rel, args.build))
    if args.address:
        for x in args.address:
            y, why, extra = p.map(int(x, 16))
            notes[x] = {'new': y and hex(y), 'why': why, 'extra': extra if y is None else bool(extra)}
    report = {'old_sha256': a.c.sha, 'new_sha256': b.c.sha,
              'functions_mapped': len(m.fm), 'functions_old': len(a.c.funcs), 'data_mapped': len(m.dm),
              'exact_conflicts': {hex(f): [hex(g), hex(h)] for f, (g, h) in m.conflicts.items()},
              'files': {k: dict(v) for k, v in files.stats.items()}, 'unresolved': files.unresolved, 'notes': notes}
    dump(args.report or os.path.join(args.out, 'report.json'), report)
    for k, v in files.stats.items():
        print(k)
        for r, n in v.most_common():
            if n:
                print('    %6d %s' % (n, r))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    for name in ('map', 'test'):
        s = sub.add_parser(name)
        s.add_argument('--old', required=True)
        s.add_argument('--new', required=True)
    s = sub.choices['map']
    s.add_argument('--repo', required=True)
    s.add_argument('--out', required=True, help='the ported files are written here under their repository paths')
    s.add_argument('--build', default='24C69')
    s.add_argument('--report')
    s.add_argument('--cache', help='keep the matching here (this machine only)')
    s.add_argument('--address', nargs='*', help='also map these (for addresses named in sources)')
    s = sub.choices['test']
    s.add_argument('--hide', type=float, default=0.1)
    s.add_argument('--seed', type=int, default=1)
    args = ap.parse_args()
    {'map': run_map, 'test': test}[args.cmd](args)


if __name__ == '__main__':
    main()
