//! Microbenchmark (Phase 1 baseline, `#[ignore]`) for APFS tree walk, `check_tree`, and `copy_to`
//! on a synthetic APFS image with 2,000 files including 500 multi-chunk `com.apple.decmpfs` files.

use oneios_image::apfs::Pick;
use oneios_image::apfs_tools;
use std::collections::BTreeMap;
use std::hint::black_box;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::time::Instant;

#[path = "../../../tests/support/mkapfs.rs"]
mod mkapfs;

const BLOCK: usize = 4096;
const CHUNK: usize = 0x10000;
const PHYSICAL: u32 = 0x4000_0000;
const EPHEMERAL: u32 = 0x8000_0000;
const T_NXSB: u32 = 1;
const T_BTREE: u32 = 2;
const T_NODE: u32 = 3;
const T_SPACEMAN: u32 = 5;
const T_OMAP: u32 = 0xB;
const T_CPMAP: u32 = 0xC;
const T_FS: u32 = 0xD;
const T_FSTREE: u32 = 0xE;
const UF_COMPRESSED: u32 = 0x20;

/// Apple's canonical kind-4 resource map (matching `apfs/decmpfs.rs`).
const APPLE_MAP: [u8; 50] = [
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x1c, 0x00, 0x32, 0x00, 0x00, b'c',
    b'm', b'p', b'f', 0x00, 0x00, 0x00, 0x0a, 0x00, 0x01, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
];

fn put(d: &mut [u8], at: usize, bytes: &[u8]) {
    d[at..at + bytes.len()].copy_from_slice(bytes);
}
fn p16(d: &mut [u8], at: usize, v: u16) {
    put(d, at, &v.to_le_bytes());
}
fn p32(d: &mut [u8], at: usize, v: u32) {
    put(d, at, &v.to_le_bytes());
}
fn p64(d: &mut [u8], at: usize, v: u64) {
    put(d, at, &v.to_le_bytes());
}

struct Image {
    data: Vec<u8>,
    objects: Vec<usize>,
}

impl Image {
    fn alloc(&mut self, count: usize) -> usize {
        let first = self.data.len() / BLOCK;
        self.data.resize(self.data.len() + BLOCK * count, 0);
        first
    }
    fn obj(&mut self, block: usize, oid: u64, xid: u64, kind: u32, subtype: u32) -> usize {
        let at = block * BLOCK;
        p64(&mut self.data, at + 8, oid);
        p64(&mut self.data, at + 16, xid);
        p32(&mut self.data, at + 24, kind);
        p32(&mut self.data, at + 28, subtype);
        self.objects.push(block);
        at
    }
    fn finish(&mut self) {
        for &block in &self.objects {
            let at = block * BLOCK;
            let sum = mkapfs::fletcher64(&self.data[at..at + BLOCK]);
            p64(&mut self.data, at, sum);
        }
    }
}

type Item = (Vec<u8>, Vec<u8>);
type Record = (u64, u64, Vec<u8>, Vec<u8>, Vec<u8>);

fn btree(
    image: &mut Image,
    xid: u64,
    subtype: u32,
    items: Vec<Item>,
    fixed: Option<(u32, u32)>,
    new_node: &mut dyn FnMut(&mut Image) -> (usize, u64),
) -> (usize, u64) {
    let toc_size = if fixed.is_some() { 4 } else { 8 };
    let pack = |level_items: Vec<Item>| -> Vec<Vec<Item>> {
        let room = BLOCK - 56 - 40;
        let (mut nodes, mut current, mut used) = (Vec::new(), Vec::new(), 0usize);
        for (key, val) in level_items {
            let need = toc_size + key.len() + val.len();
            if !current.is_empty() && used + need > room {
                nodes.push(std::mem::take(&mut current));
                used = 0;
            }
            used += need;
            current.push((key, val));
        }
        nodes.push(current);
        nodes
    };
    let write = |image: &mut Image, node_items: &[Item], level: u16, root: bool, block: usize, oid: u64| {
        let kind = (if root { T_BTREE } else { T_NODE }) | if fixed.is_some() { PHYSICAL } else { 0 };
        let at = image.obj(block, oid, xid, kind, subtype);
        let flags = (if root { 1 } else { 0 }) | (if level == 0 { 2 } else { 0 }) | if fixed.is_some() { 4 } else { 0 };
        let table = toc_size * node_items.len();
        let d = &mut image.data;
        p16(d, at + 32, flags);
        p16(d, at + 34, level);
        p32(d, at + 36, node_items.len() as u32);
        p16(d, at + 40, 0);
        p16(d, at + 42, table as u16);
        let (keys, vals) = (at + 56 + table, at + BLOCK - if root { 40 } else { 0 });
        let (mut k_at, mut v_at) = (0usize, 0usize);
        for (i, (key, val)) in node_items.iter().enumerate() {
            v_at += val.len();
            if fixed.is_some() {
                p16(d, at + 56 + 4 * i, k_at as u16);
                p16(d, at + 56 + 4 * i + 2, v_at as u16);
            } else {
                p16(d, at + 56 + 8 * i, k_at as u16);
                p16(d, at + 56 + 8 * i + 2, key.len() as u16);
                p16(d, at + 56 + 8 * i + 4, v_at as u16);
                p16(d, at + 56 + 8 * i + 6, val.len() as u16);
            }
            put(d, keys + k_at, key);
            put(d, vals - v_at, val);
            k_at += key.len();
        }
        p16(d, at + 44, k_at as u16);
        p16(d, at + 46, ((vals - v_at) - (keys + k_at)) as u16);
        p16(d, at + 48, 0xFFFF);
        p16(d, at + 50, 0);
        p16(d, at + 52, 0xFFFF);
        p16(d, at + 54, 0);
    };

    let count = items.len() as u64;
    let longest_key = items.iter().map(|(k, _)| k.len()).max().unwrap_or(0) as u32;
    let longest_val = items.iter().map(|(_, v)| v.len()).max().unwrap_or(0) as u32;
    let (mut level, mut level_items, mut total_nodes) = (0u16, items, 0u64);
    loop {
        let nodes = pack(level_items);
        total_nodes += nodes.len() as u64;
        if nodes.len() == 1 {
            let (block, oid) = new_node(image);
            write(image, &nodes[0], level, true, block, oid);
            let at = block * BLOCK + BLOCK - 40;
            let (key_size, val_size) = fixed.unwrap_or((0, 0));
            let d = &mut image.data;
            for (i, v) in [0, BLOCK as u32, key_size, val_size, longest_key, longest_val].into_iter().enumerate() {
                p32(d, at + 4 * i, v);
            }
            p64(d, at + 24, count);
            p64(d, at + 32, total_nodes);
            return (block, oid);
        }
        let mut parents = Vec::new();
        for node_items in &nodes {
            let (block, oid) = new_node(image);
            write(image, node_items, level, false, block, oid);
            parents.push((node_items[0].0.clone(), oid.to_le_bytes().to_vec()));
        }
        level += 1;
        level_items = parents;
    }
}

fn omap(image: &mut Image, xid: u64, mappings: &BTreeMap<u64, usize>) -> usize {
    let block = image.alloc(1);
    let items = mappings
        .iter()
        .map(|(&oid, &paddr)| {
            let mut key = oid.to_le_bytes().to_vec();
            key.extend_from_slice(&xid.to_le_bytes());
            let mut val = 0u32.to_le_bytes().to_vec();
            val.extend_from_slice(&(BLOCK as u32).to_le_bytes());
            val.extend_from_slice(&(paddr as u64).to_le_bytes());
            (key, val)
        })
        .collect();
    let mut new_node = |image: &mut Image| {
        let b = image.alloc(1);
        (b, b as u64)
    };
    let (root, _) = btree(image, xid, T_OMAP, items, Some((16, 16)), &mut new_node);
    let at = image.obj(block, block as u64, xid, T_OMAP | PHYSICAL, 0);
    let d = &mut image.data;
    p32(d, at + 32, 0);
    p32(d, at + 36, 0);
    p32(d, at + 40, T_BTREE | PHYSICAL);
    p32(d, at + 44, T_BTREE | PHYSICAL);
    p64(d, at + 48, root as u64);
    block
}

fn inode(parent: u64, oid: u64, mode: u16, bsd_flags: u32, name: &str, size: Option<u64>, children: i32) -> Vec<u8> {
    let mut name_field = name.as_bytes().to_vec();
    name_field.push(0);
    let mut fields: Vec<(u8, u8, Vec<u8>)> = vec![(4, 2, name_field)];
    if let Some(size) = size {
        let mut d = Vec::new();
        for v in [size, size.div_ceil(BLOCK as u64) * BLOCK as u64, 0, size, 0] {
            d.extend_from_slice(&v.to_le_bytes());
        }
        fields.push((8, 0x20, d));
    }
    let mut table = Vec::new();
    let mut values = Vec::new();
    for (t, f, d) in &fields {
        table.extend_from_slice(&[*t, *f]);
        table.extend_from_slice(&(d.len() as u16).to_le_bytes());
        values.extend_from_slice(d);
        values.resize(values.len() + (8 - d.len() % 8) % 8, 0);
    }
    let mut out = Vec::new();
    for v in [
        parent,
        oid,
        1_700_000_000_000_000_000u64,
        1_700_000_000_000_000_000,
        1_700_000_000_000_000_000,
        1_700_000_000_000_000_000,
        0x8000,
    ] {
        out.extend_from_slice(&v.to_le_bytes());
    }
    let is_dir = mode & 0o170000 == 0o040000;
    out.extend_from_slice(&(if is_dir { children } else { 1 }).to_le_bytes());
    // protection class, write generation, BSD flags, uid, gid
    for v in [0u32, 0, bsd_flags, 0, 0] {
        out.extend_from_slice(&v.to_le_bytes());
    }
    out.extend_from_slice(&mode.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&0u64.to_le_bytes());
    out.extend_from_slice(&(fields.len() as u16).to_le_bytes());
    out.extend_from_slice(&(values.len() as u16).to_le_bytes());
    out.extend_from_slice(&table);
    out.extend_from_slice(&values);
    out
}

fn drec(parent: u64, name: &str, child: u64, kind: u16) -> Record {
    let h = mkapfs::name_hash(name);
    let mut raw = name.as_bytes().to_vec();
    raw.push(0);
    let mut rest = h.to_le_bytes().to_vec();
    rest.extend_from_slice(&raw);
    let mut val = child.to_le_bytes().to_vec();
    val.extend_from_slice(&0u64.to_le_bytes());
    val.extend_from_slice(&kind.to_le_bytes());
    let mut order = (h & 0xFFFF_FC00).to_be_bytes().to_vec();
    order.extend_from_slice(&raw);
    (parent, 9, order, rest, val)
}

fn xattr_inline(oid: u64, name: &str, data: &[u8]) -> Record {
    let mut xname = name.as_bytes().to_vec();
    xname.push(0);
    let mut rest = (xname.len() as u16).to_le_bytes().to_vec();
    rest.extend_from_slice(&xname);
    let mut val = 2u16.to_le_bytes().to_vec();
    val.extend_from_slice(&(data.len() as u16).to_le_bytes());
    val.extend_from_slice(data);
    (oid, 4, xname, rest, val)
}

fn xattr_dstream(oid: u64, name: &str, stream_id: u64, size: u64) -> Record {
    let mut xname = name.as_bytes().to_vec();
    xname.push(0);
    let mut rest = (xname.len() as u16).to_le_bytes().to_vec();
    rest.extend_from_slice(&xname);
    let alloced = size.div_ceil(BLOCK as u64) * BLOCK as u64;
    let mut val = 1u16.to_le_bytes().to_vec();
    val.extend_from_slice(&48u16.to_le_bytes());
    val.extend_from_slice(&stream_id.to_le_bytes());
    val.extend_from_slice(&size.to_le_bytes());
    val.extend_from_slice(&alloced.to_le_bytes());
    val.extend_from_slice(&[0u8; 24]);
    (oid, 4, xname, rest, val)
}

fn extent(stream_id: u64, logical_off: u64, phys_block: usize, block_count: usize) -> Record {
    let mut val = ((block_count * BLOCK) as u64).to_le_bytes().to_vec();
    val.extend_from_slice(&(phys_block as u64).to_le_bytes());
    val.extend_from_slice(&0u64.to_le_bytes());
    (stream_id, 8, logical_off.to_be_bytes().to_vec(), logical_off.to_le_bytes().to_vec(), val)
}

fn deflate_chunk(data: &[u8]) -> Vec<u8> {
    let mut enc = flate2::write::ZlibEncoder::new(Vec::new(), flate2::Compression::default());
    enc.write_all(data).unwrap();
    enc.finish().unwrap()
}

fn build_apple_fork_128k(seed: u8) -> Vec<u8> {
    // 128 KiB uncompressed = 2 x 64 KiB chunks of semi-compressible text/code-like data.
    let mut plain = vec![0u8; 2 * CHUNK];
    for (i, b) in plain.iter_mut().enumerate() {
        *b = if i % 64 < 48 {
            b'a' + ((i / 17 + i % 13 + seed as usize) % 26) as u8
        } else {
            ((i.wrapping_mul(31) ^ (seed as usize)) & 0x7f) as u8
        };
    }
    let chunks = [deflate_chunk(&plain[..CHUNK]), deflate_chunk(&plain[CHUNK..])];
    let mut cmpf = (chunks.len() as u32).to_le_bytes().to_vec();
    let mut at = 4 + 8 * chunks.len();
    for c in &chunks {
        cmpf.extend_from_slice(&(at as u32).to_le_bytes());
        cmpf.extend_from_slice(&(c.len() as u32).to_le_bytes());
        at += c.len();
    }
    for c in &chunks {
        cmpf.extend_from_slice(c);
    }
    let data_len = 4 + cmpf.len();
    let mut fork = Vec::with_capacity(0x100 + data_len + APPLE_MAP.len());
    for v in [0x100usize, 0x100 + data_len, data_len, APPLE_MAP.len()] {
        fork.extend_from_slice(&(v as u32).to_be_bytes());
    }
    fork.resize(0x100, 0);
    fork.extend_from_slice(&(cmpf.len() as u32).to_be_bytes());
    fork.extend_from_slice(&cmpf);
    fork.extend_from_slice(&APPLE_MAP);
    fork
}

fn build_bench_apfs_image(
    out: &Path,
    dirs: usize,
    files_per_dir: usize,
    compressed_every: usize,
) -> (usize, usize, u64) {
    let mut image = Image { data: Vec::new(), objects: Vec::new() };
    image.alloc(1); // block 0
    let desc = image.alloc(4);
    let data_area = image.alloc(4);
    let spaceman = data_area;
    image.obj(spaceman, 1024, 5, T_SPACEMAN | EPHEMERAL, 0);

    // Pre-build 4 distinct 2-chunk zlib resource forks (128 KiB uncompressed each).
    let forks: Vec<Vec<u8>> = (0..4u8).map(build_apple_fork_128k).collect();
    let mut decmpfs_attr = b"fpmc".to_vec();
    decmpfs_attr.extend_from_slice(&4u32.to_le_bytes());
    decmpfs_attr.extend_from_slice(&((2 * CHUNK) as u64).to_le_bytes());
    let plain_payload: Vec<u8> = (0..2048).map(|i| ((i * 29 + 7) & 0xff) as u8).collect();

    let mut records: Vec<Record> = Vec::new();
    let mut ids = 16u64;
    let mut total_files = 0usize;
    let mut compressed_files = 0usize;
    let mut uncompressed_bytes = 0u64;

    // Root directory (oid 2)
    records.push((2, 3, Vec::new(), Vec::new(), inode(1, 2, 0o40755, 0, "root", None, dirs as i32)));
    records.push((3, 3, Vec::new(), Vec::new(), inode(1, 3, 0o40755, 0, "private-dir", None, 0)));
    records.push(drec(1, "root", 2, 4));
    records.push(drec(1, "private-dir", 3, 4));

    for d in 0..dirs {
        let dir_oid = ids;
        ids += 1;
        let dir_name = format!("dir_{d:02}");
        records.push(drec(2, &dir_name, dir_oid, 4));
        records.push((
            dir_oid,
            3,
            Vec::new(),
            Vec::new(),
            inode(2, dir_oid, 0o40755, 0, &dir_name, None, files_per_dir as i32),
        ));

        for f in 0..files_per_dir {
            let file_oid = ids;
            ids += 1;
            let file_idx = d * files_per_dir + f;
            let is_comp = file_idx % compressed_every == 0;
            let fname = if is_comp { format!("cmp_{f:03}.bin") } else { format!("raw_{f:03}.dat") };
            records.push(drec(dir_oid, &fname, file_oid, 8));
            total_files += 1;

            if is_comp {
                compressed_files += 1;
                uncompressed_bytes += (2 * CHUNK) as u64;
                let fork = &forks[file_idx % forks.len()];
                let stream_oid = ids;
                ids += 1;
                let nblocks = fork.len().div_ceil(BLOCK);
                let phys = image.alloc(nblocks);
                put(&mut image.data, phys * BLOCK, fork);
                records.push((
                    file_oid,
                    3,
                    Vec::new(),
                    Vec::new(),
                    inode(dir_oid, file_oid, 0o100644, UF_COMPRESSED, &fname, None, 0),
                ));
                records.push(xattr_inline(file_oid, "com.apple.decmpfs", &decmpfs_attr));
                records.push(xattr_dstream(file_oid, "com.apple.ResourceFork", stream_oid, fork.len() as u64));
                records.push(extent(stream_oid, 0, phys, nblocks));
            } else {
                uncompressed_bytes += plain_payload.len() as u64;
                let phys = image.alloc(1);
                put(&mut image.data, phys * BLOCK, &plain_payload);
                records.push((
                    file_oid,
                    3,
                    Vec::new(),
                    Vec::new(),
                    inode(dir_oid, file_oid, 0o100644, 0, &fname, Some(plain_payload.len() as u64), 0),
                ));
                records.push(extent(file_oid, 0, phys, 1));
            }
        }
    }

    records.sort_by(|a, b| (a.0, a.1, &a.2).cmp(&(b.0, b.1, &b.2)));
    let items: Vec<Item> = records
        .into_iter()
        .map(|(obj, kind, _, rest, val)| {
            let mut key = (obj | kind << 60).to_le_bytes().to_vec();
            key.extend_from_slice(&rest);
            (key, val)
        })
        .collect();

    let xid = 5u64;
    let mut next_oid = 1100u64;
    let mut nodes = BTreeMap::new();
    let mut new_node = |image: &mut Image| {
        let block = image.alloc(1);
        let node_oid = next_oid;
        next_oid += 1;
        nodes.insert(node_oid, block);
        (block, node_oid)
    };
    let (_, root_oid) = btree(&mut image, xid, T_FSTREE, items, None, &mut new_node);
    let vol_omap = omap(&mut image, xid, &nodes);

    let vol_block = image.alloc(1);
    let vol_oid = 1026u64;
    let at = image.obj(vol_block, vol_oid, xid, T_FS, 0);
    let d = &mut image.data;
    put(d, at + 32, b"APSB");
    p32(d, at + 36, 0);
    p64(d, at + 56, 0x8);
    p32(d, at + 116, T_BTREE);
    p32(d, at + 120, T_BTREE | PHYSICAL);
    p32(d, at + 124, T_BTREE | PHYSICAL);
    p64(d, at + 128, vol_omap as u64);
    p64(d, at + 136, root_oid);
    p64(d, at + 176, ids);
    put(d, at + 240, &mkapfs::uuid5_dns("oneios-bench-apfs"));
    p64(d, at + 264, 1);
    put(d, at + 704, b"BenchOS");

    let mut mappings = BTreeMap::new();
    mappings.insert(vol_oid, vol_block);
    let container_omap = omap(&mut image, xid, &mappings);

    let cpm = desc;
    let at = image.obj(cpm, cpm as u64, xid, T_CPMAP | PHYSICAL, 0);
    let d = &mut image.data;
    p32(d, at + 32, 1);
    p32(d, at + 36, 1);
    for (i, v) in [T_SPACEMAN | EPHEMERAL, 0, BLOCK as u32, 0].into_iter().enumerate() {
        p32(d, at + 40 + 4 * i, v);
    }
    p64(d, at + 56, 0);
    p64(d, at + 64, 1024);
    p64(d, at + 72, spaceman as u64);

    let count = image.data.len() / BLOCK;
    let mut sb = vec![0u8; BLOCK];
    put(&mut sb, 32, b"NXSB");
    p32(&mut sb, 36, BLOCK as u32);
    p64(&mut sb, 40, count as u64);
    p64(&mut sb, 64, 2);
    put(&mut sb, 72, &mkapfs::uuid5_dns("oneios-bench-container"));
    p64(&mut sb, 88, next_oid + 1000);
    p64(&mut sb, 96, xid + 1);
    p32(&mut sb, 104, 4);
    p32(&mut sb, 108, 4);
    p64(&mut sb, 112, desc as u64);
    p64(&mut sb, 120, data_area as u64);
    for (i, v) in [0u32, 0, 0, 2, 0, 1].into_iter().enumerate() {
        p32(&mut sb, 128 + 4 * i, v);
    }
    p64(&mut sb, 152, 1024);
    p64(&mut sb, 160, container_omap as u64);
    p32(&mut sb, 180, 100);
    p64(&mut sb, 184, vol_oid);

    put(&mut image.data, (desc + 1) * BLOCK, &sb);
    image.obj(desc + 1, 1, xid, T_NXSB | EPHEMERAL, 0);
    put(&mut image.data, 0, &sb);
    image.obj(0, 1, xid, T_NXSB | EPHEMERAL, 0);
    image.finish();
    std::fs::write(out, &image.data).unwrap();
    (total_files, compressed_files, uncompressed_bytes)
}

fn scratch(name: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("oneios-bench-apfs-{name}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    dir
}

#[test]
#[ignore]
fn bench_apfs_tree_walk_and_decmpfs() {
    let dir = scratch("walk-decmpfs");
    let img = dir.join("bench.img");
    let copy_dst = dir.join("copied");
    // 20 dirs x 100 files = 2,000 files; every 4th is a 2-chunk 128 KiB decmpfs file (500 total).
    let (total_files, compressed_files, uncompressed_bytes) = build_bench_apfs_image(&img, 20, 100, 4);
    assert_eq!((total_files, compressed_files), (2000, 500));
    let img_str = img.to_str().unwrap();

    let t0 = Instant::now();
    let tree = apfs_tools::open(img_str, None, Pick::Block0).unwrap();
    let walked = black_box(tree.walk("/").unwrap());
    let walk_ms = t0.elapsed().as_secs_f64() * 1000.0;
    assert_eq!(walked.len(), 1 + 20 + 2000);

    let t1 = Instant::now();
    let checked = black_box(apfs_tools::check_tree(&tree, img_str, "/", false).unwrap());
    let check_ms = t1.elapsed().as_secs_f64() * 1000.0;
    assert_eq!(checked.files, 2000);
    assert_eq!(checked.compressed, 500);
    assert!(checked.bad.is_empty(), "bad compressed files: {:?}", checked.bad);

    let t2 = Instant::now();
    let copied = black_box(apfs_tools::copy_to(img_str, "/", copy_dst.to_str().unwrap(), None, Pick::Block0).unwrap());
    let copy_ms = t2.elapsed().as_secs_f64() * 1000.0;
    assert_eq!(copied.files, 2000);
    assert_eq!(copied.compressed, 500);
    assert_eq!(copied.skipped, 0);
    assert_eq!(copied.bytes, uncompressed_bytes);

    let total_ms = walk_ms + check_ms + copy_ms;
    let total_s = total_ms / 1000.0;
    let total_mb = (uncompressed_bytes as f64 * 2.0) / (1024.0 * 1024.0);
    println!(
        "BENCH bench_apfs_tree_walk_and_decmpfs: {:.2} ms (walk={:.2} ms, check_tree={:.2} ms, copy_to={:.2} ms, {:.0} files/s, {:.1} MB/s)",
        total_ms,
        walk_ms,
        check_ms,
        copy_ms,
        (total_files as f64) / total_s,
        total_mb / total_s
    );

    let _ = std::fs::remove_dir_all(&dir);
}
