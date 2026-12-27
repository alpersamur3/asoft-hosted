#!/usr/bin/env python3
"""Checks depac.c against LLVM's disassembler.

For millions of words (uniformly random ones, and ones built from the PAC encodings with random operands and a
few flipped fixed bits) llvm-objdump says what each word is; depac_classify() must call it a PAC instruction
exactly when LLVM's mnemonic is one, and the word depac_rewrite() makes must disassemble to the plain instruction
with the same registers (and the same address operand for ldraa/ldrab). Run: check_llvm.py [count]"""
import os, random, re, subprocess, sys, tempfile

N = int(sys.argv[1]) if len(sys.argv) > 1 else 400000
HERE = os.path.dirname(os.path.abspath(__file__))
MATTR = "+v8.5a,+pauth,+fullfp16,+complxnum,+jsconv,+rcpc,+rcpc-immo,+flagm,+altnzcv,+sve,+i8mm,+bf16"
PAC = {m: None for m in "pacia pacib pacda pacdb paciza pacizb pacdza pacdzb autia autib autda autdb autiza autizb autdza autdzb "
       "xpaci xpacd pacga braa brab braaz brabz blraa blrab blraaz blrabz retaa retab eretaa eretab ldraa ldrab".split()}
RCPC = {"ldapr", "ldaprb", "ldaprh"}
BASES = [0xdac10000, 0xdac12000, 0xdac143e0, 0xdac147e0, 0x9ac03000, 0xd61f0800, 0xd61f0c00, 0xd63f0800, 0xd63f0c00,
         0xd71f0800, 0xd71f0c00, 0xd73f0800, 0xd73f0c00, 0xd65f0bff, 0xd65f0fff, 0xd69f0bff, 0xd69f0fff,
         0xf8200400, 0xf8600400, 0xf8200c00, 0xf8600c00, 0x38bfc000, 0x78bfc000, 0xb8bfc000, 0xf8bfc000]

def gen(n, rnd):
    out = []
    for i in range(n):
        k = i % 4
        if k == 0:
            w = rnd.getrandbits(32)
        else:
            b = rnd.choice(BASES)
            w = b ^ (rnd.getrandbits(32) & rnd.choice([0x3ff, 0xffff, 0x1fffff, 0x1ffffff, 0xffffffff, 0x1f1f, 0x3e0]))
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
    txt = subprocess.check_output(["llvm-objdump", "-d", "--triple=arm64e", f"--mattr={MATTR}", "--no-show-raw-insn", elf], text=True)
    res = {}
    for line in txt.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(\S+)\s*(.*)$", line)
        if m:
            res[int(m.group(1), 16) // 4] = (m.group(2), m.group(3).strip())
    return res

def norm(ops):
    return re.sub(r"\s+", "", ops.split("//")[0].split(";")[0])

def main():
    rnd = random.Random(20261211)
    words = gen(N, rnd)
    with tempfile.TemporaryDirectory() as tmp:
        raw = os.path.join(tmp, "in.bin")
        with open(raw, "wb") as f:
            for w in words:
                f.write(w.to_bytes(4, "little"))
        exe = os.path.join(tmp, "dump")
        subprocess.check_call(["clang", "-O1", "-I" + os.path.join(HERE, "..", "..", "src"), "-o", exe, os.path.join(HERE, "depac_dump.c"), os.path.join(HERE, "..", "..", "src", "depac.c")])
        mine = subprocess.check_output([exe, raw], text=True).splitlines()
        ll, outwords = {}, []
        CH = 200000
        for s in range(0, len(words), CH):
            d = disasm(words[s:s + CH], tmp)
            for i, v in d.items():
                ll[s + i] = v
        # rewritten words, disassembled again
        newws = [int(l.split()[2], 16) for l in mine]
        ll2 = {}
        for s in range(0, len(newws), CH):
            d = disasm(newws[s:s + CH], tmp)
            for i, v in d.items():
                ll2[s + i] = v
    bad, npac, nrw, ntrap, nrcpc = 0, 0, 0, 0, 0
    for i, w in enumerate(words):
        cls, res, new = (int(x, 16) if j == 2 else int(x) for j, x in enumerate(mine[i].split()))
        mn, ops = ll.get(i, ("<none>", ""))
        is_pac = mn in PAC
        is_rcpc = mn in RCPC
        want_cls = is_pac or is_rcpc
        if want_cls != (cls != 0):
            bad += 1
            print(f"CLASS {w:08x}: llvm says '{mn} {ops}', depac class {cls}")
            continue
        if not want_cls:
            continue
        if is_pac: npac += 1
        else: nrcpc += 1
        if res == 2:
            ntrap += 1
            if mn not in ("ldraa", "ldrab"):
                bad += 1; print(f"TRAP on a {mn}: {w:08x}")
            continue
        nrw += 1
        mn2, ops2 = ll2.get(i, ("<none>", ""))
        o, o2 = norm(ops), norm(ops2)
        ok = False
        if mn in ("braa", "brab", "braaz", "brabz"): ok = mn2 == "br" and o2 == o.split(",")[0]
        elif mn in ("blraa", "blrab", "blraaz", "blrabz"): ok = mn2 == "blr" and o2 == o.split(",")[0]
        elif mn in ("retaa", "retab"): ok = mn2 == "ret" and o2 in ("", "x30")
        elif mn in ("eretaa", "eretab"): ok = mn2 == "eret"
        elif mn == "pacga":
            ok = mn2 == "eor" and o2 == o.replace(",sp", ",xzr")
        elif mn in ("ldraa", "ldrab"): ok = mn2 in ("ldr", "ldur") and o2 == o
        elif mn in ("ldapr", "ldaprb", "ldaprh"): ok = mn2 == mn.replace("ldapr", "ldar") and o2 == o
        else: ok = mn2 == "nop" and new == 0xd503201f
        if not ok:
            bad += 1; print(f"REWRITE {w:08x} '{mn} {ops}' -> {new:08x} '{mn2} {ops2}'")
    print(f"{len(words)} words: {npac} PAC + {nrcpc} LDAPR found, {nrw} rewritten, {ntrap} left for the SIGILL emulator, {bad} disagreements")
    sys.exit(1 if bad else 0)
main()
