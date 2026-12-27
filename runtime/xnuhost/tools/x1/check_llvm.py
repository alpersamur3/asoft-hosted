#!/usr/bin/env python3
"""Checks x1.c against LLVM's disassembler.

For millions of words (uniformly random ones, and ones built from the x1 encodings with random operands and a few
flipped fixed bits) llvm-objdump says what each word is; x1_classify() must call it an x1 instruction exactly when
LLVM's mnemonic is one (the scalar forms), and the word x1_rewrite() makes, depac off and on, must disassemble to the
plain instruction with the same operands. Run: check_llvm.py [count]"""
import os, random, re, subprocess, sys, tempfile

N = int(sys.argv[1]) if len(sys.argv) > 1 else 1000000
HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "..", "src")
MATTR = "+v8.5a,+pauth,+pauth-lr,+cpa,+cssc,+fullfp16,+sve,+flagm"
# LLVM mnemonic -> (depac off, depac on) replacement; None: no one-word form
LR = {"paciasppc": ("paciasp", "nop"), "pacnbiasppc": ("paciasp", "nop"), "pacibsppc": ("pacibsp", "nop"), "pacnbibsppc": ("pacibsp", "nop"),
      "pacia171615": ("pacia1716", "nop"), "pacib171615": ("pacib1716", "nop"), "autia171615": ("autia1716", "nop"), "autib171615": ("autib1716", "nop"),
      "autiasppc": ("autiasp", "nop"), "autibsppc": ("autibsp", "nop"), "retaasppc": ("retaa", "ret"), "retabsppc": ("retab", "ret")}
CPA = {"addpt": ("add",), "subpt": ("sub",), "maddpt": ("madd", "mul"), "msubpt": ("msub", "mneg")}
CSSC = {"abs", "cnt", "ctz", "smax", "smin", "umax", "umin"}
BASES = [0xdac1a3fe, 0xdac183fe, 0xdac1a7fe, 0xdac187fe, 0xdac18bfe, 0xdac18ffe, 0xdac1bbfe, 0xdac1bffe, 0xf380001f, 0xf3a0001f,
         0xdac1901e, 0xdac1941e, 0x5500001f, 0x5520001f, 0xd65f0be0, 0xd65f0fe0, 0x9a002000, 0xda002000, 0x9b600000, 0x9b608000,
         0x5ac02000, 0xdac02000, 0x5ac01c00, 0xdac01c00, 0x5ac01800, 0xdac01800, 0x1ac06000, 0x9ac06400, 0x1ac06800, 0x9ac06c00,
         0x11c00000, 0x91c40000, 0x11c80000, 0x91cc0000]

def gen(n, rnd):
    out = []
    for i in range(n):
        k = i % 4
        if k == 0:
            w = rnd.getrandbits(32)
        else:
            w = rnd.choice(BASES) ^ (rnd.getrandbits(32) & rnd.choice([0x1f, 0x3ff, 0xffff, 0x1f1fff, 0x1fffff, 0x3e0, 0x1f03ff, 0x3ffff]))
            if k == 3:
                w ^= 1 << rnd.randrange(32)          # a fixed bit flipped: must stop matching (or match another thing)
        out.append(w)
    return out

def disasm(words, tmp):
    raw = os.path.join(tmp, "w.bin")
    with open(raw, "wb") as f:
        for w in words:
            f.write(w.to_bytes(4, "little"))
    elf = os.path.join(tmp, "w.o")
    subprocess.check_call(["llvm-objcopy", "-I", "binary", "-O", "elf64-littleaarch64", "--rename-section", ".data=.text,code,alloc,load,readonly", raw, elf])
    txt = subprocess.check_output(["llvm-objdump", "-d", "-z", "--triple=aarch64", f"--mattr={MATTR}", "--no-show-raw-insn", elf], text=True)
    res = {}
    for line in txt.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*(.*)$", line)
        if m:
            res[int(m.group(1), 16) // 4] = (m.group(2), m.group(3).strip())
    return res

def norm(ops):
    s = re.sub(r"\s+", "", ops.split("//")[0].split(";")[0])
    s = s.replace("uxtx", "lsl")
    return re.sub(r",lsl(#0)?$", "", s)

def main():
    words = gen(N, random.Random(20261222))
    CH = 200000
    with tempfile.TemporaryDirectory() as tmp:
        raw = os.path.join(tmp, "in.bin")
        with open(raw, "wb") as f:
            for w in words:
                f.write(w.to_bytes(4, "little"))
        exe = os.path.join(tmp, "dump")
        subprocess.check_call(["clang", "-O1", "-Wall", "-Wextra", "-Werror", "-I" + SRC, "-o", exe, os.path.join(HERE, "x1_dump.c"), os.path.join(SRC, "x1.c")])
        mine = [l.split() for l in subprocess.check_output([exe, raw], text=True).splitlines()]
        dis = []
        for col in (None, 2, 4):                     # the words as they are, rewritten with depac off, with depac on
            ws = words if col is None else [int(m[col], 16) for m in mine]
            d = {}
            for s in range(0, len(ws), CH):
                for i, v in disasm(ws[s:s + CH], tmp).items():
                    d[s + i] = v
            dis.append(d)
    bad, found, nrw, ntrap, seen = 0, 0, 0, 0, set()
    for i, w in enumerate(words):
        cls, res_off, res_on = int(mine[i][0]), int(mine[i][1]), int(mine[i][3])
        mn, ops = dis[0].get(i, ("<none>", ""))
        o = norm(ops)
        # abs/cnt/smax... are also SIMD and SVE mnemonics: only general registers are CSSC
        want = mn in LR or mn in CPA and re.match(r"(x|sp)", o) is not None or mn in CSSC and re.match(r"[wx](\d|zr)", o) is not None
        if want != (cls != 0):
            bad += 1
            if bad <= 20: print(f"CLASS {w:08x}: llvm says '{mn} {ops}', x1 class {cls}")
            continue
        if not want:
            continue
        found += 1
        seen.add(mn)
        sp_long = mn in ("addpt", "subpt") and "sp" in o.split(",")[:2] and re.search(r"#[567]$", o) is not None
        if res_off != res_on:
            bad += 1; print(f"RESULT differs with depac {w:08x} {mn}")
        if res_off == 2:
            ntrap += 1
            if mn not in CSSC and not sp_long:
                bad += 1; print(f"TRAP on {w:08x} '{mn} {ops}'")
            continue
        nrw += 1
        if mn in CSSC or sp_long or res_off != 1:
            bad += 1; print(f"REWRITE of {w:08x} '{mn} {ops}': result {res_off}")
            continue
        for on in (0, 1):
            mn2, ops2 = dis[1 + on].get(i, ("<none>", ""))
            o2 = norm(ops2)
            if mn in LR:
                ok = mn2 == LR[mn][on] and o2 in ("", "x30")
            elif mn in ("maddpt", "msubpt"):
                parts = o.split(",")
                if parts[-1] == "xzr": ok = mn2 == CPA[mn][1] and o2 == ",".join(parts[:3])
                else: ok = mn2 == CPA[mn][0] and o2 == o
            else:
                ok = mn2 == CPA[mn][0] and o2 == o
            if not ok:
                bad += 1
                if bad <= 20: print(f"REWRITE depac={on} {w:08x} '{mn} {ops}' -> '{mn2} {ops2}'")
    missing = (set(LR) | set(CPA) | CSSC) - seen
    if missing:
        bad += 1; print("never generated:", sorted(missing))
    print(f"{len(words)} words: {found} x1 found ({len(seen)} mnemonics), {nrw} rewritten, {ntrap} left for the SIGILL emulator, {bad} disagreements")
    sys.exit(1 if bad else 0)
main()
