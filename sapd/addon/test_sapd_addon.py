import contextlib
import glob
import hashlib
import io
import os
import struct
import sys
import tempfile
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import sapd_addon as sa  # noqa: E402

REAL = r"D:\asoft-android\tmp-oneios-sync\metal\local-build\cand0\NativeAdrenoMetal.gpuaddon"
if not os.path.exists(REAL):
    REAL = "/mnt/d/asoft-android/tmp-oneios-sync/metal/local-build/cand0/NativeAdrenoMetal.gpuaddon"


def E(name, data=b"x", mode=0o644, level=6):
    return sa.Entry(name, mode, len(data), zlib.compress(data, level))


def file_from_raw_entries(raw_entries, count=None, total=None, extra=b""):
    body = b"".join(raw_entries) + extra
    t = 24 + len(body) if total is None else total
    c = len(raw_entries) if count is None else count
    return sa.MAGIC + struct.pack("<IIQ", c, 0, t) + body


def raw(name_bytes_field=None, name=b"a\0", mode=0o644, size=1, packed_len=None,
        stream=None):
    stream = zlib.compress(b"x") if stream is None else stream
    pl = len(stream) if packed_len is None else packed_len
    nb = len(name) if name_bytes_field is None else name_bytes_field
    hdr = struct.pack("<IIQQ", nb, mode, size, pl)
    nm = name + b"\0" * (sa.pad8(len(name)) - len(name))
    st = stream + b"\0" * (sa.pad8(len(stream)) - len(stream))
    return hdr + nm + st


def make_macho(hash_type=2, alt=None, with_sig=True):
    """Minimal signed thin Mach-O. alt = hashType of an extra 0x1002 slot."""
    def cd(ht, fill):
        b = bytearray(88)
        struct.pack_into(">II", b, 0, 0xFADE0C02, len(b))
        b[37] = ht
        for i in range(44, 88):
            b[i] = fill
        return bytes(b)

    cds = [(0, cd(hash_type, 0x11))]
    if alt is not None:
        cds.append((0x1002, cd(alt, 0x22)))
    count = len(cds)
    off = 12 + 8 * count
    index = b""
    blobs = b""
    for t, c in cds:
        index += struct.pack(">II", t, off + len(blobs))
        blobs += c
    sb = struct.pack(">III", 0xFADE0CC0, off + len(blobs), count) + index + blobs
    if not with_sig:
        return struct.pack("<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 0, 0, 0, 0), cds
    lc = struct.pack("<IIII", 0x1D, 16, 48, len(sb))
    hdr = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 1, 16, 0, 0)
    return hdr + lc + sb, cds


def run(argv):
    out, errs = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(errs):
        rc = sa.main(argv)
    return rc, out.getvalue(), errs.getvalue()


class TestRoundTrip(unittest.TestCase):
    def test_round_trip(self):
        es = [E("addons/a.bin", b"hello" * 10), E("b", b""), E("dir/c", b"z" * 1000)]
        data = sa.build(es)
        self.assertEqual(struct.unpack_from("<Q", data, 16)[0], len(data))
        back = sa.parse(data)
        self.assertEqual([e.name for e in back], [e.name for e in es])
        self.assertEqual([e.size for e in back], [e.size for e in es])
        self.assertEqual(sa.build(back), data)
        sa.validate(data)
        self.assertEqual(sa.inflate(back[1]), b"")

    def test_empty_file_stream_is_8_bytes(self):
        self.assertEqual(len(zlib.compress(b"")), 8)


class TestValidate(unittest.TestCase):
    def bad(self, data, text=None):
        with self.assertRaises(sa.AddonError) as cm:
            sa.validate(data)
        if text:
            self.assertIn(text, str(cm.exception))

    def test_good_baseline(self):
        sa.validate(file_from_raw_entries([raw()]))

    def test_bad_magic(self):
        d = bytearray(file_from_raw_entries([raw()]))
        d[0] ^= 1
        self.bad(bytes(d), "magic")

    def test_wrong_total(self):
        self.bad(file_from_raw_entries([raw()], total=999), "total")

    def test_count_zero(self):
        self.bad(file_from_raw_entries([], count=0), "count")

    def test_count_too_big(self):
        self.bad(file_from_raw_entries([raw()], count=4097))

    def test_name_without_nul(self):
        self.bad(file_from_raw_entries([raw(name=b"ab", name_bytes_field=2)]), "NUL")

    def test_nul_inside_name(self):
        self.bad(file_from_raw_entries([raw(name=b"a\0b\0")]), "NUL")

    def test_name_bytes_range(self):
        self.bad(file_from_raw_entries([raw(name=b"\0", name_bytes_field=1)]))
        self.bad(file_from_raw_entries([raw(name=b"a" * 160 + b"\0")]))

    def test_leading_slash(self):
        self.bad(file_from_raw_entries([raw(name=b"/a\0")]), "'/'")

    def test_dotdot(self):
        self.bad(file_from_raw_entries([raw(name=b"a/../b\0")]), "..")
        self.bad(file_from_raw_entries([raw(name=b"a..b\0")]), "..")

    def test_mode_bits(self):
        self.bad(file_from_raw_entries([raw(mode=0o4755)]), "mode")
        self.bad(file_from_raw_entries([raw(mode=0o100644)]), "mode")

    def test_packed_zero(self):
        self.bad(file_from_raw_entries([raw(packed_len=0)]), "packed")

    def test_size_too_big(self):
        self.bad(file_from_raw_entries([raw(size=2**31)]), "size")

    def test_truncated(self):
        d = file_from_raw_entries([raw(), raw(name=b"b\0")])
        self.bad(d[:-9])
        # truncated with a consistent total: the last entry does not fit
        t = d[:-9]
        t = t[:16] + struct.pack("<Q", len(t)) + t[24:]
        self.bad(t, "fit")

    def test_trailing_bytes(self):
        self.bad(file_from_raw_entries([raw()], extra=b"\0" * 8), "trailing")

    def test_stream_wrong_size(self):
        self.bad(file_from_raw_entries([raw(size=5)]), "inflates")
        big = zlib.compress(b"y" * 100)
        self.bad(file_from_raw_entries([raw(size=10, stream=big)]), "more than")

    def test_stream_trailing_input(self):
        s = zlib.compress(b"x") + b"junk"
        self.bad(file_from_raw_entries([raw(stream=s)]), "trailing input")

    def test_stream_garbage(self):
        self.bad(file_from_raw_entries([raw(stream=b"notzlib!")]), "zlib")


class TestServiceNames(unittest.TestCase):
    def test_table(self):
        v = sa.service_name_valid
        L47 = "a" * 47
        L48 = "a" * 48
        cases = [
            ("oneios/services.d/sapd.conf", 0o644, 5, True),
            ("oneios/services.d/sapd.conf", 0o755, 5, False),
            ("oneios/services.d/sapd.conf", 0o644, 0, False),
            ("oneios/services.d/.conf", 0o644, 5, False),
            ("oneios/services.d/.hid.conf", 0o644, 5, False),
            ("oneios/services.d/sapd", 0o644, 5, False),
            ("oneios/services.d/%s.conf" % L47, 0o644, 5, True),
            ("oneios/services.d/%s.conf" % L48, 0o644, 5, False),
            ("oneios/services.d/a/b.conf", 0o644, 5, False),
            ("oneios/enabled/sapd", 0o644, 0, True),
            ("oneios/enabled/sapd", 0o644, 1, False),
            ("oneios/enabled/sapd", 0o755, 0, False),
            ("oneios/enabled/" + L47, 0o644, 0, True),
            ("oneios/enabled/" + L48, 0o644, 0, False),
            ("oneios/enabled/.sapd", 0o644, 0, False),
            ("oneios/enabled/", 0o644, 0, False),
            ("oneios/bin/oneios-init", 0o755, 3, True),
            ("oneios/bin/oneios-init", 0o644, 3, False),
            ("oneios/bin/oneios-init", 0o755, 0, False),
            ("oneios/bin/other", 0o755, 3, False),
            ("oneios/sapd/sapd-ios", 0o755, 3, True),
            ("oneios/sapd/store.conf", 0o644, 3, True),
            ("oneios/sapd/lib/libx.dylib", 0o755, 3, True),
            ("oneios/sapd/x", 0o600, 3, False),
            ("oneios/sapd/.x", 0o644, 3, False),
            ("oneios/sapd/a/.b", 0o644, 3, False),
            ("oneios/sapd/a//b", 0o644, 3, False),
            ("oneios/sapd/a/", 0o644, 3, False),
            ("oneios/sapd/", 0o644, 3, False),
            ("oneios/sapd/a b", 0o644, 3, False),
            ("oneios/other/x", 0o644, 3, False),
            ("oneios/x", 0o644, 3, False),
            ("addons/x", 0o644, 3, False),
        ]
        for name, mode, size, want in cases:
            with self.subTest(name=name, mode=mode, size=size):
                self.assertEqual(v(name, mode, size), want)


def macho_files(tmp):
    """A signed fake sapd and a fake dylib; returns paths and their hashes."""
    m1, cds1 = make_macho(2)
    m2, cds2 = make_macho(2, alt=None)
    m2 = m2[:-1] + bytes([m2[-1] ^ 0xFF])  # make it differ from m1
    p1 = os.path.join(tmp, "sapd-ios")
    p2 = os.path.join(tmp, "libfoo.dylib")
    with open(p1, "wb") as f:
        f.write(m1)
    with open(p2, "wb") as f:
        f.write(m2)
    return p1, p2, m1, m2


class TestMerge(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory()
        self.tmp = self.td.name
        self.addCleanup(self.td.cleanup)
        # base made with a low compression level, to prove no recompression
        self.base_entries = [
            E("addons/a.bin", b"alpha" * 100, level=1),
            E("oneios/services.d/old.conf", b"old"),
            E("oneios/sapd/sapd-ios", b"old binary", 0o755),
            E("addons/b.bin", b"beta" * 50, 0o755, level=0),
        ]
        self.base = sa.build(self.base_entries)
        self.base_path = self.p("base.gpuaddon")
        with open(self.base_path, "wb") as f:
            f.write(self.base)
        self.sapd, self.lib, self.sapd_data, self.lib_data = macho_files(self.tmp)

    def p(self, name):
        return os.path.join(self.tmp, name)

    def args(self, **kw):
        a = ["merge", "--base", self.base_path, "--sapd", self.sapd,
             "--lib", self.lib, "--out", self.p("out.gpuaddon"),
             "--out-cdhashes", self.p("out.cdhashes")]
        return a

    def read(self, name):
        with open(self.p(name), "rb") as f:
            return f.read()

    def test_merge_basic(self):
        rc, out, errs = run(self.args())
        self.assertEqual(rc, 0, errs)
        data = self.read("out.gpuaddon")
        es = sa.validate(data)
        names = [e.name for e in es]
        self.assertEqual(names, [
            "addons/a.bin", "addons/b.bin",
            "oneios/services.d/sapd.conf", "oneios/enabled/sapd",
            "oneios/sapd/sapd-ios", "oneios/sapd/lib/libfoo.dylib"])
        # base entries byte for byte, in order, no recompression
        keep = [self.base_entries[0], self.base_entries[3]]
        self.assertEqual(es[0].raw, keep[0].raw)
        self.assertEqual(es[1].raw, keep[1].raw)
        self.assertNotIn("old", [sa.inflate(e) for e in es[2:3]])
        self.assertEqual(sa.inflate(es[2]), sa.DEFAULT_CONF.encode())
        self.assertEqual(es[3].size, 0)
        self.assertEqual(es[3].mode, 0o644)
        self.assertEqual(es[4].mode, 0o755)
        self.assertEqual(sa.inflate(es[4]), self.sapd_data)
        self.assertEqual(sa.inflate(es[5]), self.lib_data)
        self.assertIn("entries kept from base: 2", out)
        self.assertIn("entries added: 4", out)
        self.assertIn(hashlib.sha256(data).hexdigest(), out)
        # warning: base has non-service entries and no list
        self.assertIn("warning", errs)

    def test_default_conf_text(self):
        self.assertEqual(sa.DEFAULT_CONF, (
            "arg=/private/var/oneios/sapd/sapd-ios\n"
            "env=SAPD_HOME=/private/var/oneios/state/sapd\n"
            "keepalive=1\nthrottle=5\n"))

    def test_deterministic(self):
        run(self.args())
        first = self.read("out.gpuaddon"), self.read("out.cdhashes")
        os.unlink(self.p("out.gpuaddon"))
        os.unlink(self.p("out.cdhashes"))
        run(self.args())
        self.assertEqual(first, (self.read("out.gpuaddon"), self.read("out.cdhashes")))

    def test_disable(self):
        rc, _o, errs = run(self.args() + ["--disable"])
        self.assertEqual(rc, 0, errs)
        names = [e.name for e in sa.parse(self.read("out.gpuaddon"))]
        self.assertNotIn("oneios/enabled/sapd", names)
        self.assertIn("oneios/services.d/sapd.conf", names)

    def test_conf_and_store_conf(self):
        with open(self.p("c.conf"), "wb") as f:
            f.write(b"arg=/x\n")
        with open(self.p("s.conf"), "wb") as f:
            f.write(b"k=v\n")
        rc, _o, errs = run(self.args() + ["--conf", self.p("c.conf"),
                                          "--store-conf", self.p("s.conf")])
        self.assertEqual(rc, 0, errs)
        es = sa.parse(self.read("out.gpuaddon"))
        self.assertEqual(sa.inflate(es[2]), b"arg=/x\n")
        self.assertEqual(es[-1].name, "oneios/sapd/store.conf")
        self.assertEqual(sa.inflate(es[-1]), b"k=v\n")

    def test_service_only(self):
        rc, _o, errs = run(["merge", "--sapd", self.sapd,
                            "--out", self.p("o.gpuaddon"),
                            "--out-cdhashes", self.p("o.cdhashes")])
        self.assertEqual(rc, 0, errs)
        self.assertEqual(errs, "")
        es = sa.validate(self.read("o.gpuaddon"))
        self.assertEqual(len(es), 3)

    def test_cdhashes_output(self):
        h1 = sa.macho_cdhash(self.sapd_data)
        h2 = sa.macho_cdhash(self.lib_data)
        base_list = "# header\n\n%s base thing\n%s dup\n" % ("a" * 40, h1)
        with open(self.p("base.cdhashes"), "w") as f:
            f.write(base_list)
        rc, _o, errs = run(self.args() + ["--base-cdhashes", self.p("base.cdhashes")])
        self.assertEqual(rc, 0, errs)
        self.assertNotIn("warning", errs)
        text = self.read("out.cdhashes").decode()
        self.assertEqual(text, base_list + "%s oneios/sapd/lib/libfoo.dylib\n" % h2)

    def test_cdhashes_both_added(self):
        rc, _o, errs = run(self.args())
        self.assertEqual(rc, 0, errs)
        lines = self.read("out.cdhashes").decode().splitlines()
        self.assertEqual(lines, [
            "%s oneios/sapd/sapd-ios" % sa.macho_cdhash(self.sapd_data),
            "%s oneios/sapd/lib/libfoo.dylib" % sa.macho_cdhash(self.lib_data)])

    def refused(self, argv):
        rc, _o, errs = run(argv)
        self.assertEqual(rc, 2, errs)
        self.assertTrue(errs)
        self.assertFalse(os.path.exists(self.p("out.gpuaddon")))
        self.assertFalse(os.path.exists(self.p("out.cdhashes")))
        self.assertEqual([f for f in os.listdir(self.tmp) if f.endswith(".part")], [])

    def test_refuse_bad_lib_name(self):
        for bad in ("lib.txt", ".hidden.dylib", "a b.dylib"):
            path = self.p(bad)
            with open(path, "wb") as f:
                f.write(b"data")
            self.refused(["merge", "--sapd", self.sapd, "--lib", path,
                          "--out", self.p("out.gpuaddon"),
                          "--out-cdhashes", self.p("out.cdhashes")])

    def test_refuse_bad_base_cdhashes(self):
        with open(self.p("bad.cdhashes"), "w") as f:
            f.write("ABC not a hash\n")
        self.refused(self.args() + ["--base-cdhashes", self.p("bad.cdhashes")])

    def test_refuse_empty_conf(self):
        with open(self.p("empty.conf"), "wb"):
            pass
        self.refused(self.args() + ["--conf", self.p("empty.conf")])

    def test_refuse_unsigned_macho(self):
        unsigned, _c = make_macho(with_sig=False)
        with open(self.p("uns"), "wb") as f:
            f.write(unsigned)
        self.refused(["merge", "--sapd", self.p("uns"),
                      "--out", self.p("out.gpuaddon"),
                      "--out-cdhashes", self.p("out.cdhashes")])

    def test_refuse_invalid_base(self):
        with open(self.p("junk"), "wb") as f:
            f.write(b"junk" * 10)
        self.refused(["merge", "--base", self.p("junk"), "--sapd", self.sapd,
                      "--out", self.p("out.gpuaddon"),
                      "--out-cdhashes", self.p("out.cdhashes")])

    def test_verify_and_list(self):
        run(self.args() + ["--base-cdhashes", self.base_cdhashes_file()])
        rc, out, errs = run(["verify", self.p("out.gpuaddon"),
                             "--cdhashes", self.p("out.cdhashes")])
        self.assertEqual(rc, 0, errs)
        self.assertIn("ok ", out)
        # list
        rc, out, _e = run(["list", self.p("out.gpuaddon")])
        self.assertEqual(rc, 0)
        lines = out.splitlines()
        self.assertTrue(lines[-1].startswith("6 entries, "))
        self.assertTrue(lines[0].startswith("644 "))
        self.assertIn("oneios/sapd/sapd-ios", out)
        # a list lacking the lib fails verify
        with open(self.p("short.cdhashes"), "w") as f:
            f.write("%s only sapd\n" % sa.macho_cdhash(self.sapd_data))
        rc, out, _e = run(["verify", self.p("out.gpuaddon"),
                           "--cdhashes", self.p("short.cdhashes")])
        self.assertEqual(rc, 1)
        self.assertIn("MISSING", out)

    def base_cdhashes_file(self):
        with open(self.p("bl"), "w") as f:
            f.write("# nothing\n")
        return self.p("bl")

    def test_verify_invalid(self):
        bad = self.base + b"\0" * 8
        with open(self.p("bad.gpuaddon"), "wb") as f:
            f.write(bad)
        self.assertEqual(run(["verify", self.p("bad.gpuaddon")])[0], 1)
        self.assertEqual(run(["list", self.p("bad.gpuaddon")])[0], 1)

    def test_verify_bad_service_entry(self):
        data = sa.build([E("oneios/other/x", b"data")])
        with open(self.p("svc.gpuaddon"), "wb") as f:
            f.write(data)
        rc, _o, errs = run(["verify", self.p("svc.gpuaddon")])
        self.assertEqual(rc, 1)
        self.assertIn("service name rules", errs)

    def test_cdhash_cli(self):
        rc, out, _e = run(["cdhash", self.sapd, self.lib])
        self.assertEqual(rc, 0)
        self.assertEqual(out.splitlines()[0],
                         "%s sapd-ios" % sa.macho_cdhash(self.sapd_data))


class TestCdhashList(unittest.TestCase):
    def test_good(self):
        text = "# c\n\n%s name with spaces\n  # indented comment\n%s b\n" % (
            "0" * 40, "f" * 40)
        self.assertEqual(sa.parse_cdhashes(text),
                         [("0" * 40, "name with spaces"), ("f" * 40, "b")])

    def test_bad(self):
        for line in ("g" * 40 + " x", "A" * 40 + " x", "a" * 39 + " x",
                     "a" * 41 + " x", "a" * 40, "a" * 40 + "  ", "a" * 40 + "x y"):
            with self.subTest(line=line):
                with self.assertRaises(sa.AddonError):
                    sa.parse_cdhashes(line + "\n")


class TestMacho(unittest.TestCase):
    def test_sha256(self):
        data, cds = make_macho(2)
        want = hashlib.sha256(cds[0][1]).digest()[:20].hex()
        self.assertEqual(sa.macho_cdhash(data), want)
        self.assertEqual(len(want), 40)

    def test_sha1(self):
        data, cds = make_macho(1)
        self.assertEqual(sa.macho_cdhash(data), hashlib.sha1(cds[0][1]).hexdigest())

    def test_prefers_sha256_alternate(self):
        data, cds = make_macho(1, alt=2)
        self.assertEqual(sa.macho_cdhash(data),
                         hashlib.sha256(cds[1][1]).digest()[:20].hex())

    def test_sha256_slot0_beats_sha1_alt(self):
        data, cds = make_macho(2, alt=1)
        self.assertEqual(sa.macho_cdhash(data),
                         hashlib.sha256(cds[0][1]).digest()[:20].hex())

    def test_unsigned(self):
        data, _c = make_macho(with_sig=False)
        with self.assertRaisesRegex(sa.AddonError, "unsigned"):
            sa.macho_cdhash(data)

    def test_fat(self):
        fat = b"\xca\xfe\xba\xbe" + b"\0" * 60
        with self.assertRaisesRegex(sa.AddonError, "fat"):
            sa.macho_cdhash(fat)

    def test_not_macho(self):
        with self.assertRaises(sa.AddonError):
            sa.macho_cdhash(b"hello world" * 10)

    def test_truncated_signature(self):
        data, _c = make_macho(2)
        with self.assertRaises(sa.AddonError):
            sa.macho_cdhash(data[:-20])


@unittest.skipUnless(os.path.exists(REAL), "real example add-on not present")
class TestReal(unittest.TestCase):
    def setUp(self):
        with open(REAL, "rb") as f:
            self.data = f.read()
        self.td = tempfile.TemporaryDirectory()
        self.addCleanup(self.td.cleanup)

    def test_validate_and_count(self):
        es = sa.validate(self.data)
        self.assertEqual(len(es), 5)
        for e in es:
            self.assertTrue(e.name.startswith("addons/"), e.name)
        self.assertEqual(sa.build(es), self.data)

    def test_merge_keeps_prefix(self):
        tmp = self.td.name
        sapd = os.path.join(tmp, "sapd-ios")
        with open(sapd, "wb") as f:
            f.write(b"not a mach-o, just bytes")
        out = os.path.join(tmp, "o.gpuaddon")
        rc, _o, errs = run(["merge", "--base", REAL, "--sapd", sapd, "--out", out,
                            "--out-cdhashes", os.path.join(tmp, "o.cdhashes")])
        self.assertEqual(rc, 0, errs)
        with open(out, "rb") as f:
            res = f.read()
        sa.validate(res)
        self.assertEqual(res[24:len(self.data)], self.data[24:])
        self.assertEqual(len(sa.parse(res)), 5 + 3)

    def test_real_sapd(self):
        folder = os.environ.get("SAPD_ADDON_REAL")
        if not folder:
            self.skipTest("SAPD_ADDON_REAL not set")
        sapd = os.path.join(folder, "sapd-ios")
        if not os.path.exists(sapd):
            self.skipTest("no sapd-ios in SAPD_ADDON_REAL")
        libs = sorted(glob.glob(os.path.join(folder, "lib", "*.dylib")))
        tmp = self.td.name
        # base list: CDHashes of any signed Mach-O in the base itself
        lines = []
        for e in sa.parse(self.data):
            content = sa.inflate(e)
            if sa.is_macho64(content):
                lines.append("%s %s" % (sa.macho_cdhash(content), e.name))
        base_list = os.path.join(tmp, "base.cdhashes")
        with open(base_list, "w") as f:
            f.write("\n".join(lines) + ("\n" if lines else ""))
        out = os.path.join(tmp, "o.gpuaddon")
        outl = os.path.join(tmp, "o.cdhashes")
        argv = ["merge", "--base", REAL, "--base-cdhashes", base_list,
                "--sapd", sapd, "--out", out, "--out-cdhashes", outl]
        for lib in libs:
            argv += ["--lib", lib]
        rc, _o, errs = run(argv)
        self.assertEqual(rc, 0, errs)
        rc, vout, verrs = run(["verify", out, "--cdhashes", outl])
        self.assertEqual(rc, 0, verrs + vout)


if __name__ == "__main__":
    unittest.main()
