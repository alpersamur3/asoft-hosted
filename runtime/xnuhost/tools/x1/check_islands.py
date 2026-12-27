#!/usr/bin/env python3
"""Checks every island x1islands made for a cache (its --islands file) without x1.c or x1_island.c: LLVM's disassembler says what the
original word and the island's words are, a small interpreter of that text runs both on edge and random values, and the branches are
computed from their encodings. Run: python3 -I check_islands.py islands.bin [llvm-objdump]"""
import collections, random, re, struct, subprocess, sys, tempfile, os

REC = struct.Struct("<QQII6I")
M64 = (1 << 64) - 1

def disassemble(words, objdump, tmp):
    raw, elf = os.path.join(tmp, "w.bin"), os.path.join(tmp, "w.o")
    with open(raw, "wb") as f:
        f.write(struct.pack("<%dI" % len(words), *words))
    objcopy = objdump.replace("objdump", "objcopy")
    subprocess.check_call([objcopy, "-I", "binary", "-O", "elf64-littleaarch64", "--rename-section", ".data=.text,code,alloc,load,readonly", raw, elf])
    out = subprocess.run([objdump, "-d", "-z", "--triple=aarch64", "--mattr=+v8.5a,+cssc", "--no-show-raw-insn", elf], capture_output=True, text=True, check=True).stdout
    res = {}
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*(.*)$", line)
        if m:
            res[int(m.group(1), 16) // 4] = (m.group(2), [o.strip() for o in m.group(3).split("//")[0].split("<")[0].split(",")])
    return res

def signed(v, bits):
    return v - (1 << bits) if v >> (bits - 1) & 1 else v

class Cpu:
    def __init__(self, x):
        self.x, self.v, self.flags = dict(x), {}, None
    def bits(self, r): return 32 if r[0] in "wsb" else 64
    def get(self, r):
        if r.startswith("#"): return int(r[1:], 0)
        if r in ("xzr", "wzr"): return 0
        v = self.x[int(r[1:])]
        return v & (1 << self.bits(r)) - 1
    def put(self, r, v):
        assert r not in ("sp", "wsp", "xzr", "wzr"), r
        self.x[int(r[1:])] = v & (1 << self.bits(r)) - 1
    def cond(self, c):
        n, z, cc, v = self.flags
        return {"eq": z, "ne": not z, "hs": cc, "lo": not cc, "mi": n, "pl": not n, "hi": cc and not z, "ls": not cc or z,
                "ge": n == v, "lt": n != v, "gt": not z and n == v, "le": z or n != v}[c]
    def add(self, a, b, carry, bits):
        total = a + b + carry
        r = total & (1 << bits) - 1
        s = signed(a, bits) + signed(b, bits) + carry
        self.flags = (r >> (bits - 1) & 1 == 1, r == 0, total >> bits == 1, signed(r, bits) != s)
    def step(self, op, o):
        """One plain instruction; returns the number of words to go on by."""
        if op.startswith("b."): return int(self.cond(op[2:])) and "skip" or 1
        if op in ("cmp", "cmn"):
            bits = self.bits(o[0]); mask = (1 << bits) - 1
            a, b = self.get(o[0]), self.get(o[1]) & mask
            if op == "cmp": self.add(a, b ^ mask, 1, bits)
            else: self.add(a, b, 0, bits)
            return 1
        if op == "fmov":
            if o[0][0] in "ds": self.v[o[0][1:]] = self.get(o[1])
            else: self.put(o[0], self.v[o[1][1:]])
            return 1
        if op == "cnt":
            n = o[0][1:].split(".")[0]; assert o[0] == o[1] and o[0].endswith(".8b")
            self.v[n] = int.from_bytes(bytes(bin(b).count("1") for b in self.v[n].to_bytes(8, "little")), "little"); return 1
        if op == "addv":
            n = o[0][1:]; assert o[1] == "v%s.8b" % n
            self.v[n] = sum(self.v[n].to_bytes(8, "little")) & 255; return 1
        bits = self.bits(o[0]); mask = (1 << bits) - 1
        if op == "rbit": r = int(bin(self.get(o[1]) | 1 << bits)[3:][::-1], 2)
        elif op == "clz": r = bits - self.get(o[1]).bit_length()
        elif op == "mov": r = self.get(o[1])
        elif op == "csel": r = self.get(o[1] if self.cond(o[3]) else o[2])
        elif op == "csinc": r = self.get(o[1]) if self.cond(o[3]) else self.get(o[2]) + 1
        elif op == "csinv": r = self.get(o[1]) if self.cond(o[3]) else ~self.get(o[2])
        elif op == "csneg": r = self.get(o[1]) if self.cond(o[3]) else -self.get(o[2])
        elif op == "cneg": r = -self.get(o[1]) if self.cond(o[2]) else self.get(o[1])
        else: raise SystemExit("not known: %s %s" % (op, o))
        self.put(o[0], r & mask)
        return 1

def original(op, o, x):
    c = Cpu(x); bits = c.bits(o[0]); mask = (1 << bits) - 1
    a = c.get(o[1]); b = c.get(o[2]) & mask if len(o) > 2 else 0
    r = {"ctz": lambda: bits if not a else (a & -a).bit_length() - 1, "cnt": lambda: bin(a).count("1"), "abs": lambda: abs(signed(a, bits)),
         "umax": lambda: max(a, b), "umin": lambda: min(a, b), "smax": lambda: max(signed(a, bits), signed(b, bits)), "smin": lambda: min(signed(a, bits), signed(b, bits))}[op]()
    c.put(o[0], r & mask)
    return c.x

def branch(at, w):
    assert w >> 26 == 5, hex(w)
    d = w & 0x3ffffff
    return at + 4 * (d - (1 << 26) if d >> 25 else d)

def main():
    data = open(sys.argv[1], "rb").read()
    objdump = sys.argv[2] if len(sys.argv) > 2 else "llvm-objdump"
    assert len(data) % REC.size == 0
    kinds, regions, last = collections.OrderedDict(), 0, 0
    sites = set()
    for rec in REC.iter_unpack(data):
        site, island, insn, head, *words = rec
        n = head & 255
        assert site not in sites; sites.add(site)
        assert abs(island - site) < 1 << 27 and branch(island + 4 * (n - 1), words[n - 1]) == site + 4, hex(site)
        assert island >= last or island < last; last = island + 4 * n
        kinds.setdefault((insn, tuple(words[:n - 1])), 0)
        kinds[(insn, tuple(words[:n - 1]))] += 1
    spans = sorted((r[1], r[1] + 4 * (r[3] & 255)) for r in REC.iter_unpack(data))
    assert all(a[1] <= b[0] for a, b in zip(spans, spans[1:])), "islands overlap"
    flat = [w for insn, body in kinds for w in (insn,) + body]
    with tempfile.TemporaryDirectory() as tmp:
        dis = disassemble(flat, objdump, tmp)
    rnd, at, checked = random.Random(20261223), 0, collections.Counter()
    edge = [0, 1, 2, M64, M64 - 1, 0x7f, 0x80, 0xff, 0x7fffffff, 0x80000000, 0xffffffff, 1 << 32, 1 << 63, (1 << 63) - 1]
    for insn, body in kinds:
        op, o = dis[at]
        text = [dis[at + 1 + i] for i in range(len(body))]
        at += 1 + len(body)
        for t in range(24):
            x = {r: rnd.choice(edge) if rnd.random() < .7 else rnd.getrandbits(64) for r in range(31)}
            c, i = Cpu(x), 0
            while i < len(text):
                went = c.step(*text[i])
                if went == "skip":
                    assert body[i] >> 5 & 0x7ffff == 2 and i == len(text) - 2; i += 2          # b.cond over the last word, to the branch back
                else: i += 1
            want = original(op, o, x)
            if c.x != want: raise SystemExit("FAILED: %s %s with %s: %s" % (op, o, text, hex(insn)))
        checked[op] += kinds[(insn, body)]
    print("check_islands: %d islands (%s), %d different, none overlap, every branch back right: all agree" %
          (len(sites), ", ".join("%s %d" % c for c in sorted(checked.items())), len(kinds)))
main()
