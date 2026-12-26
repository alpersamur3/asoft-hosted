#!/usr/bin/env python3
"""Tool for "boot add-on" files (magic NGPUADD2) and CDHash lists.

Subcommands: list, cdhash, merge, verify.  Standard library only.

Exit codes: 0 success; 1 verify/list/cdhash found something invalid;
2 merge refusal, usage error or I/O error.
"""

import argparse
import hashlib
import os
import re
import struct
import sys
import tempfile
import zlib

MAGIC = b"NGPUADD2"
MAX_I31 = 2**31 - 1
MACHO64_MAGIC_LE = b"\xcf\xfa\xed\xfe"

DEFAULT_CONF = (
    "arg=/private/var/oneios/sapd/sapd-ios\n"
    "env=SAPD_HOME=/private/var/oneios/state/sapd\n"
    "keepalive=1\n"
    "throttle=5\n"
)

LEAF_RE = re.compile(r"[A-Za-z0-9_-][A-Za-z0-9._-]{0,46}")
COMP_RE = re.compile(r"[A-Za-z0-9_-][A-Za-z0-9._-]*")
CDHASH_LINE_RE = re.compile(r"([0-9a-f]{40}) (\S.*)")


class AddonError(ValueError):
    """Raised for any invalid add-on, Mach-O or list."""


def pad8(n):
    return (n + 7) & ~7


class Entry:
    """One add-on entry.  `stream` is the packed (zlib) bytes without padding.

    `raw` holds the exact original bytes (header, name, stream, padding) when
    the entry came from parse(), so it can be copied byte for byte.
    """

    def __init__(self, name, mode, size, stream, raw=None):
        self.name = name
        self.mode = mode
        self.size = size
        self.stream = stream
        self._raw = raw

    @property
    def raw(self):
        if self._raw is None:
            self._raw = build_entry(self.name, self.mode, self.size, self.stream)
        return self._raw

    @classmethod
    def from_data(cls, name, mode, data):
        return cls(name, mode, len(data), zlib.compress(data, 9))

    def __repr__(self):
        return "Entry(%r, %o, %d, packed=%d)" % (
            self.name, self.mode, self.size, len(self.stream))


def build_entry(name, mode, size, stream):
    nm = name.encode("latin-1") + b"\0"
    out = struct.pack("<IIQQ", len(nm), mode, size, len(stream))
    out += nm + b"\0" * (pad8(len(nm)) - len(nm))
    out += stream + b"\0" * (pad8(len(stream)) - len(stream))
    return out


def build(entries):
    body = b"".join(e.raw for e in entries)
    total = 24 + len(body)
    return MAGIC + struct.pack("<IIQ", len(entries), 0, total) + body


def parse(data):
    """Parse and structurally validate (all kernel rules except inflating)."""
    n = len(data)
    if n < 24:
        raise AddonError("file shorter than the 24-byte header")
    if data[:8] != MAGIC:
        raise AddonError("bad magic")
    count, _zero, total = struct.unpack_from("<IIQ", data, 8)
    if total != n:
        raise AddonError("total size field %d != file length %d" % (total, n))
    if not 1 <= count <= 4096:
        raise AddonError("entry count %d out of range 1..4096" % count)
    entries = []
    off = 24
    for i in range(count):
        where = "entry %d" % i
        if off + 24 > n:
            raise AddonError("%s: header does not fit in the file" % where)
        nb, mode, size, packed = struct.unpack_from("<IIQQ", data, off)
        if not 2 <= nb <= 160:
            raise AddonError("%s: name_bytes %d out of range 2..160" % (where, nb))
        if mode & ~0o777:
            raise AddonError("%s: mode %o has bits outside 0o777" % (where, mode))
        if size > MAX_I31:
            raise AddonError("%s: size too large" % where)
        if not 1 <= packed <= MAX_I31:
            raise AddonError("%s: packed length %d out of range" % (where, packed))
        name_off = off + 24
        stream_off = name_off + pad8(nb)
        end = stream_off + pad8(packed)
        if end > n:
            raise AddonError("%s: entry does not fit in the file" % where)
        nm = data[name_off:name_off + nb]
        if nm[-1] != 0:
            raise AddonError("%s: name is not NUL-terminated" % where)
        if 0 in nm[:-1]:
            raise AddonError("%s: NUL inside the name" % where)
        name = nm[:-1].decode("latin-1")
        if name.startswith("/"):
            raise AddonError("%s: name starts with '/'" % where)
        if ".." in name:
            raise AddonError("%s: name contains '..'" % where)
        stream = data[stream_off:stream_off + packed]
        entries.append(Entry(name, mode, size, stream, bytes(data[off:end])))
        off = end
    if off != n:
        raise AddonError("%d trailing bytes after the last entry" % (n - off))
    return entries


def inflate(entry):
    """Inflate an entry's stream; must give exactly entry.size bytes."""
    d = zlib.decompressobj()
    try:
        out = d.decompress(entry.stream, entry.size + 1)
    except zlib.error as exc:
        raise AddonError("%s: bad zlib stream (%s)" % (entry.name, exc))
    if not d.eof:
        if len(out) > entry.size:
            raise AddonError("%s: stream inflates to more than %d bytes"
                             % (entry.name, entry.size))
        raise AddonError("%s: truncated zlib stream" % entry.name)
    if d.unused_data or d.unconsumed_tail:
        raise AddonError("%s: trailing input after the zlib stream" % entry.name)
    if len(out) != entry.size:
        raise AddonError("%s: stream inflates to %d bytes, size field says %d"
                         % (entry.name, len(out), entry.size))
    return out


def validate(data):
    """Kernel validation plus inflate check.  Returns the entries."""
    entries = parse(data)
    for e in entries:
        inflate(e)
    return entries


def service_name_valid(name, mode, size):
    """Rules for entries under oneios/."""
    if not name.startswith("oneios/"):
        return False
    if name.startswith("oneios/services.d/") and name.endswith(".conf"):
        leaf = name[len("oneios/services.d/"):-len(".conf")]
        return bool(LEAF_RE.fullmatch(leaf)) and mode == 0o644 and size != 0
    if name.startswith("oneios/enabled/"):
        leaf = name[len("oneios/enabled/"):]
        return bool(LEAF_RE.fullmatch(leaf)) and mode == 0o644 and size == 0
    if name == "oneios/bin/oneios-init":
        return mode == 0o755 and size != 0
    if name.startswith("oneios/sapd/"):
        path = name[len("oneios/sapd/"):]
        comps = path.split("/")
        if not all(COMP_RE.fullmatch(c) for c in comps):
            return False
        return mode in (0o644, 0o755)
    return False


# ---------------------------------------------------------------- Mach-O

def macho_cdhash(data):
    """CDHash (20 bytes, hex) of a signed thin 64-bit little-endian Mach-O."""
    if len(data) < 32:
        raise AddonError("file too short for a Mach-O")
    magic = data[:4]
    if magic in (b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca",
                 b"\xca\xfe\xba\xbf", b"\xbf\xba\xfe\xca"):
        raise AddonError("fat (universal) Mach-O is not supported; use a thin file")
    if magic != MACHO64_MAGIC_LE:
        raise AddonError("not a thin 64-bit little-endian Mach-O")
    ncmds, sizeofcmds = struct.unpack_from("<II", data, 16)
    off = 32
    end = off + sizeofcmds
    if end > len(data):
        raise AddonError("load commands run past the end of the file")
    sig = None
    for _ in range(ncmds):
        if off + 8 > end:
            raise AddonError("truncated load command list")
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > end:
            raise AddonError("bad load command size")
        if cmd == 0x1D:
            if cmdsize < 16:
                raise AddonError("short LC_CODE_SIGNATURE")
            sig = struct.unpack_from("<II", data, off + 8)
            break
        off += cmdsize
    if sig is None:
        raise AddonError("unsigned Mach-O (no LC_CODE_SIGNATURE)")
    dataoff, datasize = sig
    if datasize < 12 or dataoff + datasize > len(data):
        raise AddonError("code signature lies outside the file")
    blob = data[dataoff:dataoff + datasize]
    bmagic, blen, count = struct.unpack_from(">III", blob, 0)
    if bmagic != 0xFADE0CC0:
        raise AddonError("code signature is not an embedded SuperBlob")
    if blen > len(blob) or 12 + count * 8 > blen:
        raise AddonError("bad SuperBlob length or count")
    cands = []  # (slot type, CodeDirectory bytes, hashType)
    for i in range(count):
        stype, soff = struct.unpack_from(">II", blob, 12 + i * 8)
        if stype != 0 and not 0x1000 <= stype <= 0x1005:
            continue
        if soff + 8 > blen:
            raise AddonError("blob offset outside the SuperBlob")
        cmagic, clen = struct.unpack_from(">II", blob, soff)
        if cmagic != 0xFADE0C02:
            raise AddonError("slot 0x%x is not a CodeDirectory" % stype)
        if clen < 38 or soff + clen > blen:
            raise AddonError("bad CodeDirectory length")
        cd = blob[soff:soff + clen]
        cands.append((stype, cd, cd[37]))
    if not cands:
        raise AddonError("no CodeDirectory in the signature")
    pick = None
    for c in cands:
        if c[2] == 2:
            pick = c
            break
    if pick is None:
        for c in cands:
            if c[0] == 0:
                pick = c
                break
    if pick is None:
        pick = cands[0]
    _stype, cd, htype = pick
    if htype == 2:
        digest = hashlib.sha256(cd).digest()
    elif htype == 1:
        digest = hashlib.sha1(cd).digest()
    else:
        raise AddonError("unsupported CodeDirectory hashType %d" % htype)
    return digest[:20].hex()


def is_macho64(data):
    return data[:4] == MACHO64_MAGIC_LE


# ----------------------------------------------------------- CDHash lists

def parse_cdhashes(text):
    """Parse a CDHash list.  Returns a list of (hash, name)."""
    out = []
    for num, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        m = CDHASH_LINE_RE.fullmatch(line)
        if not m:
            raise AddonError(
                "cdhash list line %d: expected 40 lowercase hex digits, a space "
                "and a name" % num)
        out.append((m.group(1), m.group(2)))
    return out


# ------------------------------------------------------------------- I/O

def atomic_write(path, data):
    folder = os.path.dirname(os.path.abspath(path))
    fd, tmp = tempfile.mkstemp(dir=folder, prefix=".tmp-", suffix=".part")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.replace(tmp, path)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def read_bytes(path):
    with open(path, "rb") as f:
        return f.read()


def err(msg):
    print(msg, file=sys.stderr)


# --------------------------------------------------------------- commands

def cmd_list(args):
    try:
        entries = validate(read_bytes(args.addon))
    except (AddonError, OSError) as exc:
        err("invalid: %s" % exc)
        return 1
    total = 24 + sum(len(e.raw) for e in entries)
    for e in entries:
        print("%o %d %d %s" % (e.mode, e.size, len(e.stream), e.name))
    print("%d entries, %d bytes" % (len(entries), total))
    return 0


def cmd_cdhash(args):
    rc = 0
    for path in args.files:
        try:
            print("%s %s" % (macho_cdhash(read_bytes(path)), os.path.basename(path)))
        except (AddonError, OSError) as exc:
            err("%s: %s" % (path, exc))
            rc = 1
    return rc


def merge(base_data, base_cdtext, sapd, libs, conf, store_conf, disable):
    """Pure merge.  Returns (addon bytes, cdhash text, info dict).

    Raises AddonError on any refusal.
    """
    kept = []
    if base_data is not None:
        for e in validate(base_data):
            if not e.name.startswith("oneios/"):
                kept.append(e)
    base_lines = []
    known = set()
    if base_cdtext is not None:
        for h, _n in parse_cdhashes(base_cdtext):
            known.add(h)
        base_lines = base_cdtext.splitlines()

    new = []  # (name, mode, data)
    new.append(("oneios/services.d/sapd.conf", 0o644,
                conf if conf is not None else DEFAULT_CONF.encode("ascii")))
    if not disable:
        new.append(("oneios/enabled/sapd", 0o644, b""))
    new.append(("oneios/sapd/sapd-ios", 0o755, sapd))
    for libname, libdata in libs:
        if not COMP_RE.fullmatch(libname) or not libname.endswith(".dylib"):
            raise AddonError("bad --lib name %r (need a valid component ending "
                             "in .dylib)" % libname)
        new.append(("oneios/sapd/lib/" + libname, 0o755, libdata))
    if store_conf is not None:
        new.append(("oneios/sapd/store.conf", 0o644, store_conf))

    names = [n for n, _m, _d in new]
    if len(set(names)) != len(names):
        raise AddonError("duplicate appended entry names")
    added = []
    for name, mode, data in new:
        if not service_name_valid(name, mode, len(data)):
            raise AddonError("appended entry %s (mode %o, size %d) fails the "
                             "service name rules" % (name, mode, len(data)))
        added.append(Entry.from_data(name, mode, data))

    out = build(kept + added)
    validate(out)

    new_lines = []
    for name, _mode, data in new:
        if is_macho64(data):
            try:
                h = macho_cdhash(data)
            except AddonError as exc:
                raise AddonError("%s: %s" % (name, exc))
            if h not in known:
                known.add(h)
                new_lines.append("%s %s" % (h, name))
    text = "\n".join(base_lines + new_lines) + "\n"
    info = {"kept": len(kept), "added": len(added)}
    return out, text, info


def cmd_merge(args):
    try:
        base_data = read_bytes(args.base) if args.base else None
        base_cd = None
        if args.base_cdhashes:
            base_cd = read_bytes(args.base_cdhashes).decode("utf-8")
        sapd = read_bytes(args.sapd)
        libs = [(os.path.basename(p), read_bytes(p)) for p in args.lib]
        conf = read_bytes(args.conf) if args.conf else None
        store = read_bytes(args.store_conf) if args.store_conf else None
        if base_data is not None and base_cd is None:
            # warn only if the base has code that needs list lines
            if any(not e.name.startswith("oneios/") for e in validate(base_data)):
                err("warning: no --base-cdhashes given but the base has "
                    "non-service entries; its code needs its own list lines")
        out, text, info = merge(base_data, base_cd, sapd, libs, conf, store,
                                args.disable)
    except (AddonError, OSError, UnicodeDecodeError) as exc:
        err("refused: %s" % exc)
        return 2
    try:
        atomic_write(args.out, out)
        try:
            atomic_write(args.out_cdhashes, text.encode("utf-8"))
        except BaseException:
            try:
                os.unlink(args.out)
            except OSError:
                pass
            raise
    except OSError as exc:
        err("refused: cannot write output: %s" % exc)
        return 2
    print("entries kept from base: %d" % info["kept"])
    print("entries added: %d" % info["added"])
    print("total bytes: %d" % len(out))
    print("sha256 %s %s" % (hashlib.sha256(out).hexdigest(), args.out))
    print("sha256 %s %s" % (hashlib.sha256(text.encode("utf-8")).hexdigest(),
                            args.out_cdhashes))
    return 0


def cmd_verify(args):
    bad = 0
    try:
        data = read_bytes(args.addon)
        known = None
        if args.cdhashes:
            known = {h for h, _n in parse_cdhashes(
                read_bytes(args.cdhashes).decode("utf-8"))}
        entries = parse(data)
    except (AddonError, OSError, UnicodeDecodeError) as exc:
        err("invalid: %s" % exc)
        return 1
    for e in entries:
        try:
            content = inflate(e)
        except AddonError as exc:
            err("invalid: %s" % exc)
            bad += 1
            continue
        if e.name.startswith("oneios/") and not service_name_valid(
                e.name, e.mode, e.size):
            err("invalid: %s fails the service name rules" % e.name)
            bad += 1
        if known is not None and is_macho64(content):
            try:
                h = macho_cdhash(content)
            except AddonError as exc:
                err("invalid: %s: %s" % (e.name, exc))
                bad += 1
                continue
            if h in known:
                print("ok      %s %s" % (h, e.name))
            else:
                print("MISSING %s %s" % (h, e.name))
                bad += 1
    if bad:
        err("verify failed: %d problem(s)" % bad)
        return 1
    print("verify ok: %d entries" % len(entries))
    return 0


def make_parser():
    p = argparse.ArgumentParser(prog="sapd_addon.py", description=__doc__.splitlines()[0])
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("list", help="validate and list an add-on")
    s.add_argument("addon")
    s.set_defaults(fn=cmd_list)

    s = sub.add_parser("cdhash", help="print the CDHash of Mach-O files")
    s.add_argument("files", nargs="+", metavar="FILE")
    s.set_defaults(fn=cmd_cdhash)

    s = sub.add_parser("merge", help="add the sapd service to an add-on")
    s.add_argument("--base")
    s.add_argument("--base-cdhashes")
    s.add_argument("--sapd", required=True)
    s.add_argument("--lib", action="append", default=[])
    s.add_argument("--conf")
    s.add_argument("--store-conf")
    s.add_argument("--disable", action="store_true")
    s.add_argument("--out", required=True)
    s.add_argument("--out-cdhashes", required=True)
    s.set_defaults(fn=cmd_merge)

    s = sub.add_parser("verify", help="verify an add-on")
    s.add_argument("addon")
    s.add_argument("--cdhashes")
    s.set_defaults(fn=cmd_verify)
    return p


def main(argv=None):
    args = make_parser().parse_args(argv)
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
