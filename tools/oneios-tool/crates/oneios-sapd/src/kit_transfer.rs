//! The phone's edges of `oneios-tool sapd kit-fetch`: the network and the zstd decoder, over what the tool
//! already has. `kit.rs` holds the command and needs a [`KitIo`]; this module is the implementation the phone's
//! `oneios-tool` uses:
//!
//! - the network is `oneios_image::transfer` (ureq, the short try per address, the tries after a drop, byte
//!   ranges): the path `remotezip`, `image fetch` and `serve`'s downloads take. Its `download` writes `OUT.part`
//!   and `OUT.part.state` beside the destination and leaves both to the caller, so [`TransferIo::download`] names
//!   the part and removes what the transfer made: a kit folder holds nothing but the files its `@@KIT file:`
//!   lines name;
//! - the zstd stream is read with `ruzstd`, a pure Rust decoder: the phone has no `zstd` program to shell out to
//!   (the host paths still use the program, `kit::zstd_program`).
//!
//! `oneios-tool` dispatches `sapd kit-fetch` to [`main`].

use std::io::Read;
use std::path::Path;

use anyhow::{anyhow, Context, Result};

use crate::kit::{main_with, KitIo, KitSource};

/// The phone's [`KitIo`].
pub struct TransferIo;

struct TransferSource(oneios_image::transfer::Source);

impl KitSource for TransferSource {
    fn size(&self) -> u64 {
        self.0.size
    }

    fn read(&self, start: u64, end: u64) -> Result<Vec<u8>> {
        self.0.read(start, end).map_err(|e| anyhow!("{e}"))
    }
}

/// Remove the files a transfer makes beside its part; `Err` names the first one that is there and could not be
/// removed (one that is not there is nothing to do).
fn clear(paths: &[String]) -> Result<()> {
    for path in paths {
        match std::fs::remove_file(path) {
            Ok(()) => {}
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
            Err(e) => return Err(anyhow!("{path}: {e}")),
        }
    }
    Ok(())
}

impl KitIo for TransferIo {
    fn open(&self, url: &str) -> Result<Box<dyn KitSource>> {
        let source = oneios_image::transfer::Source::open(url).map_err(|e| anyhow!("{e}"))?;
        Ok(Box::new(TransferSource(source)))
    }

    fn download(&self, url: &str, dest: &Path) -> Result<()> {
        // `transfer::download` writes `OUT.part` and its state file `OUT.part.state` beside it (`Ident::save`,
        // `Part`'s "its state file is this and `.state`""), and leaves both to the caller to name and to clear
        // (its comment: "the caller checks `OUT.part` ... and gives it its name"). The kit folder may hold nothing
        // but the files its `@@KIT file:` lines name, so every file the transfer made goes when this ends: after
        // the rename, and after a failure as well (`OUT.part.state.tmp` is the state file's own temporary,
        // `OUT.part.done` what an older tool wrote).
        let out = dest.to_string_lossy().into_owned();
        let part = format!("{out}.part");
        let placed =
            oneios_image::transfer::download(url, &out, 1, oneios_image::transfer::CHUNK, None, &|_| Ok(()), &|_| {})
                .map_err(|e| anyhow!("{e}"))
                .and_then(|_| std::fs::rename(&part, dest).with_context(|| format!("{part} -> {}", dest.display())));
        let left = [part.clone(), format!("{part}.state"), format!("{part}.state.tmp"), format!("{part}.done")];
        match placed {
            // (a file that stays would make the folder one `sapd-kit` refuses: that is a failure, not a note)
            Ok(()) => clear(&left).with_context(|| format!("clear the download's files beside {}", dest.display())),
            Err(e) => {
                let _ = clear(&left);
                Err(e)
            }
        }
    }

    fn zstd(&self, path: &Path) -> Result<Box<dyn Read>> {
        let file = std::fs::File::open(path).with_context(|| format!("open {}", path.display()))?;
        let decoder = ruzstd::decoding::StreamingDecoder::new(std::io::BufReader::new(file))
            .map_err(|e| anyhow!("{}: not a zstd stream ({e})", path.display()))?;
        Ok(Box::new(decoder))
    }
}

/// `oneios-tool sapd kit-fetch ARGS...`; returns the exit status (0 placed or nothing to do, 1 `@@KIT error:`,
/// 3 a wrong command line).
pub fn main(args: &[String]) -> i32 {
    main_with(&TransferIo, args)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn temp(name: &str) -> std::path::PathBuf {
        let dir = std::env::temp_dir().join(format!("oneios-kit-transfer-{}-{name}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    /// The kit's archive as the release lane packs it (`zstd -19`) is read without a `zstd` program: this is the
    /// phone's path, and the phone is not known to have one.
    #[test]
    fn a_kit_archive_packed_at_level_19_is_read_without_the_program() {
        let dir = temp("zstd");
        let plain = dir.join("kit.tar");
        let packed = dir.join("kit.tar.zst");
        let body: Vec<u8> = (0..300_000u32).map(|i| (i % 251) as u8).collect();
        std::fs::write(&plain, &body).unwrap();
        let status =
            std::process::Command::new("zstd").args(["-q", "-19", "-f", "-o"]).arg(&packed).arg(&plain).status();
        match status {
            Ok(s) if s.success() => {
                let mut got = Vec::new();
                TransferIo.zstd(&packed).unwrap().read_to_end(&mut got).unwrap();
                assert_eq!(got, body);
            }
            _ => eprintln!("skipped: no zstd program to pack with"),
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_file_that_is_not_a_zstd_stream_is_refused_by_name() {
        let dir = temp("plain");
        let path = dir.join("kit.tar.zst");
        std::fs::write(&path, b"this is not a zstd frame").unwrap();
        let err = TransferIo.zstd(&path).err().expect("a plain file is not a zstd stream");
        assert!(err.to_string().contains("kit.tar.zst"), "{err}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    /// The names in a folder, sorted.
    fn names(dir: &Path) -> Vec<String> {
        let mut names: Vec<String> =
            std::fs::read_dir(dir).unwrap().map(|e| e.unwrap().file_name().to_string_lossy().into_owned()).collect();
        names.sort();
        names
    }

    /// The real transfer path, from a local file (no network: `transfer` reads a spec that is not an http URL as a
    /// file). `transfer::download` writes `OUT.part` and `OUT.part.state` beside the destination and leaves both to
    /// its caller; the kit folder may hold nothing but the files its `@@KIT file:` lines name, which is what the
    /// app's root verb `sapd-kit` checks.
    #[test]
    fn a_download_leaves_only_the_file_it_was_asked_for() {
        let dir = temp("download");
        let source = dir.join("sapd-kit-1.2.3.tar.zst");
        let body: Vec<u8> = (0..300_000u32).map(|i| (i % 251) as u8).collect();
        std::fs::write(&source, &body).unwrap();
        let kit = dir.join("kit");
        std::fs::create_dir_all(&kit).unwrap();
        let dest = kit.join(".sapd-kit-1.2.3.tar.zst");
        TransferIo.download(&source.to_string_lossy(), &dest).unwrap();
        assert_eq!(std::fs::read(&dest).unwrap(), body, "the part's bytes, under the name asked for");
        assert_eq!(names(&kit), [".sapd-kit-1.2.3.tar.zst"], "no part and no state file stays in the kit folder");
        let _ = std::fs::remove_dir_all(&dir);
    }

    /// The same real transfer, one that cannot be placed (a directory is where the destination goes, so the rename
    /// fails after the transfer wrote its part and state file): nothing of the transfer stays either.
    #[test]
    fn a_download_that_cannot_be_placed_leaves_nothing_of_the_transfer() {
        let dir = temp("unplaced");
        let source = dir.join("sapd-kit-1.2.3.tar.zst");
        std::fs::write(&source, vec![7u8; 100_000]).unwrap();
        let kit = dir.join("kit");
        let dest = kit.join(".sapd-kit-1.2.3.tar.zst");
        std::fs::create_dir_all(&dest).unwrap();
        let err =
            TransferIo.download(&source.to_string_lossy(), &dest).err().expect("the rename into a directory fails");
        assert!(err.to_string().contains(".part"), "{err:#}");
        assert_eq!(names(&kit), [".sapd-kit-1.2.3.tar.zst"], "no part and no state file stays in the kit folder");
        let _ = std::fs::remove_dir_all(&dir);
    }

    /// Every file a transfer makes beside its part goes, and one that is not there is nothing to do.
    #[test]
    fn every_file_the_transfer_makes_beside_its_part_is_removed() {
        let dir = temp("clear");
        let part = dir.join("x.tar.zst.part");
        let left = [
            part.to_string_lossy().into_owned(),
            format!("{}.state", part.display()),
            format!("{}.state.tmp", part.display()),
            format!("{}.done", part.display()),
        ];
        for path in &left {
            std::fs::write(path, b"left behind").unwrap();
        }
        clear(&left).unwrap();
        assert!(names(&dir).is_empty(), "{:?}", names(&dir));
        // and again, with nothing there
        clear(&left).unwrap();
        // a file that cannot be removed is named (a kit folder with it would be refused by `sapd-kit`)
        std::fs::create_dir_all(&left[0]).unwrap();
        let err = clear(&left).err().expect("a directory is not removed as a file");
        assert!(err.to_string().contains("x.tar.zst.part"), "{err:#}");
        let _ = std::fs::remove_dir_all(&dir);
    }
}
