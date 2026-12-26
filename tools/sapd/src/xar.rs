//! A minimal reader for the XAR container format (Apple's update packages).
//!
//! Only what the SAP asset fetch needs: the container header, the (zlib)
//! compressed TOC, and the heap offset + length of a named file — here the
//! update package's `Payload`. Port of the subset of
//! `github.com/blacktop/go-macho/pkg/xar` (BSD-3-Clause) that ipatool v2.7.0's
//! `internal/sap/assets` uses.

use flate2::read::ZlibDecoder;
use quick_xml::events::Event;
use quick_xml::Reader as XmlReader;
use std::io::{self, Read, Seek, SeekFrom};

const XAR_MAGIC: &[u8; 4] = b"xar!";
const HEADER_SIZE: usize = 28;

/// A seekable byte source (a local file, or a ranged HTTP file).
pub trait Source: Read + Seek {}

impl<T: Read + Seek> Source for T {}

/// A file entry found in the XAR TOC.
#[derive(Clone)]
pub struct XarFile {
    pub name: String,
    /// 1-based offset relative to the heap start.
    pub offset: u64,
    /// Length in bytes inside the heap.
    pub length: u64,
}

/// A parsed XAR container over `source`.
pub struct Xar<S: Source> {
    source: S,
    /// Absolute offset where the heap begins.
    heap_start: u64,
    files: Vec<XarFile>,
}

fn be_u16(b: &[u8]) -> u16 {
    u16::from_be_bytes([b[0], b[1]])
}
fn be_u64(b: &[u8]) -> u64 {
    u64::from_be_bytes([b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]])
}

impl<S: Source> Xar<S> {
    /// Parse the container header and TOC. `toc_limit` caps the TOC size.
    pub fn open(mut source: S) -> io::Result<Xar<S>> {
        let mut header = [0u8; HEADER_SIZE];
        source.read_exact(&mut header)?;
        if &header[0..4] != XAR_MAGIC {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "not an XAR container"));
        }
        let header_size = be_u16(&header[4..6]) as usize;
        let toc_compressed = be_u64(&header[8..16]);
        let _toc_uncompressed = be_u64(&header[16..24]);
        if header_size < HEADER_SIZE {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "XAR header too small"));
        }
        if toc_compressed > 64 << 20 {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "XAR TOC too large"));
        }
        // The TOC follows the header; the heap begins right after it (the TOC's
        // own checksum and the other files are heap entries). Verified against
        // OSXUpd10.9.pkg: the Payload entry's offset (4175029) lands on the
        // bzip2 stream's "BZh9" at heap_start + offset, offset used as-is.
        source.seek(SeekFrom::Start(header_size as u64))?;
        let mut toc = vec![0u8; toc_compressed as usize];
        source.read_exact(&mut toc)?;
        let heap_start = header_size as u64 + toc_compressed;

        let mut decoder = ZlibDecoder::new(&toc[..]);
        let mut xml = Vec::new();
        decoder.read_to_end(&mut xml)?;

        let files = parse_toc(&xml)?;
        Ok(Xar { source, heap_start, files })
    }

    /// The named file entry, if present.
    pub fn find(&self, name: &str) -> Option<&XarFile> {
        self.files.iter().find(|f| f.name == name)
    }

    /// A reader positioned at the start of `file`'s data in the heap.
    pub fn open_file(&mut self, file: &XarFile) -> io::Result<impl Read + '_> {
        // XAR heap offsets are used as-is relative to the heap start.
        let abs = self.heap_start + file.offset;
        self.source.seek(SeekFrom::Start(abs))?;
        Ok(self.source.by_ref().take(file.length))
    }

    /// A reader positioned `skip` bytes into `file`'s data in the heap. The
    /// payload's bzip2 stream starts mid-entry, and one seek is one ranged
    /// request where read-and-discard would pull every skipped byte through
    /// the reader. Ported from DenialOfGravity/ios-redfin
    /// (`phone/store/sapd/patch-seek.py`), MIT, (c) 2026 dipa-studio.
    pub fn open_file_at(&mut self, file: &XarFile, skip: u64) -> io::Result<impl Read + '_> {
        let abs = self.heap_start + file.offset + skip;
        self.source.seek(SeekFrom::Start(abs))?;
        Ok(self.source.by_ref().take(file.length.saturating_sub(skip)))
    }
}

/// Parse the TOC XML for `<file><name>…</name><data><offset>…</offset><length>…</length></data>`.
fn parse_toc(xml: &[u8]) -> io::Result<Vec<XarFile>> {
    let mut reader = XmlReader::from_reader(xml);
    reader.config_mut().trim_text(true);
    let mut files = Vec::new();
    let mut in_file = false;
    let mut in_name = false;
    let mut in_offset = false;
    let mut in_length = false;
    let mut name = String::new();
    let mut offset = 0u64;
    let mut length = 0u64;
    let mut buf = Vec::new();
    loop {
        match reader.read_event_into(&mut buf) {
            Ok(Event::Start(e)) => {
                let tag = String::from_utf8_lossy(e.name().as_ref()).into_owned();
                match tag.as_str() {
                    "file" => {
                        in_file = true;
                        name.clear();
                        offset = 0;
                        length = 0;
                    }
                    "name" if in_file => in_name = true,
                    "offset" if in_file => in_offset = true,
                    "length" if in_file => in_length = true,
                    _ => {}
                }
            }
            Ok(Event::Empty(e)) => {
                // <file .../> (a directory or symlink with no data) closes itself.
                if String::from_utf8_lossy(e.name().as_ref()) == "file" && in_file {
                    in_file = false;
                }
            }
            Ok(Event::Text(t)) => {
                let text = t.unescape().unwrap_or_default();
                if in_name {
                    name.push_str(&text);
                } else if in_offset {
                    offset = text
                        .trim()
                        .parse()
                        .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "XAR TOC offset not a number"))?;
                } else if in_length {
                    length = text
                        .trim()
                        .parse()
                        .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "XAR TOC length not a number"))?;
                }
            }
            Ok(Event::End(e)) => {
                let tag = String::from_utf8_lossy(e.name().as_ref()).into_owned();
                match tag.as_str() {
                    "name" => in_name = false,
                    "offset" => in_offset = false,
                    "length" => in_length = false,
                    "file" => {
                        in_file = false;
                        if !name.is_empty() {
                            files.push(XarFile { name: std::mem::take(&mut name), offset, length });
                        }
                    }
                    _ => {}
                }
            }
            Ok(Event::Eof) | Err(_) => break,
            _ => {}
        }
        buf.clear();
    }
    Ok(files)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    fn build_xar(payload: &[u8]) -> Vec<u8> {
        // TOC XML naming the Payload file at heap offset 0, length = payload.len().
        let toc_xml = format!(
            r#"<xar><toc><file><name>Payload</name><type>file</type><data><offset>0</offset><length>{}</length><size>{}</size></data></file></toc></xar>"#,
            payload.len(),
            payload.len()
        );
        let mut toc = Vec::new();
        {
            use flate2::write::ZlibEncoder;
            use flate2::Compression;
            let mut enc = ZlibEncoder::new(&mut toc, Compression::default());
            std::io::Write::write_all(&mut enc, toc_xml.as_bytes()).unwrap();
        }
        let mut out = Vec::new();
        out.extend_from_slice(b"xar!");
        out.extend_from_slice(&28u16.to_be_bytes());
        out.extend_from_slice(&1u16.to_be_bytes());
        out.extend_from_slice(&(toc.len() as u64).to_be_bytes());
        out.extend_from_slice(&(toc_xml.len() as u64).to_be_bytes());
        out.extend_from_slice(&0u32.to_be_bytes()); // no checksum -> none stored
        out.extend_from_slice(&toc);
        out.extend_from_slice(payload);
        out
    }

    #[test]
    fn reads_payload_from_heap() {
        let payload = b"the payload bytes";
        let data = build_xar(payload);
        let mut xar = Xar::open(Cursor::new(data)).unwrap();
        let file = xar.find("Payload").expect("Payload in TOC").clone();
        assert_eq!(file.length as usize, payload.len());
        let mut body = Vec::new();
        xar.open_file(&file).unwrap().read_to_end(&mut body).unwrap();
        assert_eq!(body, payload);
    }

    #[test]
    fn rejects_non_xar() {
        assert!(Xar::open(Cursor::new(b"not a xar".to_vec())).is_err());
    }

    #[test]
    fn opens_file_mid_heap() {
        let payload = b"BZh9-payload-continues-here";
        let data = build_xar(payload);
        let mut xar = Xar::open(Cursor::new(data)).unwrap();
        let file = xar.find("Payload").expect("Payload in TOC").clone();
        // skipping the 4-byte magic reads what follows it, and only that
        let mut body = Vec::new();
        xar.open_file_at(&file, 4).unwrap().read_to_end(&mut body).unwrap();
        assert_eq!(body, &payload[4..]);
        // skipping the whole entry reads nothing
        let mut empty = Vec::new();
        xar.open_file_at(&file, file.length).unwrap().read_to_end(&mut empty).unwrap();
        assert!(empty.is_empty());
    }
}
