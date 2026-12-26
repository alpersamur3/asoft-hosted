# Data xrefs in QuartzCore's __TEXT: adrp + (add | ldr/str with unsigned offset | ldp/stp) to an address.
#   xref.py CACHE TEXT_START TEXT_END SYMS_TXT ADDR...      (ADDR hex: exact address wanted)
import sys, bisect, struct
import os; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dscread import Cache
import capstone
from capstone.arm64 import *
cache = Cache(sys.argv[1]); lo = int(sys.argv[2], 16); hi = int(sys.argv[3], 16)
syms = []
for l in open(sys.argv[4]):
    p = l.rstrip('\n').split('\t')
    if len(p) >= 4 and p[0].startswith('0x') and '__TEXT.__text' in p[1]:
        syms.append((int(p[0][:-1], 16), p[2]))
syms.sort(); keys = [s[0] for s in syms]
want = set(int(a, 16) for a in sys.argv[5:])
md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM); md.detail = True; md.skipdata = True
code = cache.read(lo, hi - lo)
pages = {}   # reg -> (page, insn index)
hits = []
last = None
insns = [x for x in md.disasm(code, lo) if x.id != 0]; print("insns", len(insns), file=sys.stderr)
for n, i in enumerate(insns):
    if i.id == ARM64_INS_ADRP:
        pages[i.operands[0].reg] = (i.operands[1].imm, n)
        continue
    # memory/add uses
    cand = None
    if i.id == ARM64_INS_ADD and len(i.operands) == 3 and i.operands[2].type == ARM64_OP_IMM and i.operands[1].type == ARM64_OP_REG:
        r = i.operands[1].reg
        if r in pages and n - pages[r][1] <= 16:
            cand = pages[r][0] + i.operands[2].imm
    else:
        for o in i.operands:
            if o.type == ARM64_OP_MEM and o.mem.base in pages and n - pages[o.mem.base][1] <= 16 and o.mem.index == 0:
                cand = pages[o.mem.base][0] + o.mem.disp
    if cand is not None and cand in want:
        k = bisect.bisect_right(keys, i.address) - 1
        fn = syms[k] if k >= 0 else (0, '?')
        print('0x%x\t%s %s\t[0x%x target 0x%x]\t%s+0x%x' % (i.address, i.mnemonic, i.op_str, 0, cand, fn[1], i.address - fn[0]))
