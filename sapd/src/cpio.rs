//! The old portable ASCII cpio format used by Apple's software-update payload.
//!
//! Port of ipatool v2.7.0 `internal/sap/cpio` (MIT): a streaming reader that
//! yields each entry's name and body so the few files the SAP engine needs can
//! be located without retaining the whole (large) archive in memory.

use std::io::{self, Read};

/// The fixed ASCII cpio header ("070707" magic, 13 octal fields of 6 digits).
const HEADER_SIZE: usize = 76;
const NAME_SIZE_OFFSET: usize = 59;
const FILE_SIZE_OFFSET: usize = 65;
const HEADER_MAGIC: &[u8; 6] = b"070707";
const TRAILER_NAME: &[u8] = b"TRAILER!!!";

/// A streaming reader over an old-style ASCII cpio archive.
pub struct Reader<R: Read> {
    source: R,
    current: Option<usize>, // bytes of the current entry already consumed
}

impl<R: Read> Reader<R> {
    pub fn new(source: R) -> Self {
        Reader { source, current: None }
    }

    /// Advance to the next entry, returning `(name, size)`; `None` at the end.
    /// The body must be read (or skipped) before the next call.
    pub fn next(&mut self) -> io::Result<Option<(String, usize)>> {
        if let Some(remaining) = self.current.take() {
            if remaining != 0 {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "cpio entry body was not consumed",
                ));
            }
        }

        let mut header = [0u8; HEADER_SIZE];
        self.source.read_exact(&mut header).map_err(|e| {
            if e.kind() == io::ErrorKind::UnexpectedEof {
                io::Error::new(io::ErrorKind::UnexpectedEof, "truncated cpio header")
            } else {
                e
            }
        })?;
        if &header[..6] != HEADER_MAGIC {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("invalid cpio magic {:?}", &header[..6]),
            ));
        }

        let name_size = parse_octal(&header[NAME_SIZE_OFFSET..FILE_SIZE_OFFSET])?;
        let file_size = parse_octal(&header[FILE_SIZE_OFFSET..HEADER_SIZE])?;
        if name_size == 0 {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "cpio name size is zero"));
        }

        let mut name = vec![0u8; name_size];
        self.source.read_exact(&mut name)?;
        if name.last() != Some(&0) {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "cpio name is not NUL-terminated"));
        }
        name.pop();
        if name == TRAILER_NAME {
            return Ok(None);
        }

        self.current = Some(file_size);
        let name = String::from_utf8_lossy(&name).into_owned();
        Ok(Some((name, file_size)))
    }

    /// Read up to `buf.len()` bytes of the current entry's body.
    pub fn read_body(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let remaining = self.current.ok_or_else(|| {
            io::Error::new(io::ErrorKind::InvalidData, "read_body before next()")
        })?;
        if remaining == 0 {
            return Ok(0);
        }
        let want = buf.len().min(remaining);
        let n = self.source.read(&mut buf[..want])?;
        self.current = Some(remaining - n);
        Ok(n)
    }

    /// Skip the rest of the current entry's body.
    pub fn skip_body(&mut self) -> io::Result<()> {
        let mut scratch = [0u8; 8192];
        loop {
            let n = self.read_body(&mut scratch)?;
            if n == 0 {
                return Ok(());
            }
        }
    }
}

fn parse_octal(bytes: &[u8]) -> io::Result<usize> {
    let text = std::str::from_utf8(bytes)
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "cpio field is not ASCII"))?;
    usize::from_str_radix(text.trim(), 8)
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, format!("invalid cpio octal {text:?}")))
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Build a tiny Apple-style cpio archive with two files. The header layout
    /// is the reference's (its `cpioEntry`): magic(6) + 7 fields of 6 +
    /// mtime(11) + namesize(6) + filesize(11) = 76 bytes, no body padding.
    fn sample_archive() -> Vec<u8> {
        let mut out = Vec::new();
        let mut push = |name: &[u8], body: &[u8]| {
            let mut header = [0u8; HEADER_SIZE];
            header[..6].copy_from_slice(HEADER_MAGIC);
            for slot in header[6..48].chunks_mut(6) {
                slot.copy_from_slice(b"000000");
            }
            header[48..59].copy_from_slice(b"00000000000"); // mtime
            let name_size = name.len() + 1;
            header[NAME_SIZE_OFFSET..FILE_SIZE_OFFSET].copy_from_slice(format!("{name_size:06o}").as_bytes());
            header[FILE_SIZE_OFFSET..].copy_from_slice(format!("{:011o}", body.len()).as_bytes());
            out.extend_from_slice(&header);
            out.extend_from_slice(name);
            out.push(0);
            out.extend_from_slice(body);
        };
        push(b"a", b"hello");
        push(b"b", b"world!");
        // trailer
        let mut t = [0u8; HEADER_SIZE];
        t[..6].copy_from_slice(HEADER_MAGIC);
        let n = TRAILER_NAME.len() + 1;
        t[NAME_SIZE_OFFSET..FILE_SIZE_OFFSET].copy_from_slice(format!("{n:06o}").as_bytes());
        t[FILE_SIZE_OFFSET..].copy_from_slice(b"00000000000"); // 11 bytes
        out.extend_from_slice(&t);
        out.extend_from_slice(TRAILER_NAME);
        out.push(0);
        out
    }

    #[test]
    fn reads_entries_and_trailer() {
        let data = sample_archive();
        let mut r = Reader::new(&data[..]);
        let (name, size) = r.next().unwrap().unwrap();
        assert_eq!(name, "a");
        assert_eq!(size, 5);
        let mut buf = [0u8; 16];
        let mut body = Vec::new();
        loop {
            let n = r.read_body(&mut buf).unwrap();
            if n == 0 {
                break;
            }
            body.extend_from_slice(&buf[..n]);
        }
        assert_eq!(body, b"hello");
        let (name, _) = r.next().unwrap().unwrap();
        assert_eq!(name, "b");
        r.skip_body().unwrap();
        assert!(r.next().unwrap().is_none());
    }

    #[test]
    fn rejects_bad_magic() {
        let mut r = Reader::new(&[0u8; 64][..]);
        assert!(r.next().is_err());
    }
}
