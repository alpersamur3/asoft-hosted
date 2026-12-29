//! sapd: the App Store's action signature, made on the phone.
//!
//! The phone binary: listens on `127.0.0.1:8099` and signs the AMS Mescal
//! requests the store daemons send, so the storefront/catalog/Today/Weather
//! chain can carry a real `X-Apple-ActionSignature` (docs/sapd.md).
//!
//! Subcommands:
//!   sapd serve             the HTTP service (default)
//!   sapd assets fetch DIR  download + verify the four pinned Apple files into
//!                          DIR/Library/Caches/ipatool/sap (the build-time
//!                          fetch; also the phone's fallback when its cache is
//!                          missing)
//!   sapd --help
//!
//! Build: oneios-tool build guest sapd (host and aarch64-apple-ios). No Python,
//! no Apple code in the tree: the four files and Unicorn live in git-ignored out/.

use std::path::{Path, PathBuf};

use sapd::service::Service;
use sapd::signer::Config;

const USAGE: &str = "usage: sapd [serve] | sapd assets fetch DIR | sapd --help";

/// The sapd-home override the reference uses on the phone: `$SAPD_HOME`, or the
/// binary's sibling `sapd-home` when it holds the asset cache. On the phone the
/// boot job forces HOME=/var/mobile, so sapd sets its own HOME to find the
/// shipped cache (read-only). On the host the same override lets a build fetch
/// into the build directory.
fn home_override() -> Option<PathBuf> {
    if let Some(h) = std::env::var_os("SAPD_HOME") {
        if !h.is_empty() {
            return Some(PathBuf::from(h));
        }
    }
    if let Ok(exe) = std::env::current_exe() {
        let home = exe.parent()?.join("sapd-home");
        if home.join("Library/Caches/ipatool/sap").is_dir() {
            return Some(home);
        }
    }
    None
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match args.first().map(String::as_str) {
        None | Some("serve") => serve(),
        Some("assets") if args.get(1).map(String::as_str) == Some("fetch") => {
            let Some(dir) = args.get(2) else {
                eprintln!("{USAGE}");
                std::process::exit(2);
            };
            assets_fetch(Path::new(dir));
        }
        Some("--help" | "-h") => {
            println!("{USAGE}");
        }
        Some(other) => {
            eprintln!("sapd: unknown command {other}\n{USAGE}");
            std::process::exit(2);
        }
    }
}

fn serve() {
    let home = home_override();
    let service = Service::new(Config::oneios(), home);
    if let Err(e) = service.serve() {
        eprintln!("sapd: {e:#}");
        std::process::exit(1);
    }
}

fn assets_fetch(dir: &Path) {
    eprintln!("sapd: verifying Apple SAP assets in {}", dir.display());
    // Reuse a complete, digest-verified cache. `load` downloads only when the
    // cache is absent or invalid, and writes a newly downloaded bundle back.
    match sapd::assets::load(Some(dir)) {
        Ok(_) => {
            let cache = sapd::assets::cache_directory(Some(dir));
            eprintln!("sapd: four Apple SAP assets verified and cached in {}", cache.display());
            let moved = sapd::httpc::RANGED_BYTES.load(std::sync::atomic::Ordering::Relaxed);
            eprintln!("sapd: {moved} bytes transferred from Apple's update package (0: the cache was complete)");
        }
        Err(e) => {
            eprintln!("sapd: fetch failed: {e:#}");
            std::process::exit(1);
        }
    }
}
