//! File contents and directory listings of a volume, for tools that read an image without mounting it
//! (`oneios-tool ioslog`, `image apfs-ls`, `image apfs-copy`). imagetool.py has no such part: its `ApfsTree`
//! reads owners only. Layouts: Apple's "Apple File System Reference" (j_inode_val_t, j_drec_val_t,
//! j_file_extent_*, fext_tree_*). Which checkpoint is read, and the checks before every read: `check.rs`.
//!
//! Hand-written because no maintained Rust crate reads iOS's sealed volumes or any volume but the first
//! (tools/oneios-tool/README.md "APFS").

use super::*;

/// APFS's checksum of a block: Fletcher 64 over the 32-bit words after the checksum field.
pub(super) fn fletcher64(block: &[u8]) -> u64 {
    let (mut a, mut b) = (0u64, 0u64);
    for (i, word) in block[8..].as_chunks::<4>().0.iter().enumerate() {
        a += u32::from_le_bytes(*word) as u64;
        b += a;
        // reduced in runs: 1024 additions of 32-bit words cannot overflow 64 bits
        if i % 1024 == 1023 {
            a %= 0xFFFF_FFFF;
            b %= 0xFFFF_FFFF;
        }
    }
    a %= 0xFFFF_FFFF;
    b %= 0xFFFF_FFFF;
    let low = 0xFFFF_FFFF - (a + b) % 0xFFFF_FFFF;
    let high = 0xFFFF_FFFF - (a + low) % 0xFFFF_FFFF;
    high << 32 | low
}

/// One name in a directory. `kind` is the record's DT_ type.
#[derive(Clone, Debug, PartialEq)]
pub struct DirEnt {
    pub name: String,
    pub id: u64,
    pub kind: u16,
}

/// An inode: what a copy of a file needs.
#[derive(Clone, Debug, PartialEq)]
pub struct Stat {
    pub id: u64,
    /// The object the file's extents are recorded under.
    pub private_id: u64,
    pub mode: u16,
    pub uid: u32,
    pub gid: u32,
    pub bsd_flags: u32,
    /// The data stream's size (0 when the inode has none).
    pub size: u64,
    /// Modification time, nanoseconds since 1970.
    pub mtime: u64,
}

/// An inode together with its `com.apple.decmpfs` and `com.apple.ResourceFork` attributes,
/// collected in a single `records()` traversal when reading or checking compressed files.
pub struct StatDecmpfs {
    pub stat: Stat,
    pub decmpfs: Option<Vec<u8>>,
    pub resource_fork: Option<Vec<u8>>,
}

enum RawXattr {
    Inline(Vec<u8>),
    Stream(u64, u64),
}

pub const DT_DIR: u16 = 4;
pub const DT_REG: u16 = 8;
pub const DT_LNK: u16 = 10;
const TYPE_FILE_EXTENT: u64 = 8;
const UF_COMPRESSED: u32 = 0x20;
const LENGTH_MASK: u64 = 0x00FF_FFFF_FFFF_FFFF;

impl ApfsTree {
    /// How many volumes the container has: at its newest checkpoint that passes the checks (`newest`), or as
    /// block 0 lists them. Checked either way (`check.rs`).
    pub fn volume_count(path: &str, newest: bool) -> Result<usize, Fail> {
        Container::open(path, if newest { Pick::Newest } else { Pick::Block0 })?.volume_count()
    }

    /// The entries of directory `oid`, in the order of its records (by name hash on a volume with hashed names).
    pub fn list(&self, oid: u64) -> Result<Vec<DirEnt>, Fail> {
        let mut out = Vec::new();
        let bad = || self.bad();
        self.records(oid, self.root, 0, &mut |kind, key, val| {
            if kind == TYPE_DIR_REC {
                let name = if (u32_at(key, 8).ok_or_else(bad)? & 0x3FF) as i64 == key.len() as i64 - 12 {
                    &key[12..]
                } else if u16_at(key, 8).ok_or_else(bad)? as i64 == key.len() as i64 - 10 {
                    &key[10..]
                } else {
                    return Err(err!("{}: a directory record of object {oid} with an unknown key layout", self.path));
                };
                out.push(DirEnt {
                    name: self.name(name)?,
                    id: u64_at(val, 0).ok_or_else(bad)?,
                    kind: u16_at(val, 16).unwrap_or(0) & 0xF,
                });
            }
            Ok(())
        })?;
        Ok(out)
    }

    /// The object of `path` below the volume's root (`None`: no such entry). Names are compared byte for byte.
    pub fn find(&self, path: &str) -> Result<Option<u64>, Fail> {
        let mut oid = ROOT_DIR;
        for part in path.split('/').filter(|p| !p.is_empty()) {
            match self.list(oid)?.into_iter().rev().find(|e| e.name == part) {
                Some(e) => oid = e.id,
                None => return Ok(None),
            }
        }
        Ok(Some(oid))
    }

    pub fn stat(&self, oid: u64) -> Result<Stat, Fail> {
        let (st, raw_decmpfs, _) = self.scan_inode_and_decmpfs(oid, false)?;
        let mut st = st;
        if st.bsd_flags & UF_COMPRESSED != 0 {
            if let Some(raw) = raw_decmpfs {
                if let Some(value) = self.resolve_raw_xattr(raw)? {
                    if let Some((_, size)) = decmpfs::header(&value) {
                        st.size = size;
                    }
                }
            }
        }
        Ok(st)
    }

    /// Collect `Stat`, `com.apple.decmpfs`, and (when needed) `com.apple.ResourceFork` in one `records()` pass.
    pub fn stat_and_decmpfs(&self, oid: u64) -> Result<StatDecmpfs, Fail> {
        let (mut st, raw_decmpfs, raw_fork) = self.scan_inode_and_decmpfs(oid, true)?;
        if st.bsd_flags & UF_COMPRESSED == 0 {
            return Ok(StatDecmpfs { stat: st, decmpfs: None, resource_fork: None });
        }
        let decmpfs = match raw_decmpfs {
            Some(raw) => self.resolve_raw_xattr(raw)?,
            None => None,
        };
        let mut need_fork = true;
        if let Some(attr) = &decmpfs {
            if let Some((kind, size)) = decmpfs::header(attr) {
                st.size = size;
                need_fork = decmpfs::in_resource_fork(kind);
            }
        }
        let resource_fork = if need_fork {
            match raw_fork {
                Some(raw) => self.resolve_raw_xattr(raw)?,
                None => None,
            }
        } else {
            None
        };
        Ok(StatDecmpfs { stat: st, decmpfs, resource_fork })
    }

    fn scan_inode_and_decmpfs(
        &self,
        oid: u64,
        want_fork: bool,
    ) -> Result<(Stat, Option<RawXattr>, Option<RawXattr>), Fail> {
        let mut found: Option<Stat> = None;
        let mut decmpfs: Option<RawXattr> = None;
        let mut fork: Option<RawXattr> = None;
        let bad = || self.bad();
        self.records(oid, self.root, 0, &mut |kind, key, val| {
            if kind == TYPE_INODE {
                let mut size = 0;
                // The extended fields: a count, the bytes used, a table of (type, flags, size), then the values,
                // each padded to 8 bytes. Type 8 is the data stream (its first field: the size).
                if let Some(count) = u16_at(val, 92) {
                    let mut at = 96 + 4 * count as usize;
                    for i in 0..count as usize {
                        let field = *val.get(96 + 4 * i).ok_or_else(bad)?;
                        let len = u16_at(val, 96 + 4 * i + 2).ok_or_else(bad)? as usize;
                        if field == 8 {
                            size = u64_at(val, at).ok_or_else(bad)?;
                        }
                        at += (len + 7) & !7;
                    }
                }
                found = Some(Stat {
                    id: oid,
                    private_id: u64_at(val, 8).ok_or_else(bad)?,
                    mode: u16_at(val, 80).ok_or_else(bad)?,
                    uid: u32_at(val, 72).ok_or_else(bad)?,
                    gid: u32_at(val, 76).ok_or_else(bad)?,
                    bsd_flags: u32_at(val, 68).ok_or_else(bad)?,
                    size,
                    mtime: u64_at(val, 24).ok_or_else(bad)?,
                });
            } else if kind == TYPE_XATTR && found.as_ref().is_none_or(|st| st.bsd_flags & UF_COMPRESSED != 0) {
                match self.xattr_name_str(key)? {
                    "com.apple.decmpfs" if decmpfs.is_none() => {
                        decmpfs = self.parse_raw_xattr(val)?;
                    }
                    "com.apple.ResourceFork" if want_fork && fork.is_none() => {
                        fork = self.parse_raw_xattr(val)?;
                    }
                    _ => {}
                }
            }
            Ok(())
        })?;
        let st = found.ok_or_else(|| err!("{}: object {oid} has no inode record", self.path))?;
        Ok((st, decmpfs, fork))
    }

    fn xattr_name_str<'a>(&self, key: &'a [u8]) -> Result<&'a str, Fail> {
        let n = u16_at(key, 8).ok_or_else(|| self.bad())? as usize;
        let start = 10.min(key.len());
        let raw = &key[start..(10 + n).min(key.len()).max(start)];
        let end = raw.iter().rposition(|b| *b != 0).map_or(0, |i| i + 1);
        std::str::from_utf8(&raw[..end]).map_err(|_| {
            crash!(
                "{}: a name in the volume's records is not UTF-8 ({}); this tool reads UTF-8 names only, use scripts/image/imagetool.py",
                self.path,
                String::from_utf8_lossy(&raw[..end])
            )
        })
    }

    fn parse_raw_xattr(&self, val: &[u8]) -> Result<Option<RawXattr>, Fail> {
        let bad = || self.bad();
        let flags = u16_at(val, 0).ok_or_else(bad)?;
        if flags & 2 != 0 {
            let len = u16_at(val, 2).ok_or_else(bad)? as usize;
            Ok(Some(RawXattr::Inline(val.get(4..4 + len).ok_or_else(bad)?.to_vec())))
        } else if flags & 1 != 0 {
            Ok(Some(RawXattr::Stream(u64_at(val, 4).ok_or_else(bad)?, u64_at(val, 12).ok_or_else(bad)?)))
        } else {
            Ok(None)
        }
    }

    fn resolve_raw_xattr(&self, raw: RawXattr) -> Result<Option<Vec<u8>>, Fail> {
        match raw {
            RawXattr::Inline(v) => Ok(Some(v)),
            RawXattr::Stream(id, size) => Ok(Some(self.read_stream(id, size)?)),
        }
    }

    /// The value of extended attribute `name` of `oid` (`None`: no such attribute). A symbolic link's target is
    /// `com.apple.fs.symlink`.
    pub fn xattr(&self, oid: u64, name: &str) -> Result<Option<Vec<u8>>, Fail> {
        let mut found = None;
        self.records(oid, self.root, 0, &mut |kind, key, val| {
            if kind == TYPE_XATTR && found.is_none() && self.xattr_name_str(key)? == name {
                found = self.parse_raw_xattr(val)?;
            }
            Ok(())
        })?;
        match found {
            Some(raw) => self.resolve_raw_xattr(raw),
            None => Ok(None),
        }
    }

    /// The extents of data stream `id`: (offset in the file, length, first block; block 0 is a hole).
    /// When `max_offset` is `Some(cap)`, extents starting at or after `cap` are skipped.
    fn extents(&self, id: u64, max_offset: Option<u64>) -> Result<Vec<(u64, u64, u64)>, Fail> {
        let mut out = Vec::new();
        let bad = || self.bad();
        if self.fext_root != 0 {
            self.fext(id, self.fext_root, 0, max_offset, &mut out)?;
            return Ok(out);
        }
        self.records(id, self.root, 0, &mut |kind, key, val| {
            if kind == TYPE_FILE_EXTENT {
                let offset = u64_at(key, 8).ok_or_else(bad)?;
                if max_offset.is_some_and(|cap| offset >= cap) {
                    return Ok(());
                }
                out.push((offset, u64_at(val, 0).ok_or_else(bad)? & LENGTH_MASK, u64_at(val, 8).ok_or_else(bad)?));
            }
            Ok(())
        })?;
        Ok(out)
    }

    /// The extents of `id` in a sealed volume's extent tree: physical nodes, keys (stream, offset), values
    /// (length, block).
    fn fext(
        &self,
        id: u64,
        paddr: u64,
        depth: u32,
        max_offset: Option<u64>,
        out: &mut Vec<(u64, u64, u64)>,
    ) -> Result<(), Fail> {
        if depth > 64 {
            return Err(crash!("{}: the extent tree is deeper than 64 levels", self.path));
        }
        let bad = || self.bad();
        // (a child was checked when its parent named it, below)
        let n = if depth == 0 {
            self.node_at(
                paddr,
                check::Want {
                    what: check::What::ExtentNode,
                    from: check::NOWHERE,
                    oid: Some(paddr),
                    root: true,
                    level: None,
                },
            )?
        } else {
            self.node(paddr)?
        };
        let fixed = n.flags & 4 != 0;
        let toc_kv = |i: usize| -> Result<(usize, usize), Fail> {
            if fixed {
                Ok((
                    u16_at(n.data, n.toc + 4 * i).ok_or_else(bad)? as usize,
                    u16_at(n.data, n.toc + 4 * i + 2).ok_or_else(bad)? as usize,
                ))
            } else {
                Ok((
                    u16_at(n.data, n.toc + 8 * i).ok_or_else(bad)? as usize,
                    u16_at(n.data, n.toc + 8 * i + 4).ok_or_else(bad)? as usize,
                ))
            }
        };
        // Binary search for the first entry with stream >= id directly over the node's TOC bytes.
        let (mut lo, mut hi) = (0usize, n.nkeys);
        while lo < hi {
            let mid = lo + (hi - lo) / 2;
            let (k, _) = toc_kv(mid)?;
            let stream = u64_at(n.data, n.keys + k).ok_or_else(bad)?;
            if stream < id {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if n.level == 0 {
            for i in lo..n.nkeys {
                let (k, v) = toc_kv(i)?;
                let key = n.keys + k;
                let stream = u64_at(n.data, key).ok_or_else(bad)?;
                if stream != id {
                    break;
                }
                let offset = u64_at(n.data, key + 8).ok_or_else(bad)?;
                if max_offset.is_some_and(|cap| offset >= cap) {
                    break;
                }
                let value = n.vals.checked_sub(v).ok_or_else(bad)?;
                out.push((
                    offset,
                    u64_at(n.data, value).ok_or_else(bad)? & LENGTH_MASK,
                    u64_at(n.data, value + 8).ok_or_else(bad)?,
                ));
            }
            return Ok(());
        }
        let start = lo.saturating_sub(1);
        for i in start..n.nkeys {
            let (k, v) = toc_kv(i)?;
            let key = n.keys + k;
            let first = u64_at(n.data, key).ok_or_else(bad)?;
            if first > id {
                break;
            }
            if first == id && max_offset.is_some_and(|cap| u64_at(n.data, key + 8).unwrap_or(0) >= cap) {
                break;
            }
            let value = n.vals.checked_sub(v).ok_or_else(bad)?;
            let child = u64_at(n.data, value).ok_or_else(bad)?;
            if self.strict {
                self.node_at(
                    child,
                    check::Want {
                        what: check::What::ExtentNode,
                        from: paddr,
                        oid: Some(child),
                        root: false,
                        level: Some(n.level.wrapping_sub(1)),
                    },
                )?;
            }
            self.fext(id, child, depth + 1, max_offset, out)?;
        }
        Ok(())
    }

    /// The whole contents of file `oid`; a file kept compressed (decmpfs) is decoded.
    pub fn read_file(&self, oid: u64) -> Result<Vec<u8>, Fail> {
        let info = self.stat_and_decmpfs(oid)?;
        if info.stat.bsd_flags & UF_COMPRESSED != 0 {
            let attr = info.decmpfs.ok_or_else(|| {
                err!("{}: object {oid} is marked compressed and has no com.apple.decmpfs attribute", self.path)
            })?;
            let fork = info.resource_fork;
            return decmpfs::decode(&attr, move || fork.ok_or_else(|| "no resource fork".to_string()))
                .map_err(|e| err!("{}: object {oid}, a compressed file (decmpfs): {e}", self.path));
        }
        self.read_stream(info.stat.private_id, info.stat.size)
    }

    /// Read file contents using a `Stat` already obtained from `stat()` (avoids re-statting uncompressed files).
    pub fn read_file_with_stat(&self, st: &Stat) -> Result<Vec<u8>, Fail> {
        if st.bsd_flags & UF_COMPRESSED == 0 {
            return self.read_stream(st.private_id, st.size);
        }
        self.read_file(st.id)
    }

    /// Read at most the first `max_bytes` bytes of file `oid`. For uncompressed files, allocates only
    /// `st.size.min(max_bytes)` bytes and reads only extents overlapping `[0, cap)`.
    pub fn read_file_head(&self, oid: u64, max_bytes: usize) -> Result<Vec<u8>, Fail> {
        let info = self.stat_and_decmpfs(oid)?;
        if info.stat.bsd_flags & UF_COMPRESSED != 0 {
            let attr = info.decmpfs.ok_or_else(|| {
                err!("{}: object {oid} is marked compressed and has no com.apple.decmpfs attribute", self.path)
            })?;
            let fork = info.resource_fork;
            let mut data = decmpfs::decode(&attr, move || fork.ok_or_else(|| "no resource fork".to_string()))
                .map_err(|e| err!("{}: object {oid}, a compressed file (decmpfs): {e}", self.path))?;
            data.truncate(max_bytes);
            return Ok(data);
        }
        self.read_stream_head(info.stat.private_id, info.stat.size, max_bytes)
    }

    /// `size` bytes of data stream `id`.
    fn read_stream(&self, id: u64, size: u64) -> Result<Vec<u8>, Fail> {
        self.read_stream_head(id, size, usize::MAX)
    }

    /// Up to `max_bytes` bytes from the start of data stream `id` (whose total size is `size`).
    fn read_stream_head(&self, id: u64, size: u64, max_bytes: usize) -> Result<Vec<u8>, Fail> {
        if size > self.map.len() as u64 {
            return Err(err!("{}: stream {id} says it has {size} bytes, more than the image", self.path));
        }
        let cap = size.min(max_bytes as u64);
        if cap == 0 {
            return Ok(Vec::new());
        }
        let mut data = vec![0u8; cap as usize];
        let limit = (cap < size).then_some(cap);
        for (offset, len, block) in self.extents(id, limit)? {
            if block == 0 || offset >= cap {
                continue;
            }
            let len = len.min(cap - offset) as usize;
            data[offset as usize..offset as usize + len].copy_from_slice(self.extent_at(id, offset, len, block)?);
        }
        Ok(data)
    }

    /// Check compressed file layout and decode chunks into a reusable scratch buffer from an already-fetched `StatDecmpfs`.
    pub fn compressed_problem_of(info: &StatDecmpfs) -> Option<String> {
        if info.stat.bsd_flags & UF_COMPRESSED == 0 {
            return None;
        }
        let Some(attr) = info.decmpfs.as_deref() else {
            return Some("marked compressed, and has no com.apple.decmpfs attribute".into());
        };
        let kind = decmpfs::header(attr).map_or(0, |(k, _)| k);
        let fork = if decmpfs::in_resource_fork(kind) { info.resource_fork.as_deref() } else { None };
        if let Err(e) = decmpfs::check_layout(attr, fork) {
            return Some(format!("kind {kind}: {e}"));
        }
        decmpfs::verify(attr, fork).err().map(|e| format!("kind {kind}: {e}"))
    }

    /// Compressed file's layout in one line from an already-fetched `StatDecmpfs`; `None` when not compressed.
    pub fn compressed_layout_of(info: &StatDecmpfs) -> Option<String> {
        if info.stat.bsd_flags & UF_COMPRESSED == 0 {
            return None;
        }
        let attr = info.decmpfs.as_deref().unwrap_or(&[]);
        Some(decmpfs::describe(attr, info.resource_fork.as_deref()))
    }

    /// Whether iOS can read compressed file `oid`: `None` when it can (or the file is not compressed), else why not.
    /// The layout as iOS's reader needs it (`decmpfs::check_layout`: a kind 4 resource fork's map, the chunk
    /// tables), then the whole decode to the plain size. A volume that cannot be read at all is the `Err`.
    pub fn compressed_problem(&self, oid: u64) -> Result<Option<String>, Fail> {
        let info = self.stat_and_decmpfs(oid)?;
        Ok(Self::compressed_problem_of(&info))
    }

    /// Compressed file `oid`'s layout in one line (`decmpfs::describe`); `None` when it is not compressed.
    pub fn compressed_layout(&self, oid: u64) -> Result<Option<String>, Fail> {
        let info = self.stat_and_decmpfs(oid)?;
        Ok(Self::compressed_layout_of(&info))
    }

    /// Whether `oid`'s contents are kept compressed (decmpfs); `read_file` decodes them.
    pub fn is_compressed(st: &Stat) -> bool {
        st.bsd_flags & UF_COMPRESSED != 0
    }
}
