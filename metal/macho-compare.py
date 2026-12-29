#!/usr/bin/env python3
"""Compare two thin arm64e Mach-O files and print a Markdown report.

Usage: macho-compare.py [--name LABEL] A B
  A = reference (shipped binary), B = rebuild.

Environment overrides: LLVM_OBJDUMP (reserved, currently unused),
LLVM_NM (default llvm-nm-23).
Exit code: 0 normally, 2 if a file cannot be parsed or is a fat file.
"""
import argparse
import hashlib
import os
import struct
import subprocess
import sys
from collections import Counter

LLVM_OBJDUMP = os.environ.get("LLVM_OBJDUMP", "llvm-objdump-23")  # reserved
LLVM_NM = os.environ.get("LLVM_NM", "llvm-nm-23")
LIST_CAP = 200
MAGIC64 = 0xFEEDFACF
FAT_MAGICS = (0xCAFEBABE, 0xBEBAFECA, 0xCAFEBABF, 0xBFBAFECA)

LC_NAMES = {
    0x1: "LC_SEGMENT", 0x2: "LC_SYMTAB", 0xB: "LC_DYSYMTAB", 0xC: "LC_LOAD_DYLIB",
    0xD: "LC_ID_DYLIB", 0xE: "LC_LOAD_DYLINKER", 0xF: "LC_ID_DYLINKER",
    0x12: "LC_SUB_FRAMEWORK", 0x14: "LC_SUB_CLIENT", 0x19: "LC_SEGMENT_64",
    0x1A: "LC_ROUTINES_64", 0x1B: "LC_UUID", 0x1D: "LC_CODE_SIGNATURE",
    0x1E: "LC_SEGMENT_SPLIT_INFO", 0x20: "LC_LAZY_LOAD_DYLIB",
    0x21: "LC_ENCRYPTION_INFO", 0x22: "LC_DYLD_INFO", 0x24: "LC_VERSION_MIN_MACOSX",
    0x25: "LC_VERSION_MIN_IPHONEOS", 0x26: "LC_FUNCTION_STARTS",
    0x27: "LC_DYLD_ENVIRONMENT", 0x29: "LC_DATA_IN_CODE", 0x2A: "LC_SOURCE_VERSION",
    0x2B: "LC_DYLIB_CODE_SIGN_DRS", 0x2C: "LC_ENCRYPTION_INFO_64",
    0x2D: "LC_LINKER_OPTION", 0x2E: "LC_LINKER_OPTIMIZATION_HINT",
    0x2F: "LC_VERSION_MIN_TVOS", 0x30: "LC_VERSION_MIN_WATCHOS", 0x31: "LC_NOTE",
    0x32: "LC_BUILD_VERSION",
    0x80000018: "LC_LOAD_WEAK_DYLIB", 0x8000001C: "LC_RPATH",
    0x8000001F: "LC_REEXPORT_DYLIB", 0x80000022: "LC_DYLD_INFO_ONLY",
    0x80000023: "LC_LOAD_UPWARD_DYLIB", 0x80000028: "LC_MAIN",
    0x80000033: "LC_DYLD_EXPORTS_TRIE", 0x80000034: "LC_DYLD_CHAINED_FIXUPS",
    0x80000035: "LC_FILESET_ENTRY",
}
DYLIB_KINDS = {0xC: "LC_LOAD_DYLIB", 0x80000018: "LC_LOAD_WEAK_DYLIB",
               0x8000001F: "LC_REEXPORT_DYLIB", 0x80000023: "LC_LOAD_UPWARD_DYLIB",
               0x20: "LC_LAZY_LOAD_DYLIB"}
VERSION_MIN = (0x24, 0x25, 0x2F, 0x30)
MH_FLAGS = [
    (0x1, "NOUNDEFS"), (0x2, "INCRLINK"), (0x4, "DYLDLINK"), (0x8, "BINDATLOAD"),
    (0x10, "PREBOUND"), (0x20, "SPLIT_SEGS"), (0x40, "LAZY_INIT"), (0x80, "TWOLEVEL"),
    (0x100, "FORCE_FLAT"), (0x200, "NOMULTIDEFS"), (0x400, "NOFIXPREBINDING"),
    (0x800, "PREBINDABLE"), (0x1000, "ALLMODSBOUND"),
    (0x2000, "SUBSECTIONS_VIA_SYMBOLS"), (0x4000, "CANONICAL"),
    (0x8000, "WEAK_DEFINES"), (0x10000, "BINDS_TO_WEAK"),
    (0x20000, "ALLOW_STACK_EXECUTION"), (0x40000, "ROOT_SAFE"),
    (0x80000, "SETUID_SAFE"), (0x100000, "NO_REEXPORTED_DYLIBS"), (0x200000, "PIE"),
    (0x400000, "DEAD_STRIPPABLE_DYLIB"), (0x800000, "HAS_TLV_DESCRIPTORS"),
    (0x1000000, "NO_HEAP_EXECUTION"), (0x2000000, "APP_EXTENSION_SAFE"),
    (0x4000000, "NLIST_OUTOFSYNC_WITH_DYLDINFO"), (0x8000000, "SIM_SUPPORT"),
    (0x80000000, "DYLIB_IN_CACHE"),
]
FILETYPES = {1: "MH_OBJECT", 2: "MH_EXECUTE", 6: "MH_DYLIB", 7: "MH_DYLINKER",
             8: "MH_BUNDLE", 9: "MH_DYLIB_STUB", 10: "MH_DSYM", 11: "MH_KEXT_BUNDLE"}
CPUTYPES = {0x0100000C: "ARM64", 0x01000007: "X86_64", 0x0200000C: "ARM64_32"}
PLATFORMS = {1: "macOS", 2: "iOS", 3: "tvOS", 4: "watchOS", 5: "bridgeOS",
             6: "macCatalyst", 7: "iOSSimulator", 8: "tvOSSimulator",
             9: "watchOSSimulator", 10: "driverKit", 11: "visionOS",
             12: "visionOSSimulator"}
TOOLS = {1: "clang", 2: "swift", 3: "ld", 4: "lld"}
PTR_FORMATS = {1: "ARM64E", 2: "PTR_64", 3: "PTR_32", 4: "PTR_32_CACHE",
               5: "PTR_32_FIRMWARE", 6: "PTR_64_OFFSET", 7: "ARM64E_KERNEL",
               8: "PTR_64_KERNEL_CACHE", 9: "ARM64E_USERLAND", 10: "ARM64E_FIRMWARE",
               11: "X86_64_KERNEL_CACHE", 12: "ARM64E_USERLAND24"}
CS_SLOTS = {0: "CodeDirectory", 1: "Info", 2: "Requirements", 3: "Resources",
            4: "Application", 5: "Entitlements", 6: "RepSpecific",
            7: "DER entitlements", 0x1000: "Alt CodeDirectory 0",
            0x1001: "Alt CodeDirectory 1", 0x1002: "Alt CodeDirectory 2",
            0x1003: "Alt CodeDirectory 3", 0x1004: "Alt CodeDirectory 4",
            0x10000: "CMS signature"}
CD_FLAGS = [(0x2, "adhoc"), (0x20000, "linker-signed"), (0x10000, "runtime"),
            (0x100, "host"), (0x200, "adhoc-alt"), (0x400, "force-hard"),
            (0x800, "force-kill"), (0x1000, "force-expiration"),
            (0x2000, "restrict"), (0x4000, "enforcement"),
            (0x8000, "library-validation")]
HASH_TYPES = {1: "SHA-1", 2: "SHA-256", 3: "SHA-256 (truncated)", 4: "SHA-384"}
HASHLIB = {1: "sha1", 2: "sha256", 3: "sha256", 4: "sha384"}
OBJC_STR_SECTS = ["__objc_classname", "__objc_methname", "__objc_methtype"]
OBJC_PTR_SECTS = ["__objc_classlist", "__objc_protolist", "__objc_catlist",
                  "__objc_nlclslist", "__objc_selrefs", "__objc_classrefs",
                  "__objc_superrefs"]

DIFFS = []  # list of (expected_bool, text)


class ParseError(Exception):
    pass


# ---------------------------------------------------------------- parsing

def cstr(d, off, end=None):
    stop = d.find(b"\0", off, end if end is not None else len(d))
    if stop < 0:
        stop = end if end is not None else len(d)
    return d[off:stop].decode("utf-8", "replace")


def vers(v):
    return "%d.%d.%d" % (v >> 16, (v >> 8) & 0xFF, v & 0xFF)


def srcvers(v):
    return "%d.%d.%d.%d.%d" % (v >> 40, (v >> 30) & 0x3FF, (v >> 20) & 0x3FF,
                               (v >> 10) & 0x3FF, v & 0x3FF)


class Macho:
    def __init__(self, path):
        self.path = path
        with open(path, "rb") as f:
            self.d = f.read()
        d = self.d
        self.size = len(d)
        if len(d) < 32:
            raise ParseError("file too small")
        magic = struct.unpack_from("<I", d, 0)[0]
        if magic in FAT_MAGICS:
            raise ParseError("fat (universal) file, thin arm64e input required")
        if magic != MAGIC64:
            raise ParseError("not a thin 64-bit little-endian Mach-O (magic 0x%08x)" % magic)
        (self.magic, self.cputype, self.cpusubtype, self.filetype, self.ncmds,
         self.sizeofcmds, self.flags, _res) = struct.unpack_from("<8I", d, 0)
        self.cmds, self.segs, self.sects = [], [], []
        self.dylibs, self.rpaths, self.builds, self.vmins = [], [], [], []
        self.uuid = self.source = None
        self.codesig = self.chained = self.dyldinfo = self.exports_trie = None
        self.parse_cmds()

    def parse_cmds(self):
        d, off = self.d, 32
        for _ in range(self.ncmds):
            if off + 8 > len(d):
                break
            cmd, size = struct.unpack_from("<II", d, off)
            if size < 8 or off + size > len(d):
                break
            name = LC_NAMES.get(cmd, "0x%x" % cmd)
            self.cmds.append({"cmd": cmd, "name": name, "size": size, "off": off})
            self.parse_one(cmd, off, size)
            off += size

    def parse_one(self, cmd, off, size):
        d = self.d
        if cmd == 0x19:
            sn = cstr(d, off + 8, off + 24)
            vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, flags = \
                struct.unpack_from("<4Qi i I I".replace(" ", ""), d, off + 24)
            self.segs.append({"name": sn, "vmaddr": vmaddr, "vmsize": vmsize,
                              "fileoff": fileoff, "filesize": filesize,
                              "maxprot": maxprot, "initprot": initprot,
                              "nsects": nsects, "flags": flags})
            so = off + 72
            for _ in range(nsects):
                if so + 80 > off + size:
                    break
                sect = cstr(d, so, so + 16)
                seg = cstr(d, so + 16, so + 32)
                addr, ssize = struct.unpack_from("<QQ", d, so + 32)
                soff, align, _ro, _nr, sflags = struct.unpack_from("<5I", d, so + 48)
                self.sects.append({"sectname": sect, "segname": seg, "addr": addr,
                                   "size": ssize, "offset": soff, "align": align,
                                   "flags": sflags})
                so += 80
        elif cmd in (0xD, 0xC, 0x80000018, 0x8000001F, 0x80000023, 0x20):
            nameoff, _ts, cur, compat = struct.unpack_from("<4I", d, off + 8)
            kind = "LC_ID_DYLIB" if cmd == 0xD else DYLIB_KINDS[cmd]
            self.dylibs.append((kind, cstr(d, off + nameoff, off + size),
                                vers(cur), vers(compat)))
        elif cmd == 0x8000001C:
            nameoff = struct.unpack_from("<I", d, off + 8)[0]
            self.rpaths.append(cstr(d, off + nameoff, off + size))
        elif cmd == 0x1B:
            self.uuid = d[off + 8:off + 24].hex()
        elif cmd == 0x32:
            plat, minos, sdk, ntools = struct.unpack_from("<4I", d, off + 8)
            tools = []
            for i in range(ntools):
                if off + 24 + 8 * i + 8 > off + size:
                    break
                tools.append(struct.unpack_from("<II", d, off + 24 + 8 * i))
            self.builds.append({"platform": plat, "minos": minos, "sdk": sdk,
                                "tools": tools})
        elif cmd in VERSION_MIN:
            v, sdk = struct.unpack_from("<II", d, off + 8)
            self.vmins.append((LC_NAMES[cmd], vers(v), vers(sdk)))
        elif cmd == 0x2A:
            self.source = srcvers(struct.unpack_from("<Q", d, off + 8)[0])
        elif cmd == 0x1D:
            self.codesig = struct.unpack_from("<II", d, off + 8)
        elif cmd == 0x80000034:
            self.chained = struct.unpack_from("<II", d, off + 8)
        elif cmd in (0x22, 0x80000022):
            self.dyldinfo = LC_NAMES[cmd]
        elif cmd == 0x80000033:
            self.exports_trie = True

    # ---- helpers on sections
    def find_sect(self, sectname):
        c = [s for s in self.sects if s["sectname"] == sectname]
        if not c:
            return None
        for s in c:
            if s["size"] > 0:
                return s
        return c[0]

    def sect_bytes(self, s):
        if s is None or (s["flags"] & 0xFF) in (0x1, 0xC, 0x12) or s["offset"] == 0:
            return b""
        return self.d[s["offset"]:s["offset"] + s["size"]]

    def sect_strings(self, sectname):
        s = self.find_sect(sectname)
        if s is None:
            return None
        return set(x.decode("utf-8", "replace")
                   for x in self.sect_bytes(s).split(b"\0") if x)

    def load_dylib_names(self):
        return [n for (k, n, _c, _p) in self.dylibs if k != "LC_ID_DYLIB"]

    # ---- chained fixups
    def parse_chained(self):
        if not self.chained:
            return None
        d, base = self.d, self.chained[0]
        res = {"error": None, "formats": {}, "imports": []}
        try:
            (ver, starts_off, imp_off, sym_off, count, imp_fmt,
             sym_fmt) = struct.unpack_from("<7I", d, base)
            res.update(version=ver, imports_count=count, imports_format=imp_fmt,
                       symbols_format=sym_fmt)
            sb = base + starts_off
            segcount = struct.unpack_from("<I", d, sb)[0]
            for i in range(segcount):
                so = struct.unpack_from("<I", d, sb + 4 + 4 * i)[0]
                if so == 0 or i >= len(self.segs):
                    continue
                pf = struct.unpack_from("<H", d, sb + so + 6)[0]
                res["formats"].setdefault(self.segs[i]["name"], set()).add(pf)
            stride = {1: 4, 2: 8, 3: 16}.get(imp_fmt)
            if stride is None:
                res["error"] = "unknown imports_format %d" % imp_fmt
                return res
            for i in range(count):
                p = base + imp_off + stride * i
                if imp_fmt == 3:
                    v = struct.unpack_from("<Q", d, p)[0]
                    ordinal, weak, noff = v & 0xFFFF, (v >> 16) & 1, v >> 32
                    if ordinal >= 0xFFF0:
                        ordinal -= 0x10000
                else:
                    v = struct.unpack_from("<I", d, p)[0]
                    ordinal, weak, noff = v & 0xFF, (v >> 8) & 1, v >> 9
                    if ordinal >= 0xF0:
                        ordinal -= 0x100
                res["imports"].append((cstr(d, base + sym_off + noff), ordinal, weak))
        except struct.error as e:
            res["error"] = "truncated: %s" % e
        return res

    # ---- code signature
    def parse_signature(self):
        if not self.codesig:
            return None
        off, size = self.codesig
        d = self.d
        res = {"blobs": [], "cds": [], "error": None}
        try:
            magic, length, count = struct.unpack(">III", d[off:off + 12])
            if magic != 0xFADE0CC0:
                res["error"] = "bad SuperBlob magic 0x%08x" % magic
                return res
            for i in range(count):
                btype, boff = struct.unpack(">II", d[off + 12 + 8 * i:off + 20 + 8 * i])
                bmagic, blen = struct.unpack(">II", d[off + boff:off + boff + 8])
                res["blobs"].append((btype, blen))
                if bmagic == 0xFADE0C02:
                    res["cds"].append((btype, self.parse_cd(d[off + boff:off + boff + blen])))
        except struct.error as e:
            res["error"] = "truncated: %s" % e
        return res

    @staticmethod
    def parse_cd(b):
        (_m, length, version, flags, hash_off, ident_off, nspecial, ncode,
         code_limit) = struct.unpack(">9I", b[:36])
        hsize, htype, _plat, psize = struct.unpack(">4B", b[36:40])
        cd = {"version": version, "flags": flags, "hashSize": hsize,
              "hashType": htype, "pageSize": (1 << psize) if psize else 0,
              "nSlots": ncode, "nSpecialSlots": nspecial, "codeLimit": code_limit,
              "identifier": cstr(b, ident_off), "teamID": None}
        if version >= 0x20200:
            team_off = struct.unpack(">I", b[48:52])[0]
            if team_off:
                cd["teamID"] = cstr(b, team_off)
        if version >= 0x20400 and len(b) >= 88:
            cd["execSegBase"], cd["execSegLimit"], cd["execSegFlags"] = \
                struct.unpack(">3Q", b[64:88])
        algo = HASHLIB.get(htype)
        cd["cdhash"] = hashlib.new(algo, b).digest()[:20].hex() if algo else "unknown hash type"
        return cd


# ---------------------------------------------------------------- output helpers

def esc(x):
    return str(x).replace("|", "\\|").replace("\n", " ")


def add_diff(expected, text):
    if len(text) > 300:
        text = text[:300] + "..."
    DIFFS.append((bool(expected), text))


def table(section, rows):
    """rows: (item, a, b, expected=False, ak=None, bk=None)."""
    print("| item | A | B | same? |")
    print("|---|---|---|---|")
    for row in rows:
        item, a, b = row[0], row[1], row[2]
        exp = row[3] if len(row) > 3 else False
        ak = row[4] if len(row) > 4 and row[4] is not None else a
        bk = row[5] if len(row) > 5 and row[5] is not None else b
        if ak == bk:
            same = "yes"
        else:
            same = "size differs" if exp == "size" else ("differs (expected)" if exp else "NO")
            add_diff(exp, "%s / %s: A=%s B=%s" % (section, item, a, b))
        print("| %s | %s | %s | %s |" % (esc(item), esc(a), esc(b), same))
    print()


def show_list(label, items):
    items = sorted(items)
    print("**%s** (%d):" % (label, len(items)))
    if not items:
        print("- (none)")
    for x in items[:LIST_CAP]:
        print("- `%s`" % x)
    if len(items) > LIST_CAP:
        print("- ... and %d more" % (len(items) - LIST_CAP))
    print()


def compare_sets(section, label, a, b):
    """a, b are sets or None (absent). Prints counts and difference lists."""
    sa, sb = a or set(), b or set()
    common = sa & sb
    print("- %s: A=%s B=%s common=%d" % (
        label, "absent" if a is None else len(sa),
        "absent" if b is None else len(sb), len(common)))
    print()
    show_list("%s only in A" % label, sa - sb)
    show_list("%s only in B" % label, sb - sa)
    if sa != sb or (a is None) != (b is None):
        add_diff(False, "%s / %s: %d only in A, %d only in B" % (
            section, label, len(sa - sb), len(sb - sa)))


def fmt_flags(v, table_):
    names = [n for bit, n in table_ if v & bit]
    return " ".join(names) if names else "-"


def ordinal_name(m, o):
    if o == 0:
        return "self"
    if o == -1:
        return "main executable"
    if o == -2:
        return "flat lookup"
    if o == -3:
        return "weak lookup"
    names = m.load_dylib_names()
    if 1 <= o <= len(names):
        return names[o - 1]
    return "ordinal %d (out of range)" % o


def run_nm(path, args):
    try:
        p = subprocess.run([LLVM_NM] + args + [path], capture_output=True,
                           text=True, timeout=300)
    except (OSError, subprocess.SubprocessError):
        return None
    if p.returncode != 0:
        return None
    out = set()
    for line in p.stdout.splitlines():
        line = line.strip()
        if not line or line.endswith(":"):
            continue
        out.add(line.split()[-1])
    return out


# ---------------------------------------------------------------- sections

def sec_header(A, B):
    print("## 1. Header\n")

    def cpu(m):
        return "0x%08x (%s)" % (m.cputype, CPUTYPES.get(m.cputype, "?"))

    def sub(m):
        low = {0: "ALL", 1: "V8", 2: "E (arm64e)"}.get(m.cpusubtype & 0xFFFFFF, "?")
        return "0x%08x (%s)" % (m.cpusubtype, low)

    def abi(m):
        b = (m.cpusubtype >> 24) & 0xFF
        return "0x%02x (ptrauth flag %s, abi version %d)" % (
            b, "set" if b & 0x80 else "clear", b & 0x0F)

    table("Header", [
        ("magic", "0x%08x" % A.magic, "0x%08x" % B.magic),
        ("cputype", cpu(A), cpu(B)),
        ("cpusubtype", sub(A), sub(B)),
        ("ptrauth ABI byte", abi(A), abi(B)),
        ("filetype", FILETYPES.get(A.filetype, hex(A.filetype)),
         FILETYPES.get(B.filetype, hex(B.filetype))),
        ("flags", "0x%08x" % A.flags, "0x%08x" % B.flags),
        ("flag names", fmt_flags(A.flags, MH_FLAGS), fmt_flags(B.flags, MH_FLAGS)),
        ("ncmds", A.ncmds, B.ncmds),
        ("sizeofcmds", A.sizeofcmds, B.sizeofcmds, "size"),
        ("file size", A.size, B.size, "size"),
    ])


def cmd_display(m):
    out = []
    seg_i = 0
    for c in m.cmds:
        if c["cmd"] == 0x19 and seg_i < len(m.segs):
            out.append("%s (%s)" % (c["name"], m.segs[seg_i]["name"]))
            seg_i += 1
        else:
            out.append(c["name"])
    return out


def sec_loadcmds(A, B):
    print("## 2. Load command sequence\n")
    la, lb = cmd_display(A), cmd_display(B)
    print("| # | A | B | same? |")
    print("|---|---|---|---|")
    for i in range(max(len(la), len(lb))):
        x = la[i] if i < len(la) else ""
        y = lb[i] if i < len(lb) else ""
        print("| %d | %s | %s | %s |" % (i, esc(x), esc(y), "yes" if x == y else "NO"))
    print()
    same = la == lb
    print("same sequence: %s\n" % ("yes" if same else "no"))
    if not same:
        add_diff(False, "Load commands / sequence differs (A has %d, B has %d)" % (len(la), len(lb)))
    ca = Counter(c["name"] for c in A.cmds)
    cb = Counter(c["name"] for c in B.cmds)
    only_a = {k: ca[k] - cb[k] for k in ca if ca[k] > cb[k]}
    only_b = {k: cb[k] - ca[k] for k in cb if cb[k] > ca[k]}
    print("only in A (multiset): %s" % (", ".join("%s x%d" % kv for kv in sorted(only_a.items())) or "none"))
    print("only in B (multiset): %s\n" % (", ".join("%s x%d" % kv for kv in sorted(only_b.items())) or "none"))
    if only_a or only_b:
        add_diff(False, "Load commands / multiset: only in A %s, only in B %s" % (only_a, only_b))


def build_rows(A, B):
    rows = []
    ba = A.builds[0] if A.builds else None
    bb = B.builds[0] if B.builds else None

    def pl(x):
        return "absent" if x is None else "%d (%s)" % (x["platform"], PLATFORMS.get(x["platform"], "?"))

    def g(x, k):
        return "absent" if x is None else vers(x[k])
    rows.append(("LC_BUILD_VERSION platform", pl(ba), pl(bb)))
    rows.append(("LC_BUILD_VERSION minos", g(ba, "minos"), g(bb, "minos")))
    rows.append(("LC_BUILD_VERSION sdk", g(ba, "sdk"), g(bb, "sdk")))
    ta = dict(ba["tools"]) if ba else {}
    tb = dict(bb["tools"]) if bb else {}
    for t in sorted(set(ta) | set(tb)):
        label = "tool %d (%s) version" % (t, TOOLS.get(t, "?"))
        both = t in ta and t in tb
        rows.append((label, vers(ta[t]) if t in ta else "absent",
                     vers(tb[t]) if t in tb else "absent", both))
    for i in range(max(len(A.builds), len(B.builds)) - 1 if len(A.builds) > 1 or len(B.builds) > 1 else 0):
        pass  # extra LC_BUILD_VERSION commands are not expected; first one is compared
    ma = A.vmins[0] if A.vmins else None
    mb = B.vmins[0] if B.vmins else None
    if ma or mb:
        rows.append(("LC_VERSION_MIN_* command", ma[0] if ma else "absent", mb[0] if mb else "absent"))
        rows.append(("LC_VERSION_MIN_* version", ma[1] if ma else "absent", mb[1] if mb else "absent"))
        rows.append(("LC_VERSION_MIN_* sdk", ma[2] if ma else "absent", mb[2] if mb else "absent"))
    rows.append(("LC_SOURCE_VERSION", A.source or "absent", B.source or "absent", True))
    rows.append(("LC_UUID", A.uuid or "absent", B.uuid or "absent", True))
    return rows


def sec_build(A, B):
    print("## 3. Build version, source version, UUID\n")
    table("Build version", build_rows(A, B))


def dylib_str(t):
    return "%s %s (cur %s, compat %s)" % t


def sec_dylibs(A, B):
    print("## 4. Dylibs and rpaths\n")
    la, lb = A.dylibs, B.dylibs
    rows = []
    for i in range(max(len(la), len(lb))):
        x = dylib_str(la[i]) if i < len(la) else "absent"
        y = dylib_str(lb[i]) if i < len(lb) else "absent"
        rows.append(("#%d" % i, x, y))
    table("Dylibs", rows)
    print("same list in the same order: %s" % ("yes" if la == lb else "no"))
    print("same set: %s\n" % ("yes" if set(la) == set(lb) else "no"))
    show_list("dylib entries only in A", [dylib_str(t) for t in set(la) - set(lb)])
    show_list("dylib entries only in B", [dylib_str(t) for t in set(lb) - set(la)])
    ra, rb = A.rpaths, B.rpaths
    print("### LC_RPATH\n")
    rows = []
    for i in range(max(len(ra), len(rb))):
        rows.append(("#%d" % i, ra[i] if i < len(ra) else "absent",
                     rb[i] if i < len(rb) else "absent"))
    if rows:
        table("RPATH", rows)
    else:
        print("absent in both\n")
    print("same rpath list in the same order: %s" % ("yes" if ra == rb else "no"))
    print("same rpath set: %s\n" % ("yes" if set(ra) == set(rb) else "no"))
    if la != lb:
        add_diff(False, "Dylibs / list differs (same set: %s)" % (set(la) == set(lb)))
    if ra != rb:
        add_diff(False, "Dylibs / rpath list differs: A=%s B=%s" % (ra, rb))


def sec_segments(A, B):
    print("## 5. Segments and sections\n")
    sa = {s["name"]: s for s in A.segs}
    sb = {s["name"]: s for s in B.segs}
    names = list(sa) + [n for n in sb if n not in sa]
    rows = []
    for n in names:
        x, y = sa.get(n), sb.get(n)
        if x is None or y is None:
            rows.append(("segment %s present" % n, "yes" if x else "absent", "yes" if y else "absent"))
            continue
        for k in ("vmaddr", "vmsize", "fileoff", "filesize"):
            rows.append(("%s %s" % (n, k), "0x%x" % x[k], "0x%x" % y[k], "size"))
        for k in ("maxprot", "initprot", "flags", "nsects"):
            rows.append(("%s %s" % (n, k), "0x%x" % x[k], "0x%x" % y[k]))
    table("Segments", rows)
    ka = {"%s,%s" % (s["segname"], s["sectname"]): s for s in A.sects}
    kb = {"%s,%s" % (s["segname"], s["sectname"]): s for s in B.sects}
    keys = list(ka) + [k for k in kb if k not in ka]
    rows = []
    for k in keys:
        x, y = ka.get(k), kb.get(k)
        if x is None or y is None:
            rows.append(("%s present" % k, "yes" if x else "absent", "yes" if y else "absent"))
            continue
        for f in ("addr", "size", "offset"):
            rows.append(("%s %s" % (k, f), "0x%x" % x[f], "0x%x" % y[f], "size"))
        rows.append(("%s align" % k, "2^%d" % x["align"], "2^%d" % y["align"]))
        rows.append(("%s flags" % k,
                     "type 0x%02x attr 0x%06x" % (x["flags"] & 0xFF, x["flags"] >> 8),
                     "type 0x%02x attr 0x%06x" % (y["flags"] & 0xFF, y["flags"] >> 8)))
    table("Sections", rows)


def pf_str(s):
    return ", ".join("%d %s" % (p, PTR_FORMATS.get(p, "?")) for p in sorted(s)) if s else "absent"


def sec_fixups(A, B, CA, CB):
    print("## 6. Fixup format\n")
    rows = [
        ("LC_DYLD_CHAINED_FIXUPS", "present" if A.chained else "absent", "present" if B.chained else "absent"),
        ("LC_DYLD_INFO(_ONLY)", A.dyldinfo or "absent", B.dyldinfo or "absent"),
        ("LC_DYLD_EXPORTS_TRIE", "present" if A.exports_trie else "absent",
         "present" if B.exports_trie else "absent"),
    ]
    for k in ("version", "imports_count", "imports_format", "symbols_format"):
        va = CA.get(k, "absent") if CA else "absent"
        vb = CB.get(k, "absent") if CB else "absent"
        rows.append(("chained fixups_%s" % k if k == "version" else "chained %s" % k, va, vb))
    for who, c in (("A", CA), ("B", CB)):
        if c and c.get("error"):
            rows.append(("chained parse error (%s)" % who, c["error"], "") if who == "A"
                        else ("chained parse error (B)", "", c["error"]))
    fa = CA["formats"] if CA else {}
    fb = CB["formats"] if CB else {}
    for seg in list(fa) + [s for s in fb if s not in fa]:
        rows.append(("pointer_format in %s" % seg, pf_str(fa.get(seg)), pf_str(fb.get(seg))))
    table("Fixups", rows)


def sec_symbols(A, B, CA, CB):
    print("## 7. Symbols\n")
    ua, ub = run_nm(A.path, ["-u"]), run_nm(B.path, ["-u"])
    ea, eb = run_nm(A.path, ["-gU"]), run_nm(B.path, ["-gU"])
    if None in (ua, ub, ea, eb):
        print("note: %s failed for at least one file; failed sets are shown as absent.\n" % LLVM_NM)
    print("### Undefined (imported) symbols from llvm-nm\n")
    compare_sets("Symbols", "undefined", ua, ub)
    print("### Exported defined symbols from llvm-nm\n")
    compare_sets("Symbols", "exported", ea, eb)
    print("### Chained-fixups imports (symbol, library, weak)\n")
    if not CA and not CB:
        print("absent in both\n")
        return

    def imap(m, c):
        out = {}
        for name, o, weak in (c["imports"] if c else []):
            out.setdefault(name, set()).add((ordinal_name(m, o), bool(weak)))
        return out
    ia, ib = imap(A, CA), imap(B, CB)
    print("- imports: A=%s B=%s common=%d\n" % (
        len(ia) if CA else "absent", len(ib) if CB else "absent", len(set(ia) & set(ib))))
    show_list("chained imports only in A", set(ia) - set(ib))
    show_list("chained imports only in B", set(ib) - set(ia))
    diff = sorted(n for n in set(ia) & set(ib) if ia[n] != ib[n])
    print("**symbols whose library or weak flag differs** (%d):" % len(diff))
    if not diff:
        print("- (none)")
    for n in diff[:LIST_CAP]:
        print("- `%s`: A=%s B=%s" % (n, sorted(ia[n]), sorted(ib[n])))
    if len(diff) > LIST_CAP:
        print("- ... and %d more" % (len(diff) - LIST_CAP))
    print()
    if set(ia) != set(ib):
        add_diff(False, "Chained imports / %d only in A, %d only in B" % (
            len(set(ia) - set(ib)), len(set(ib) - set(ia))))
    if diff:
        add_diff(False, "Chained imports / %d symbols differ in library or weak flag" % len(diff))


def imageinfo(m):
    s = m.find_sect("__objc_imageinfo")
    if s is None:
        return "absent"
    b = m.sect_bytes(s)
    if len(b) < 8:
        return "short (%d bytes)" % len(b)
    ver, flags = struct.unpack("<II", b[:8])
    bits = []
    for bit, n in ((0x1, "IsReplacement"), (0x2, "SupportsGC"), (0x4, "RequiresGC"),
                   (0x8, "OptimizedByDyld"), (0x10, "CorrectedSynthesize"),
                   (0x20, "IsSimulated"), (0x40, "HasCategoryClassProperties"),
                   (0x80, "OptimizedByDyldClosure")):
        if flags & bit:
            bits.append(n)
    bits.append("swift_unstable=0x%x" % ((flags >> 8) & 0xFF))
    bits.append("swift_stable=0x%x" % ((flags >> 16) & 0x7F))
    return "version %d, flags 0x%08x (%s)" % (ver, flags, ", ".join(bits))


def sec_objc(A, B):
    print("## 8. Objective-C\n")
    rows = []
    for name in OBJC_PTR_SECTS:
        cells, keys = [], []
        for m in (A, B):
            s = m.find_sect(name)
            if s is None:
                cells.append("absent")
                keys.append("absent")
            else:
                cells.append("%d [%s]" % (s["size"] // 8, s["segname"]))
                keys.append(s["size"] // 8)
        rows.append(("%s entries" % name, cells[0], cells[1], False, keys[0], keys[1]))
    rows.append(("__objc_imageinfo", imageinfo(A), imageinfo(B)))
    table("ObjC", rows)
    for name in OBJC_STR_SECTS:
        print("### %s strings\n" % name)
        compare_sets("ObjC", name, A.sect_strings(name), B.sect_strings(name))
    print("### ObjC class symbols (from llvm-nm)\n")
    for label, args in (("defined", ["-gU"]), ("undefined", ["-u"])):
        sa, sb = run_nm(A.path, args), run_nm(B.path, args)
        f = lambda s: None if s is None else set(
            x for x in s if x.startswith(("_OBJC_CLASS_$_", "_OBJC_METACLASS_$_")))
        compare_sets("ObjC", "class symbols %s" % label, f(sa), f(sb))


def sec_signature(A, B, SA, SB):
    print("## 9. Code signature\n")
    if SA is None and SB is None:
        print("absent in both\n")
        return
    rows = [("LC_CODE_SIGNATURE", "present" if SA else "absent", "present" if SB else "absent")]
    for who, s in (("A", SA), ("B", SB)):
        if s and s.get("error"):
            rows.append(("parse error (%s)" % who, s["error"] if who == "A" else "",
                         s["error"] if who == "B" else ""))
    ba = dict(SA["blobs"]) if SA else {}
    bb = dict(SB["blobs"]) if SB else {}
    for t in sorted(set(ba) | set(bb)):
        label = "blob %s (0x%x)" % (CS_SLOTS.get(t, "unknown"), t)
        is_cd = t == 0 or 0x1000 <= t < 0x1005
        rows.append((label + " size", ba.get(t, "absent"), bb.get(t, "absent"),
                     "size" if (is_cd and t in ba and t in bb) else False))
    cms_a = "present, %d bytes" % ba[0x10000] if 0x10000 in ba else "absent"
    cms_b = "present, %d bytes" % bb[0x10000] if 0x10000 in bb else "absent"
    rows.append(("CMS blob", cms_a, cms_b, False, 0x10000 in ba, 0x10000 in bb))
    cda = dict(SA["cds"]) if SA else {}
    cdb = dict(SB["cds"]) if SB else {}
    for t in sorted(set(cda) | set(cdb)):
        x, y = cda.get(t), cdb.get(t)
        tag = "CD 0x%x" % t
        if x is None or y is None:
            rows.append((tag + " present", "yes" if x else "absent", "yes" if y else "absent"))
            continue
        g = lambda k, fn=str: (fn(x[k]) if k in x else "absent", fn(y[k]) if k in y else "absent")
        hx = lambda v: "0x%x" % v
        rows.append((tag + " version",) + g("version", hx))
        rows.append((tag + " flags", "0x%x (%s)" % (x["flags"], fmt_flags(x["flags"], CD_FLAGS)),
                     "0x%x (%s)" % (y["flags"], fmt_flags(y["flags"], CD_FLAGS)),
                     False, x["flags"], y["flags"]))
        rows.append((tag + " hashType", "%d (%s)" % (x["hashType"], HASH_TYPES.get(x["hashType"], "?")),
                     "%d (%s)" % (y["hashType"], HASH_TYPES.get(y["hashType"], "?")),
                     False, x["hashType"], y["hashType"]))
        rows.append((tag + " hashSize",) + g("hashSize"))
        rows.append((tag + " pageSize",) + g("pageSize"))
        rows.append((tag + " nSlots (code)",) + g("nSlots") + (True,))
        rows.append((tag + " nSpecialSlots",) + g("nSpecialSlots"))
        rows.append((tag + " codeLimit",) + g("codeLimit") + (True,))
        rows.append((tag + " identifier", x["identifier"], y["identifier"]))
        rows.append((tag + " teamID", x["teamID"] or "none", y["teamID"] or "none"))
        for k in ("execSegBase", "execSegFlags"):
            rows.append((tag + " " + k,) + g(k, hx))
        rows.append((tag + " execSegLimit",) + g("execSegLimit", hx) + (True,))
        rows.append((tag + " CDHash", x["cdhash"], y["cdhash"], True))
    table("Signature", rows)


def sec_summary():
    print("## 10. Summary\n")
    exp = [t for e, t in DIFFS if e]
    oth = [t for e, t in DIFFS if not e]
    print("### Expected to differ in a rebuild (sizes, offsets, UUID, CDHash, tool versions)\n")
    for t in exp:
        print("- %s" % t)
    if not exp:
        print("- (none)")
    print("\n### Other differences\n")
    for t in oth:
        print("- %s" % t)
    if not oth:
        print("- (none)")
    print()


def main():
    ap = argparse.ArgumentParser(description="Compare two thin arm64e Mach-O files")
    ap.add_argument("--name", default=None, help="label for the report title")
    ap.add_argument("a", metavar="A", help="reference binary")
    ap.add_argument("b", metavar="B", help="rebuilt binary")
    args = ap.parse_args()
    try:
        A, B = Macho(args.a), Macho(args.b)
    except (ParseError, OSError, struct.error) as e:
        sys.stderr.write("macho-compare: cannot parse input: %s\n" % e)
        return 2
    print("# Mach-O comparison%s\n" % (": " + args.name if args.name else ""))
    print("- A (reference): `%s`" % args.a)
    print("- B (rebuild): `%s`\n" % args.b)
    CA, CB = A.parse_chained(), B.parse_chained()
    SA, SB = A.parse_signature(), B.parse_signature()
    sec_header(A, B)
    sec_loadcmds(A, B)
    sec_build(A, B)
    sec_dylibs(A, B)
    sec_segments(A, B)
    sec_fixups(A, B, CA, CB)
    sec_symbols(A, B, CA, CB)
    sec_objc(A, B)
    sec_signature(A, B, SA, SB)
    sec_summary()
    return 0


if __name__ == "__main__":
    sys.exit(main())
