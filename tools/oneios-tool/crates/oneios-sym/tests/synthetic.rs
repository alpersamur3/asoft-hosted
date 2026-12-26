//! oneios-tool sym on a tiny dyld shared cache made here (no Apple bytes): a main file, one subcache and a
//! `.symbols` file with two images. The expected lines are what `scripts/debug/dsc.py` prints for such a cache
//! (worked out by hand from its code); the index and the direct path must agree on every address.

use oneios_sym::{cache::is_call, parse_hex, run_with, Cache, Index, Locate};
use std::path::{Path, PathBuf};

const BASE: u64 = 0x1_8000_0000;
const A: u64 = BASE + 0x1000; // image A: its header and __TEXT [A, A + 0x1000) in the main file
const B: u64 = BASE + 0x10000; // image B: __TEXT [B, B + 0x1000) in the subcache
const LINKEDIT: u64 = BASE + 0x12000; // file offset 0x3000 of the subcache
const SLIDE: u64 = 0x8000;
const NOP: u32 = 0xd503_201f;
const BL: u32 = 0x9400_0010;
const BLR: u32 = 0xd63f_0100;
const BLRAAZ: u32 = 0xd63f_087f;

fn put(buf: &mut Vec<u8>, at: usize, bytes: &[u8]) {
    if buf.len() < at + bytes.len() {
        buf.resize(at + bytes.len(), 0);
    }
    buf[at..at + bytes.len()].copy_from_slice(bytes);
}

fn put32(buf: &mut Vec<u8>, at: usize, v: u32) {
    put(buf, at, &v.to_le_bytes());
}

fn put64(buf: &mut Vec<u8>, at: usize, v: u64) {
    put(buf, at, &v.to_le_bytes());
}

/// A cache file's header: one mapping (addr, size, file offset) at 0x200.
fn header(buf: &mut Vec<u8>, uuid: u8, addr: u64, size: u64, foff: u64) {
    put(buf, 0, b"dyld_v1  arm64e\0");
    put32(buf, 0x10, 0x200);
    put32(buf, 0x14, 1);
    put(buf, 0x58, &[uuid; 16]);
    put64(buf, 0x200, addr);
    put64(buf, 0x208, size);
    put64(buf, 0x210, foff);
}

fn segment(name: &str, vmaddr: u64, vmsize: u64, fileoff: u64) -> Vec<u8> {
    let mut c = vec![0u8; 72];
    put32(&mut c, 0, 0x19);
    put32(&mut c, 4, 72);
    put(&mut c, 8, name.as_bytes());
    put64(&mut c, 24, vmaddr);
    put64(&mut c, 32, vmsize);
    put64(&mut c, 40, fileoff);
    put64(&mut c, 48, vmsize);
    c
}

fn symtab(symoff: u32, nsyms: u32, stroff: u32) -> Vec<u8> {
    let mut c = vec![0u8; 24];
    put32(&mut c, 0, 0x2);
    put32(&mut c, 4, 24);
    put32(&mut c, 8, symoff);
    put32(&mut c, 12, nsyms);
    put32(&mut c, 16, stroff);
    c
}

/// A Mach-O header with its load commands, at `at` of `buf`.
fn macho(buf: &mut Vec<u8>, at: usize, commands: &[Vec<u8>]) {
    put32(buf, at, 0xfeed_facf);
    put32(buf, at + 16, commands.len() as u32);
    let mut off = at + 32;
    for c in commands {
        put(buf, off, c);
        off += c.len();
    }
}

/// nlist_64 entries and their strings: (value, type, name).
fn symbols(buf: &mut Vec<u8>, symoff: usize, stroff: usize, list: &[(u64, u8, &[u8])]) {
    let mut strx = 1usize;
    for (i, (value, kind, name)) in list.iter().enumerate() {
        put32(buf, symoff + 16 * i, strx as u32);
        put(buf, symoff + 16 * i + 4, &[*kind]);
        put64(buf, symoff + 16 * i + 8, *value);
        put(buf, stroff + strx, name);
        put(buf, stroff + strx + name.len(), &[0]);
        strx += name.len() + 1;
    }
}

fn build_cache(dir: &Path) {
    std::fs::create_dir_all(dir).unwrap();
    // The main file: maps [BASE, BASE + 0x8000) from offset 0.
    let mut main = vec![0u8; 0x8000];
    header(&mut main, 0xa1, BASE, 0x8000, 0);
    put64(&mut main, 0xE0, BASE); // sharedRegionStart
    put64(&mut main, 0xE8, 0x14000); // sharedRegionSize
    put64(&mut main, 0xF0, 0x10000); // maxSlide: 4 candidates
    put32(&mut main, 0x188, 0x300); // subcaches
    put32(&mut main, 0x18C, 1);
    put(&mut main, 0x300 + 24, b".01\0");
    put32(&mut main, 0x1C0, 0x400); // images
    put32(&mut main, 0x1C4, 2);
    let paths: [(u64, &[u8], usize); 2] =
        [(A, b"/usr/lib/libalpha.dylib\0", 0x500), (B, b"/System/Library/Frameworks/Beta.framework/Beta\0", 0x540)];
    for (i, (addr, path, off)) in paths.iter().enumerate() {
        put64(&mut main, 0x400 + 32 * i, *addr);
        put32(&mut main, 0x400 + 32 * i + 24, *off as u32);
        put(&mut main, *off, path);
    }
    // Image A: header at A, then its text. Its symbol table is in the subcache's linkedit.
    for at in (0x1100..0x2000).step_by(4) {
        put32(&mut main, at, NOP);
    }
    macho(
        &mut main,
        0x1000,
        &[
            segment("__TEXT", A, 0x1000, 0x1000),
            segment("__LINKEDIT", LINKEDIT, 0x2000, 0x3000),
            symtab(0x3000, 8, 0x3400),
        ],
    );
    put32(&mut main, 0x1104, BL);
    put32(&mut main, 0x1204, BL);
    put32(&mut main, 0x1404, BL);
    put32(&mut main, 0x1504, BLR);
    // sym imm: mov w7, #1395 (an assert's line) and mov x2, #-2 (movn); sym dis's stub names: an objc_msgSend$ stub
    // whose selector text is the image table's first path (adrp x1 a page back, add x1, x1, #0x500, b).
    put32(&mut main, 0x1300, 0x5280_ae67);
    put32(&mut main, 0x1304, 0x9280_0022);
    // and a FourCC built in two halves: movz w3, #0x6338; nop; movk w3, #0x6278, lsl #16 ('bxc8')
    put32(&mut main, 0x1308, 0x528c_6703);
    put32(&mut main, 0x130c, 0xd503_201f);
    put32(&mut main, 0x1310, 0x72ac_4f03);
    put32(&mut main, 0x1380, 0xf0ff_ffe1);
    put32(&mut main, 0x1384, 0x9114_0021);
    put32(&mut main, 0x1388, 0x1400_0010);
    // An unaligned call: the bytes at A + 0x701 .. A + 0x705 read as a bl.
    put32(&mut main, 0x1700, 0);
    put32(&mut main, 0x1704, 0x0000_0094);
    // A second place, 0x4000 above the first call, that makes one address fit two slides.
    put32(&mut main, 0x5104, BL);
    std::fs::write(dir.join("dyld_shared_cache_arm64e"), &main).unwrap();

    // The subcache: maps [BASE + 0x10000, BASE + 0x14000) from offset 0x1000.
    let mut sub = vec![0u8; 0x5000];
    header(&mut sub, 0xb2, B, 0x4000, 0x1000);
    for at in (0x1100..0x2000).step_by(4) {
        put32(&mut sub, at, NOP);
    }
    macho(
        &mut sub,
        0x1000,
        &[
            segment("__TEXT", B, 0x1000, 0x1000),
            segment("__LINKEDIT", LINKEDIT, 0x2000, 0x3000),
            symtab(0x3800, 2, 0x3c00),
        ],
    );
    put32(&mut sub, 0x1804, BLRAAZ);
    // Image A's own symbols: file offsets of the file that maps its __LINKEDIT (this one).
    symbols(
        &mut sub,
        0x3000,
        0x3400,
        &[
            (A + 0x100, 0x0f, b"_alpha_start"),
            (A + 0x200, 0x0f, b"_b_same"),
            (A + 0x200, 0x0f, b"_a_same"),
            (A + 0x300, 0x01, b"_an_import"), // not defined in a section: skipped
            (0, 0x0f, b"_zero"),              // value 0: skipped
            (A + 0x500, 0x0f, b"_x2"),
            (A + 0x500, 0x0f, b"_x10"),
            (A + 0x600, 0x0f, b"_bad\xff"),
        ],
    );
    symbols(&mut sub, 0x3800, 0x3c00, &[(B + 0x800, 0x0f, b"_beta_fn"), (B + 0x2000, 0x0f, b"_beta_data")]);
    std::fs::write(dir.join("dyld_shared_cache_arm64e.01"), &sub).unwrap();

    // The .symbols file: the local symbols of image A (dylib offset A - BASE) at 0x1000.
    let mut sym = vec![0u8; 0x2000];
    header(&mut sym, 0xc3, BASE + 0x20000, 0x1000, 0);
    put64(&mut sym, 0x48, 0x1000);
    let info = 0x1000;
    put32(&mut sym, info, 0x100); // nlist offset
    put32(&mut sym, info + 4, 3);
    put32(&mut sym, info + 8, 0x200); // strings offset
    put32(&mut sym, info + 12, 0x100);
    put32(&mut sym, info + 16, 0x40); // entries offset
    put32(&mut sym, info + 20, 2);
    put64(&mut sym, info + 0x40, 0x9999); // another dylib
    put32(&mut sym, info + 0x48, 0);
    put32(&mut sym, info + 0x4c, 1);
    put64(&mut sym, info + 0x50, A - BASE);
    put32(&mut sym, info + 0x58, 1);
    put32(&mut sym, info + 0x5c, 2);
    symbols(
        &mut sym,
        info + 0x100,
        info + 0x200,
        &[(A + 0x900, 0x0e, b"_not_mine"), (A + 0x400, 0x0e, b"_local_fn"), (A + 0x200, 0x0e, b"_z_local_same")],
    );
    std::fs::write(dir.join("dyld_shared_cache_arm64e.symbols"), &sym).unwrap();
}

struct Fixture {
    dsc: PathBuf,
    index: PathBuf,
}

fn fixture(name: &str) -> Fixture {
    let root = Path::new(env!("CARGO_TARGET_TMPDIR")).join(format!("sym-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&root);
    let f = Fixture { dsc: root.join("dsc"), index: root.join("index") };
    build_cache(&f.dsc);
    f
}

impl Fixture {
    fn loc(&self) -> Locate {
        Locate { dsc: Some(self.dsc.clone()), index_parent: Some(self.index.clone()) }
    }

    /// (status, stdout, stderr)
    fn run_in(&self, loc: Locate, args: &[&str], input: &str) -> (i32, String, String) {
        let args: Vec<String> = args.iter().map(|a| a.to_string()).collect();
        let (mut out, mut err) = (Vec::new(), Vec::new());
        let status = run_with(&args, loc, &mut input.as_bytes(), &mut out, &mut err);
        (status, String::from_utf8(out).unwrap(), String::from_utf8(err).unwrap())
    }

    fn run(&self, args: &[&str]) -> (i32, String, String) {
        self.run_in(self.loc(), args, "")
    }

    /// The index's answer, checked against the direct path's.
    fn both(&self, args: &[&str]) -> String {
        let (status, out, _) = self.run(args);
        let mut direct = vec!["--no-index"];
        direct.extend_from_slice(args);
        let (direct_status, direct_out, _) = self.run(&direct);
        assert_eq!(out, direct_out, "the index and the direct path differ for {args:?}");
        assert_eq!((status, direct_status), (0, 0));
        out
    }
}

fn hex(v: u64) -> String {
    format!("{v:#x}")
}

#[test]
fn call_instructions() {
    for word in [BL, 0x97ff_ffff, BLR, 0xd63f_0000, BLRAAZ, 0xd73f_0a11] {
        assert!(is_call(word), "{word:#x}");
    }
    for word in [NOP, 0, 0x1400_0000 /* b */, 0xd61f_0100 /* br */, 0xd65f_03c0 /* ret */, 0x9000_0000] {
        assert!(!is_call(word), "{word:#x}");
    }
}

#[test]
fn hex_arguments_as_python() {
    assert_eq!(parse_hex("0x1f"), Some(0x1f));
    assert_eq!(parse_hex("1F"), Some(0x1f));
    assert_eq!(parse_hex(" 0X1f "), Some(0x1f));
    assert_eq!(parse_hex("-0x10"), Some(-16));
    assert_eq!(parse_hex("+10"), Some(16));
    assert_eq!(parse_hex("0x1_000"), Some(0x1000));
    assert_eq!(parse_hex("0x_1"), Some(1));
    for bad in ["", "0x", "x1", "1__0", "_1", "1_", "0x1g", "-", "12 34"] {
        assert_eq!(parse_hex(bad), None, "{bad:?}");
    }
}

#[test]
fn a_backtrace_finds_its_slide_and_names() {
    let f = fixture("backtrace");
    let returns = [A + 0x108, A + 0x208, A + 0x408, A + 0x508, B + 0x808];
    let mut args: Vec<String> = returns.iter().map(|a| hex(a + SLIDE)).collect();
    args.push(hex(A + 0x308 + SLIDE)); // not after a call; the import at A + 0x300 is not a symbol
    args.push(hex(A + 0x608 + SLIDE)); // a name that is not UTF-8
    args.push(hex(B + 0x100 + SLIDE)); // before the image's first symbol
    args.push(hex(A + 0x50 + SLIDE)); // image A, before its first symbol
    args.push("0x1000".to_string()); // outside the cache
    let args: Vec<&str> = args.iter().map(String::as_str).collect();
    let replacement = char::from_u32(0xFFFD).unwrap();
    let expected = format!(
        "slide 0x8000 (5 of 9 addresses follow a call)\n\
         0x180009108  libalpha.dylib  _alpha_start + 0x8\n\
         0x180009208  libalpha.dylib  _z_local_same + 0x8\n\
         0x180009408  libalpha.dylib  _local_fn + 0x8\n\
         0x180009508  libalpha.dylib  _x2 + 0x8\n\
         0x180018808  Beta  _beta_fn + 0x8\n\
         0x180009308  libalpha.dylib  _z_local_same + 0x108\n\
         0x180009608  libalpha.dylib  _bad{replacement} + 0x8\n\
         0x180018100  Beta  ?\n\
         0x180009050  libalpha.dylib  ?\n\
         0x1000  (not in a cache image; unslid -0x7000)\n"
    );
    assert_eq!(f.both(&args), expected);

    // The same with the slide given: no slide line.
    let mut with_slide = vec!["--slide", "0x8000"];
    with_slide.extend_from_slice(&args);
    assert_eq!(f.both(&with_slide), expected.split_once('\n').unwrap().1);

    // The library's calls.
    let index = oneios_sym::open_index(&f.loc(), &mut Vec::new()).unwrap();
    let slid: Vec<u64> = returns.iter().map(|a| a + SLIDE).collect();
    let found = index.find_slide(&slid);
    assert_eq!((found.slide, found.score, found.inside, found.ties), (0x8000, 5, 5, 1));
    let name = index.name(A + 0x208).unwrap();
    assert_eq!((name.image, name.symbol), ("libalpha.dylib", Some(("_z_local_same", 8))));
    assert_eq!(index.name(B + 0x100).unwrap().symbol, None);
    assert!(index.name(B + 0x1000).is_none());
    assert!(index.name(BASE).is_none());
}

#[test]
fn few_addresses_tie() {
    let f = fixture("tie");
    // One address: the calls at A + 0x104 (slide 0x8000) and 0x4000 above it (slide 0x4000) both fit.
    let out = f.both(&[&hex(A + 0x108 + SLIDE)]);
    assert_eq!(
        out,
        "slide 0x4000 (1 of 1 addresses follow a call; 2 slides fit as well: NOT reliable, give a whole backtrace (8 or more return addresses) or --slide)\n\
         0x180009108  (not in a cache image; unslid 0x180005108)\n"
    );
    // No address inside: every candidate has 0.
    let out = f.both(&["0x10", "-0x20"]);
    assert_eq!(
        out,
        "slide 0x0 (0 of 0 addresses follow a call; 4 slides fit as well: NOT reliable, give a whole backtrace (8 or more return addresses) or --slide)\n\
         0x10  (not in a cache image; unslid 0x10)\n\
         -0x20  (not in a cache image; unslid -0x20)\n"
    );
}

#[test]
fn an_unaligned_address_reads_the_cache() {
    let f = fixture("unaligned");
    // The four bytes before A + 0x705 read as a bl: dsc.py counts it.
    let odd = hex(A + 0x705 + SLIDE);
    let out = f.both(&[&odd, &hex(A + 0x108 + SLIDE), &hex(A + 0x208 + SLIDE)]);
    assert!(out.starts_with("slide 0x8000 (3 of 3 addresses follow a call)\n"), "{out}");
    // Without the cache the index cannot count it, and says so.
    let no_cache = Locate { dsc: None, index_parent: Some(f.index.clone()) };
    let (status, out, err) = f.run_in(no_cache, &[&odd, &hex(A + 0x108 + SLIDE), &hex(A + 0x208 + SLIDE)], "");
    assert_eq!(status, 0);
    assert!(out.starts_with("slide 0x8000 (2 of 3 addresses follow a call)\n"), "{out}");
    assert!(err.contains("not multiples of 4"), "{err}");
}

#[test]
fn every_address_names_the_same_from_the_index_and_the_cache() {
    let f = fixture("every");
    // Every 4th byte of both mappings and some around them, unslid.
    let mut addrs: Vec<String> = Vec::new();
    for a in (BASE - 0x40..BASE + 0x8040).step_by(12).chain((B - 0x40..B + 0x4040).step_by(12)) {
        addrs.push(hex(a));
    }
    let mut args = vec!["--slide", "0"];
    args.extend(addrs.iter().map(String::as_str));
    let out = f.both(&args);
    assert_eq!(out.lines().count(), addrs.len());
    assert!(out.contains("libalpha.dylib  _local_fn + 0x"));
    // And the slide search over every word as a return address (most are not after a call).
    let slid: Vec<String> = (A..A + 0x1000).step_by(4).map(|a| hex(a + SLIDE)).collect();
    let args: Vec<&str> = slid.iter().map(String::as_str).collect();
    let out = f.both(&args);
    assert!(out.starts_with("slide 0x8000 (4 of 1024 addresses follow a call)\n"), "{}", out.lines().next().unwrap());
}

#[test]
fn the_index_is_built_once_and_found_again() {
    let f = fixture("index");
    let uuid = "a1".repeat(16);
    // The first use builds it and says so.
    let (status, out, err) = f.run(&["--slide", "0", &hex(A + 0x108)]);
    assert_eq!((status, out.as_str()), (0, "0x180001108  libalpha.dylib  _alpha_start + 0x8\n"));
    assert!(err.contains("building it (once)"), "{err}");
    assert!(Index::is_current(&f.index.join(&uuid)));
    // The second does not.
    let (_, _, err) = f.run(&["--slide", "0", &hex(A + 0x108)]);
    assert_eq!(err, "");
    // Without the cache: the index built last.
    let no_cache = Locate { dsc: None, index_parent: Some(f.index.clone()) };
    let (status, out, _) =
        f.run_in(no_cache.clone(), &["--slide", "0", "--stdin", &hex(A + 0x108)], "0x180001208 0x180001408\n0x10\n");
    assert_eq!(status, 0);
    assert_eq!(
        out,
        "0x180001108  libalpha.dylib  _alpha_start + 0x8\n\
         0x180001208  libalpha.dylib  _z_local_same + 0x8\n\
         0x180001408  libalpha.dylib  _local_fn + 0x8\n\
         0x10  (not in a cache image; unslid 0x10)\n"
    );
    // A cache folder that is not there (not mounted now): the index built last, with a note.
    let gone = Locate { dsc: Some(f.dsc.join("gone")), index_parent: Some(f.index.clone()) };
    let (status, out, err) = f.run_in(gone, &["--slide", "0", &hex(A + 0x108)], "");
    assert_eq!((status, out.as_str()), (0, "0x180001108  libalpha.dylib  _alpha_start + 0x8\n"));
    assert!(err.contains("cannot be read: using the index built last"), "{err}");
    // `index` reports the one that is there; --force builds it again.
    let (status, out, _) = f.run(&["index"]);
    assert!(status == 0 && out.contains("is there"), "{out}");
    let (status, out, _) = f.run(&["index", "--force"]);
    assert!(status == 0 && out.contains("built in") && out.contains("2 images"), "{out}");
    // What the index keeps of image A: one name per value, below the end of its __TEXT.
    let index = Index::open(&f.index.join(&uuid)).unwrap();
    assert_eq!(index.image_count(), 2);
    assert_eq!(index.symbol_count(), 5 + 1); // A: 0x100 0x200 0x400 0x500 0x600; B: 0x800 (0x2000 is past its __TEXT)
                                             // Errors: a bad address, no cache and no index.
    let (status, _, err) = f.run(&["0x12z"]);
    assert!(status == 1 && err.contains("invalid hex address"), "{err}");
    let nothing = Locate { dsc: None, index_parent: Some(f.index.join("none")) };
    let (status, _, err) = f.run_in(nothing, &["0x10"], "");
    assert!(status == 1 && err.contains("ONEIOS_DSC_DIR"), "{err}");
    // The cache as dsc.py's class reads it.
    let cache = Cache::open(&f.dsc).unwrap();
    assert_eq!(
        (cache.base, cache.size, cache.max_slide, cache.images.len(), cache.maps.len()),
        (BASE, 0x14000, 0x10000, 2, 2)
    );
    let syms = cache.symbols(0).unwrap();
    let names: Vec<&str> = syms.iter().filter(|s| s.0 == A + 0x200).map(|s| s.1.as_ref()).collect();
    assert_eq!(names, ["_a_same", "_b_same", "_z_local_same"]);
}

#[test]
fn find_names_and_callers() {
    let f = fixture("find");
    // find: every kept symbol whose name holds the text, with its image and address (unslid, or slid by --slide);
    // at one address the index keeps one name (dsc.py's), so "_a_same" and "_b_same" are not there, "_z_local_same" is.
    let (status, out, _) = f.run(&["find", "same", "_beta"]);
    assert_eq!(status, 0);
    assert_eq!(out, "0x180001200  libalpha.dylib  _z_local_same\n0x180010800  Beta  _beta_fn\n");
    let (status, out, _) = f.run(&["find", "--slide", "0x8000", "_x"]);
    assert_eq!((status, out.as_str()), (0, "0x180009500  libalpha.dylib  _x2\n"));
    // a name nothing holds: said, status 1
    let (status, out, _) = f.run(&["find", "_alpha", "_nothing_here"]);
    assert_eq!(status, 1);
    assert_eq!(
        out,
        "0x180001100  libalpha.dylib  _alpha_start\n_nothing_here: no symbol of the cache's images holds it\n"
    );
    let (status, _, err) = f.run(&["find"]);
    assert!(status == 1 && err.contains("give the name"), "{err}");
    // callers: the bl at A + 0x104 (imm26 0x10: A + 0x144), named; a target nothing reaches is said. The bl at
    // BASE + 0x5104 is in no image's __TEXT and is not scanned.
    let (status, out, _) = f.run(&["callers", &hex(A + 0x144), &hex(A + 0x150)]);
    assert_eq!(status, 0);
    assert_eq!(
        out,
        "0x180001150  (libalpha.dylib  _alpha_start + 0x50): no b or bl reaches it\n\
         0x180001104  libalpha.dylib  _alpha_start + 0x4  -> bl 0x180001144\n"
    );
    let (status, out, _) = f.run(&["callers", "--slide", "0x8000", &hex(A + 0x244 + SLIDE)]);
    assert_eq!((status, out.as_str()), (0, "0x180009204  libalpha.dylib  _z_local_same + 0x4  -> bl 0x180009244\n"));
    // callers reads the cache: without one it says so
    let no_cache = Locate { dsc: None, index_parent: Some(f.index.clone()) };
    let (status, _, err) = f.run_in(no_cache, &["callers", "0x180001144"], "");
    assert!(status == 1 && err.contains("ONEIOS_DSC_DIR"), "{err}");
    // the branch decoder: bl and b forward and back, nothing else
    use oneios_sym::cache::branch_target;
    assert_eq!(branch_target(0x9400_0010, 0x1000), Some((0x1040, true)));
    assert_eq!(branch_target(0x17ff_ffff, 0x1000), Some((0xffc, false)));
    assert_eq!(branch_target(0x97ff_fffe, 0x1000), Some((0xff8, true)));
    assert_eq!(branch_target(NOP, 0x1000), None);
    assert_eq!(branch_target(BLR, 0x1000), None);
}

#[test]
fn strings_pointers_and_page_pairs() {
    let f = fixture("read");
    // cstr: a whole C string of the cache (the image table's install name of A, at BASE + 0x500), named where it is;
    // a text that is only part of a string, or nowhere, is said, status 1
    let (status, out, _) = f.run(&["cstr", "/usr/lib/libalpha.dylib"]);
    assert_eq!(status, 0);
    assert_eq!(out, "0x180000500  (not in a cache image's __TEXT)  \"/usr/lib/libalpha.dylib\"\n");
    let (status, out, _) = f.run(&["cstr", "libalpha.dylib"]);
    assert_eq!((status, out.as_str()), (1, "libalpha.dylib: not in the cache as a C string\n"));
    // ptrs: the image table's first word holds A's address
    let (status, out, _) = f.run(&["ptrs", &hex(A)]);
    assert_eq!(status, 0);
    assert!(out.contains(&format!("{}  ?  -> {}\n", hex(BASE + 0x400), hex(A))), "{out}");
    // the cache itself is read: without one it says so
    let no_cache = Locate { dsc: None, index_parent: Some(f.index.clone()) };
    let (status, _, err) = f.run_in(no_cache, &["cstr", "x"], "");
    assert!(status == 1 && err.contains("ONEIOS_DSC_DIR"), "{err}");
    // the decoders refs and dis use: adrp x1 one page on, then add x1, x1, #0x10 and ldr x2, [x1, #8] on that page
    use oneios_sym::cache::{adrp_page, page_use, pointer_target};
    assert_eq!(adrp_page(0xb000_0001, 0x1234), Some((1, 0x2000)));
    assert_eq!(adrp_page(0x9000_0001 | (0x7_ffff << 5) | (3 << 29), 0x5000), Some((1, 0x4000))); // a page back
    assert_eq!(adrp_page(NOP, 0x1000), None);
    assert_eq!(page_use(0x9100_4021, 0x2000), Some((1, 0x2010)));
    assert_eq!(page_use(0xf940_0422, 0x2000), Some((1, 0x2008)));
    assert_eq!(page_use(NOP, 0x2000), None);
    assert_eq!(pointer_target(0x8010_0001_8000_1234), 0x1_8000_1234);
    // iOS 27's form: an offset from the cache's base in the low 34 bits (high bits PAC's and the chain's); one past the cache is none
    use oneios_sym::cache::pointer_offset_target;
    assert_eq!(pointer_offset_target(0x8005_0000_75fd_cb7c, 0x1_8000_0000, 0x1_0000_0000), Some(0x1_f5fd_cb7c));
    assert_eq!(pointer_offset_target(0x0000_0001_0000_0000, 0x1_8000_0000, 0x1_0000_0000), None);
}

#[test]
#[ignore]
fn bench_sym_raw_symbols_and_index() {
    use std::hint::black_box;
    use std::time::Instant;

    const N_IMAGES: usize = 1500;
    const EXPORTS_PER_IMG: usize = 4;
    const LOCALS_PER_IMG: usize = 2;

    let root = Path::new(env!("CARGO_TARGET_TMPDIR")).join(format!("sym-bench-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&root);
    let dsc = root.join("dsc");
    let index_parent = root.join("index");
    std::fs::create_dir_all(&dsc).unwrap();
    std::fs::create_dir_all(&index_parent).unwrap();

    // Layout of the main cache file:
    //   0x00000..0x00400: dyld header + 1 mapping
    //   0x00400..0x10000: image table (1500 x 32 = 48,000 bytes)
    //   0x10000..0x20000: image install name C strings
    //   0x20000..0x20000 + N_IMAGES * 0x1000: image Mach-O headers & __TEXT
    //   linkedit_off..linkedit_off + linkedit_size: __LINKEDIT (nlist + strings)
    let text_base_off = 0x20000usize;
    let linkedit_off = text_base_off + N_IMAGES * 0x1000;
    let nlist_bytes = N_IMAGES * EXPORTS_PER_IMG * 16;
    let strtab_off = linkedit_off + nlist_bytes;
    let linkedit_size = nlist_bytes + N_IMAGES * EXPORTS_PER_IMG * 32 + 0x1000;
    let total_main = (linkedit_off + linkedit_size + 0x3fff) & !0x3fff;

    let mut main = vec![0u8; total_main];
    header(&mut main, 0xd4, BASE, total_main as u64, 0);
    put64(&mut main, 0xE0, BASE); // sharedRegionStart
    put64(&mut main, 0xE8, total_main as u64); // sharedRegionSize
    put64(&mut main, 0xF0, 0x10000); // maxSlide
    put32(&mut main, 0x1C0, 0x400); // images offset
    put32(&mut main, 0x1C4, N_IMAGES as u32);

    let mut path_cursor = 0x10000usize;
    let mut str_cursor = 1usize;
    let linkedit_va = BASE + linkedit_off as u64;

    for i in 0..N_IMAGES {
        let img_off = text_base_off + i * 0x1000;
        let img_va = BASE + img_off as u64;
        let path_s = format!("/usr/lib/libbench_{i:04}.dylib\0");
        put64(&mut main, 0x400 + 32 * i, img_va);
        put32(&mut main, 0x400 + 32 * i + 24, path_cursor as u32);
        put(&mut main, path_cursor, path_s.as_bytes());
        path_cursor += path_s.len();

        let symoff = linkedit_off + i * EXPORTS_PER_IMG * 16;
        macho(
            &mut main,
            img_off,
            &[
                segment("__TEXT", img_va, 0x1000, img_off as u64),
                segment("__LINKEDIT", linkedit_va, linkedit_size as u64, linkedit_off as u64),
                symtab(symoff as u32, EXPORTS_PER_IMG as u32, strtab_off as u32),
            ],
        );
        // Populate a handful of instructions including a BL call.
        for at in (img_off + 0x100..img_off + 0x200).step_by(4) {
            put32(&mut main, at, NOP);
        }
        put32(&mut main, img_off + 0x104, BL);
        put32(&mut main, img_off + 0x184, BL);

        for s in 0..EXPORTS_PER_IMG {
            let entry = symoff + 16 * s;
            let name = format!("_bench_exp_{i:04}_{s}\0");
            put32(&mut main, entry, str_cursor as u32);
            main[entry + 4] = 0x0f;
            put64(&mut main, entry + 8, img_va + 0x100 + (s as u64) * 0x40);
            put(&mut main, strtab_off + str_cursor, name.as_bytes());
            str_cursor += name.len();
        }
    }
    std::fs::write(dsc.join("dyld_shared_cache_arm64e"), &main).unwrap();

    // .symbols file with N_IMAGES local-symbol entries (in reverse order so linear scans traverse widely).
    let local_off = 0x1000usize;
    let ent_off = 0x40usize;
    let nlist_off = ent_off + N_IMAGES * 16;
    let sym_str_off = nlist_off + N_IMAGES * LOCALS_PER_IMG * 16;
    let sym_str_cap = N_IMAGES * LOCALS_PER_IMG * 32 + 0x1000;
    let mut sym = vec![0u8; local_off + sym_str_off + sym_str_cap];
    header(&mut sym, 0xe5, BASE + total_main as u64, 0x1000, 0);
    put64(&mut sym, 0x48, local_off as u64);
    put32(&mut sym, local_off, nlist_off as u32);
    put32(&mut sym, local_off + 4, (N_IMAGES * LOCALS_PER_IMG) as u32);
    put32(&mut sym, local_off + 8, sym_str_off as u32);
    put32(&mut sym, local_off + 12, sym_str_cap as u32);
    put32(&mut sym, local_off + 16, ent_off as u32);
    put32(&mut sym, local_off + 20, N_IMAGES as u32);

    let mut lstr = 1usize;
    for idx in 0..N_IMAGES {
        // Reverse order in entry table.
        let i = N_IMAGES - 1 - idx;
        let img_off = text_base_off + i * 0x1000;
        let img_va = BASE + img_off as u64;
        let e_at = local_off + ent_off + 16 * idx;
        let start = idx * LOCALS_PER_IMG;
        put64(&mut sym, e_at, img_off as u64);
        put32(&mut sym, e_at + 8, start as u32);
        put32(&mut sym, e_at + 12, LOCALS_PER_IMG as u32);
        for k in 0..LOCALS_PER_IMG {
            let n_at = local_off + nlist_off + 16 * (start + k);
            let name = format!("_bench_loc_{i:04}_{k}\0");
            put32(&mut sym, n_at, lstr as u32);
            sym[n_at + 4] = 0x0e;
            put64(&mut sym, n_at + 8, img_va + 0x200 + (k as u64) * 0x40);
            put(&mut sym, local_off + sym_str_off + lstr, name.as_bytes());
            lstr += name.len();
        }
    }
    std::fs::write(dsc.join("dyld_shared_cache_arm64e.symbols"), &sym).unwrap();

    let cache = Cache::open(&dsc).unwrap();
    assert_eq!(cache.images.len(), N_IMAGES);

    let t0 = Instant::now();
    let mut total_syms = 0usize;
    for i in 0..N_IMAGES {
        let syms = black_box(cache.raw_symbols(i).unwrap());
        total_syms += syms.len();
    }
    let raw_elapsed = t0.elapsed();
    let raw_ms = raw_elapsed.as_secs_f64() * 1000.0;
    assert_eq!(total_syms, N_IMAGES * (EXPORTS_PER_IMG + LOCALS_PER_IMG));

    let t1 = Instant::now();
    let report = black_box(oneios_sym::index::build(&cache, &index_parent).unwrap());
    let idx_elapsed = t1.elapsed();
    let idx_ms = idx_elapsed.as_secs_f64() * 1000.0;
    assert_eq!(report.images, N_IMAGES);
    assert_eq!(report.symbols_kept, N_IMAGES * (EXPORTS_PER_IMG + LOCALS_PER_IMG));

    let total_ms = raw_ms + idx_ms;
    println!(
        "BENCH bench_sym_raw_symbols_and_index: {:.2} ms (raw_symbols={:.2} ms [{:.0} imgs/s], index_build={:.2} ms)",
        total_ms,
        raw_ms,
        (N_IMAGES as f64) / raw_elapsed.as_secs_f64(),
        idx_ms
    );

    let _ = std::fs::remove_dir_all(&root);
}

#[test]
fn immediates_and_objc_stubs() {
    let f = fixture("imm");
    // imm: decimal (as a source line number reads) or hex, negative through movn; a value nothing loads is said
    let (status, out, _) = f.run(&["imm", "1395", "0x573", "-2", "77"]);
    assert_eq!(status, 1);
    assert_eq!(
        out,
        "0x4d: no movz or movn loads it\n\
         0x180001300  libalpha.dylib  _z_local_same + 0x100  mov w7, #0x573 (1395)\n\
         0x180001304  libalpha.dylib  _z_local_same + 0x104  mov x2, #0xfffffffffffffffe (18446744073709551614)\n"
    );
    // --image keeps one image's text; a name no image has is refused
    // movz then a movk to the same register a word later: reported at the movz with the whole value
    let (status, out, _) = f.run(&["imm", "0x62786338"]);
    assert_eq!(
        (status, out.as_str()),
        (0, "0x180001308  libalpha.dylib  _z_local_same + 0x108  mov w3, #0x62786338 (1652056888)\n")
    );
    use oneios_sym::cache::movk;
    assert_eq!(movk(0x72ac_4f03), Some((3, false, 16, 0x6278)));
    assert_eq!(movk(0x528c_6703), None);
    let (status, out, _) = f.run(&["imm", "--image", "Beta", "1395"]);
    assert_eq!((status, out.as_str()), (1, "0x573: no movz or movn loads it\n"));
    let (status, _, err) = f.run(&["imm", "--image", "Gamma", "1395"]);
    assert!(status == 1 && err.contains("no image of the cache is named"), "{err}");
    let (status, _, err) = f.run(&["imm", "12x"]);
    assert!(status == 1 && err.contains("invalid value"), "{err}");
    // the decoder: movz w/x with a shift, movn w/x, and not movk or an add
    use oneios_sym::cache::mov_imm;
    assert_eq!(mov_imm(0x5280_ae67), Some((7, false, 1395)));
    assert_eq!(mov_imm(0xd2a0_0020), Some((0, true, 0x1_0000))); // mov x0, #0x10000
    assert_eq!(mov_imm(0x1280_0000), Some((0, false, 0xffff_ffff))); // mov w0, #-1
    assert_eq!(mov_imm(0x9280_0022), Some((2, true, (-2i64) as u64)));
    assert_eq!(mov_imm(0x72a0_0020), None); // movk
    assert_eq!(mov_imm(0x9100_4021), None);
    // a stub's selector: adrp x1 + add x1 + b, read from the cache
    let cache = Cache::open(&f.dsc).unwrap();
    assert_eq!(cache.objc_stub_selector(A + 0x380).as_deref(), Some("objc_msgSend$/usr/lib/libalpha.dylib"));
    assert_eq!(cache.objc_stub_selector(A + 0x384), None);
    assert_eq!(cache.objc_stub_selector(A + 0x300), None);
}
