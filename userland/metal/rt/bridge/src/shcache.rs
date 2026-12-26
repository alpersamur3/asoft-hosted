// SPDX-License-Identifier: MIT
//! The persistent shader and pipeline cache of a process: where rt's cache directory is, how it is keyed, bounded and
//! switched off, and what a verifier reads of it (userland/metal/rt/README.md, "Persistent cache (asoft-shcache)").
//!
//! rt (metal2vulkan-runtime, `cache.rs`) already keeps two layers in its `pipeline_cache_dir`: the translator's lowerings
//! (AIR to SPIR-V, one file per function and a record per render content, in two generations under `g<N>/`) and the
//! `VkPipelineCache` blob (`pipelines-<header hex>`, written as a temporary file renamed over its name, checksummed, so a
//! write cut short is a miss). Both are keyed inside rt by the translator's semantics version, the device profile's
//! fingerprint and the driver's whole pipeline-cache header. What this module adds is the policy around that directory:
//!
//! * a build key: the directory rt gets is `<cache>/b<runtime id>`, the runtime id being the hash of metal2vulkan's pin and
//!   of every patch of `userland/metal/rt/patches`, so a runtime whose translator was patched without a semantics-version
//!   bump never reads the lowerings of another (the add-on of one build and its successor do not share a store; the newest
//!   [`BUILDS_KEPT`] directories stay, older ones go at the next open);
//! * the files rt of an earlier layout left flat in `<cache>` (no key) are removed once;
//! * a size cap, `asoft-shcache-cap=<MiB>` (default 256): half of it bounds the lowerings (rt's `pipeline_cache_cap`), half
//!   the pipeline blobs, which an open trims oldest first;
//! * a probe write: a directory the process may not write is not used, and the reason is kept for the verifier's one line;
//! * where the directory lives: one the clean-up of a boot empties (a temporary directory: `tmp`, `T`) holds a cache for one
//!   boot only, so a process the plug-in gave one (a system daemon such as iconservicesagent has no home and its user cache
//!   directory is not its to write) takes its home's `Library/Caches`, or the `Library/Caches` of a system group container
//!   it may write, instead, and the verifier's `SC dir` row says which place it got ([`Place`], [`Places`]);
//! * the switch `asoft-shcache=0` (environment `ASOFT_SHCACHE=0`): no directory at all, so nothing is read or written;
//! * the verifier's rows ([`rows`]): what was loaded at open, hits and misses of the lowerings, pipelines made and their
//!   time, bytes saved.
//!
//! Nothing here touches the guest's own files outside the cache directory it is given. Every failure is a miss.

use std::fs;
use std::io;
use std::path::{Component, Path, PathBuf};
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering::Relaxed};
use std::time::SystemTime;

/// The environment variable of the switch; the plug-in sets it from the boot argument `asoft-shcache=0|1`.
pub const ENV_SWITCH: &str = "ASOFT_SHCACHE";
/// The environment variable of the cap in MiB; the plug-in sets it from `asoft-shcache-cap=N`.
pub const ENV_CAP: &str = "ASOFT_SHCACHE_CAP_MIB";
pub const DEFAULT_CAP_MIB: u64 = 256;
pub const MIN_CAP_MIB: u64 = 16;
pub const MAX_CAP_MIB: u64 = 4096;
/// Build directories kept under a cache directory, the process's own among them.
pub const BUILDS_KEPT: usize = 2;
/// Characters of the runtime id in a build directory's name (`b` and this many hex digits).
pub const KEY_LEN: usize = 16;
/// The stat calls one scan makes at most: a directory past it is counted as far as it was read.
pub const SCAN_LIMIT: u64 = 200_000;
/// What a row holds at most (the kernel's text row is 63 characters).
pub const ROW_LEN: usize = 63;
/// Marks a cache directory whose flat files of the earlier layout were removed.
const LEGACY_MARK: &str = ".asoft-shcache";
const BLOB_PREFIX: &str = "pipelines-";

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Settings {
    pub enabled: bool,
    pub cap_bytes: u64,
}

impl Settings {
    /// `switch` is the value of `ASOFT_SHCACHE`, `cap_mib` of `ASOFT_SHCACHE_CAP_MIB`. Anything but an explicit "off" leaves
    /// the cache on; a cap that is not a number is the default, one out of range is clamped.
    pub fn parse(switch: Option<&str>, cap_mib: Option<&str>) -> Settings {
        let off = switch.is_some_and(|s| matches!(s.trim().to_ascii_lowercase().as_str(), "0" | "off" | "false" | "no"));
        let mib = cap_mib
            .and_then(|s| s.trim().parse::<u64>().ok())
            .map_or(DEFAULT_CAP_MIB, |n| n.clamp(MIN_CAP_MIB, MAX_CAP_MIB));
        Settings { enabled: !off, cap_bytes: mib << 20 }
    }

    pub fn from_env() -> Settings {
        Settings::parse(std::env::var(ENV_SWITCH).ok().as_deref(), std::env::var(ENV_CAP).ok().as_deref())
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub enum Status {
    /// The switch is off: no directory, nothing read or written.
    Off = 0,
    On = 1,
    /// The directory could not be written (a sandbox, a full disk): memory only, silently.
    Denied = 2,
    /// The process was given no directory.
    NoDir = 3,
}

/// What opening the cache directory found and did.
#[derive(Clone, Debug)]
pub struct Opened {
    pub status: Status,
    /// The directory rt gets (`None`: rt keeps no files).
    pub dir: Option<PathBuf>,
    /// rt's `pipeline_cache_cap`.
    pub lowering_cap: Option<u64>,
    pub cap_bytes: u64,
    /// The build key (the first [`KEY_LEN`] hex digits of the runtime id).
    pub key: String,
    /// Why the directory was denied.
    pub detail: String,
    pub blob_files: u64,
    pub blob_bytes: u64,
    pub builds_pruned: u32,
    pub blobs_trimmed: u32,
    pub legacy_freed: u64,
    /// Where the cache directory is, against what the plug-in gave.
    pub place: Place,
    /// The directory's name as the `SC dir` row shows it.
    pub shown: String,
    /// The lowering and record files the directory held when it was opened, listed before the device was made (so what the
    /// process itself writes after it is not counted as loaded); `None` where there is no directory.
    pub listing: Option<Listing>,
    /// What the places tried before the chosen one refused with, as the `SC dir` row shows it (`g13`: the group container, errno
    /// 13; `g-`: no group container to try); empty where the first place served.
    pub failed: String,
}

impl Opened {
    fn empty(status: Status, cap_bytes: u64, key: String) -> Opened {
        Opened {
            status,
            dir: None,
            lowering_cap: None,
            cap_bytes,
            key,
            detail: String::new(),
            blob_files: 0,
            blob_bytes: 0,
            builds_pruned: 0,
            blobs_trimmed: 0,
            legacy_freed: 0,
            place: Place::Kept,
            shown: String::new(),
            listing: None,
            failed: String::new(),
        }
    }
}

/// Where a process's cache directory is.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Place {
    /// The directory the plug-in gave, which no boot clean-up is known to empty.
    Kept,
    /// The plug-in gave a temporary directory (one named `tmp` or `T`, or under one) that a boot empties, and no better place
    /// could be written: the cache lives for one boot.
    Temporary,
    /// The home's `Library/Caches/com.asoft.m2v/<process>`.
    Home,
    /// `Library/Caches/com.asoft.m2v/<process>` of a system group container the process may write.
    Group,
}

impl Place {
    fn word(self) -> &'static str {
        match self {
            Place::Kept => "kept",
            Place::Temporary => "temp",
            Place::Home => "home",
            Place::Group => "group",
        }
    }
}

/// Where a process may keep its cache besides the directory the plug-in gave it. `from_process` is what a guest process has;
/// the tests give their own.
#[derive(Clone, Debug)]
pub struct Places {
    /// The home directory, if it is a real one (not `/var/empty`, not temporary).
    pub home: Option<PathBuf>,
    /// The folder of the system group containers (`/private/var/containers/Shared/SystemGroup`).
    pub groups: Option<PathBuf>,
    /// The process's name, as a directory name.
    pub name: String,
    /// The effective user, whose own group caches come first.
    pub euid: u32,
}

/// The folder of the system group containers on iOS.
pub const SYSTEM_GROUPS: &str = "/private/var/containers/Shared/SystemGroup";
/// The directory the alternatives keep the cache in, under a `Library/Caches`.
pub const OWN_FOLDER: &str = "com.asoft.m2v";

impl Places {
    /// No alternatives: the given directory or none.
    pub fn none() -> Places {
        Places { home: None, groups: None, name: "client".into(), euid: 0 }
    }

    pub fn from_process() -> Places {
        let home = std::env::var_os("HOME").map(PathBuf::from).filter(|h| usable_home(h));
        let name = std::env::current_exe()
            .ok()
            .and_then(|p| p.file_name().map(|n| n.to_string_lossy().into_owned()))
            .map(|n| folder_name(&n))
            .unwrap_or_else(|| "client".into());
        // SAFETY: geteuid has no arguments and cannot fail.
        let euid = unsafe { libc::geteuid() };
        Places { home, groups: Some(PathBuf::from(SYSTEM_GROUPS)), name, euid }
    }
}

/// A process name as a folder name: letters, digits and `._-`, the rest an underscore.
fn folder_name(name: &str) -> String {
    let clean: String =
        name.chars().map(|c| if c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '-') { c } else { '_' }).take(64).collect();
    if clean.is_empty() || clean == "." || clean == ".." {
        "client".into()
    } else {
        clean
    }
}

/// A home that is a real place to keep files: absolute, and not the empty directory system users have.
fn usable_home(home: &Path) -> bool {
    home.is_absolute() && !home.starts_with("/var/empty") && !home.starts_with("/private/var/empty")
}

/// Whether `path` (a cache directory, its own last name excluded) is in a temporary directory: one of its parents is named
/// `tmp` (`/tmp`, `/var/tmp`, `/var/mobile/tmp`, a container's `tmp`), `T` (`/var/folders/xx/yyyy/T`, the user temporary
/// directory) or `TemporaryItems`. The boot's directory clean-up (launchd's `dirs_cleaner`) empties these, which a Data
/// store that stays does not help.
pub fn is_temporary(path: &Path) -> bool {
    let names: Vec<&str> = path
        .components()
        .filter_map(|c| match c {
            Component::Normal(n) => n.to_str(),
            _ => None,
        })
        .collect();
    let parents = &names[..names.len().saturating_sub(1)];
    parents.iter().any(|n| matches!(*n, "tmp" | "T" | "TemporaryItems"))
}

/// The places to try after the given directory, best first: the home's, then each system group container's `Library/Caches`
/// (those its caches folder is owned by the effective user first, then the rest, each in name order). Each is
/// `<Library/Caches>/com.asoft.m2v/<process>`, with the text the `SC dir` row shows.
fn alternatives(places: &Places) -> Vec<(Place, PathBuf, String)> {
    let mut found = Vec::new();
    if let Some(home) = places.home.as_ref().filter(|h| usable_home(h)) {
        let caches = home.join("Library").join("Caches");
        if caches.is_dir() {
            found.push((Place::Home, caches.join(OWN_FOLDER).join(&places.name), format!("~/{}", places.name)));
        }
    }
    if let Some(root) = &places.groups {
        // The groups a daemon's sandbox lets it into by name, tried without listing the folder of all groups, which the
        // sandbox does not let it read (iconservicesagent's did not: the listing below found nothing and its cache stayed in
        // `/private/var/tmp`, 2026-12-13). The names are those the kernel patches know the daemons by.
        for group in known_groups(&places.name) {
            // a group that is not there is no place; one the process may not even look at (any other error) is tried
            if matches!(fs::metadata(root.join(group)), Err(why) if why.kind() == io::ErrorKind::NotFound) {
                continue;
            }
            let caches = root.join(group).join("Library").join("Caches");
            found.push((
                Place::Group,
                caches.join(OWN_FOLDER).join(&places.name),
                format!("{}/{}", group.trim_start_matches("systemgroup."), places.name),
            ));
        }
        let mut owned = Vec::new();
        let mut others = Vec::new();
        if let Ok(entries) = fs::read_dir(root) {
            for entry in entries.flatten() {
                let name = entry.file_name();
                let Some(name) = name.to_str() else { continue };
                if !name.starts_with("systemgroup.") {
                    continue;
                }
                let caches = entry.path().join("Library").join("Caches");
                let Ok(meta) = fs::metadata(&caches) else { continue };
                if !meta.is_dir() {
                    continue;
                }
                let item = (
                    Place::Group,
                    caches.join(OWN_FOLDER).join(&places.name),
                    format!("{}/{}", name.trim_start_matches("systemgroup."), places.name),
                );
                if std::os::unix::fs::MetadataExt::uid(&meta) == places.euid {
                    owned.push(item);
                } else {
                    others.push(item);
                }
            }
        }
        owned.sort_by(|a, b| a.1.cmp(&b.1));
        others.sort_by(|a, b| a.1.cmp(&b.1));
        found.extend(owned);
        found.extend(others);
    }
    // a group found by name and by the listing is tried once
    let mut seen: Vec<PathBuf> = Vec::new();
    found.retain(|(_, path, _)| {
        let fresh = !seen.contains(path);
        if fresh {
            seen.push(path.clone());
        }
        fresh
    });
    found
}

/// The system group containers a process is known to be allowed into, by the process's name (as [`folder_name`] gives it).
/// iconservicesagent keeps its drawn icons in `systemgroup.com.apple.lsd.iconscache` (kernel patch 0036: that container's
/// `Library/Caches/com.apple.IconsCache/<UUID>` is `_iconservices`' own, uid 276).
fn known_groups(process: &str) -> &'static [&'static str] {
    match process {
        "iconservicesagent" => &["systemgroup.com.apple.lsd.iconscache"],
        _ => &[],
    }
}

/// How a directory is named in the `SC dir` row: what follows `Library/Caches/`, else the last three names.
fn shown_name(path: &Path) -> String {
    let text = path.to_string_lossy();
    if let Some(at) = text.find("/Library/Caches/") {
        return text[at + "/Library/Caches/".len()..].trim_end_matches('/').to_string();
    }
    let names: Vec<&str> = path
        .components()
        .filter_map(|c| match c {
            Component::Normal(n) => n.to_str(),
            _ => None,
        })
        .collect();
    names[names.len().saturating_sub(3)..].join("/")
}

/// The lowering and record files of a cache directory as they were when it was opened.
#[derive(Clone, Debug, Default)]
pub struct Listing {
    /// `(path, is a render record)`.
    pub files: Vec<(PathBuf, bool)>,
    /// The listing stopped at [`SCAN_LIMIT`] names.
    pub truncated: bool,
}

/// Lists the file names under `g*/translations` and `g*/renders` of `dir`, without a stat call per file (the directory
/// entries carry their type), at most `limit` names.
pub fn list(dir: &Path, limit: u64) -> Listing {
    let mut listing = Listing::default();
    let Ok(generations) = fs::read_dir(dir) else {
        return listing;
    };
    for generation in generations.flatten() {
        let name = generation.file_name();
        let Some(name) = name.to_str() else { continue };
        if !name.strip_prefix('g').is_some_and(|n| !n.is_empty() && n.bytes().all(|b| b.is_ascii_digit())) {
            continue;
        }
        for (sub, records) in [("translations", false), ("renders", true)] {
            let Ok(files) = fs::read_dir(generation.path().join(sub)) else { continue };
            for file in files.flatten() {
                if listing.files.len() as u64 >= limit {
                    listing.truncated = true;
                    return listing;
                }
                if file.file_type().is_ok_and(|t| t.is_file()) {
                    listing.files.push((file.path(), records));
                }
            }
        }
    }
    listing
}

/// The most bytes of the directory the warm-up reads.
const WARM_BUDGET: u64 = 64 << 20;
/// The threads of the warm-up.
const WARM_THREADS: usize = 3;

/// Reads the files of `listing` (the render records first, then the lowerings) from a few threads of their own, as the open
/// returns, so that the pipeline states the process makes next find them in the guest's page cache: with the caches warm, a
/// render server's pipeline state took 50 ms in the S25 runs of 2026-12-13 (73 states in 3709 ms, 146 lowerings loaded, nothing
/// translated), and a read of a file there waits for the host's disk. Several threads put several requests in flight, and the
/// open's other work (the driver, rt's device, the libraries) goes on beside them. Reads at most [`WARM_BUDGET`] bytes and keeps
/// nothing; `ASOFT_WARM=0` turns it off. The figures are the `warm` part of boot row 4.
pub fn warm_in_background(listing: &Listing) {
    use std::io::Read;
    use std::sync::atomic::{AtomicU64, AtomicUsize};
    use std::sync::Arc;
    if listing.files.is_empty() || crate::abi::shader::warm_off() {
        return;
    }
    let mut files: Vec<PathBuf> = listing.files.iter().filter(|f| f.1).map(|f| f.0.clone()).collect();
    files.extend(listing.files.iter().filter(|f| !f.1).map(|f| f.0.clone()));
    let files = Arc::new(files);
    let next = Arc::new(AtomicUsize::new(0));
    let total = Arc::new(AtomicU64::new(0));
    let running = Arc::new(AtomicUsize::new(WARM_THREADS));
    let began = std::time::Instant::now();
    for _ in 0..WARM_THREADS {
        let spare = running.clone();
        let (files, next, total, running) = (files.clone(), next.clone(), total.clone(), running.clone());
        let started = std::thread::Builder::new().name("m2v-shcache-warm".into()).spawn(move || {
            let (mut read_files, mut read_bytes) = (0u64, 0u64);
            let mut buffer = vec![0u8; 64 << 10];
            while total.load(Relaxed) < WARM_BUDGET {
                let at = next.fetch_add(1, Relaxed);
                let Some(path) = files.get(at) else { break };
                let Ok(mut file) = fs::File::open(path) else { continue };
                let mut size = 0u64;
                while let Ok(n) = file.read(&mut buffer) {
                    if n == 0 {
                        break;
                    }
                    size += n as u64;
                }
                total.fetch_add(size, Relaxed);
                read_files += 1;
                read_bytes += size;
            }
            crate::boottime::warmed(read_files, read_bytes);
            if running.fetch_sub(1, Relaxed) == 1 {
                crate::boottime::warm_ended(u64::try_from(began.elapsed().as_micros()).unwrap_or(1).max(1));
            }
        });
        if started.is_err() && spare.fetch_sub(1, Relaxed) == 1 {
            crate::boottime::warm_ended(1);
        }
    }
}

/// What the files of `listing` weigh (the stat calls run here, off the launch path).
pub fn scan_listing(listing: &Listing) -> Scan {
    let mut found = Scan { truncated: listing.truncated, ..Scan::default() };
    for (path, records) in &listing.files {
        let Ok(meta) = fs::metadata(path) else { continue };
        if !meta.is_file() {
            continue;
        }
        found.bytes += meta.len();
        if *records {
            found.records += 1;
        } else {
            found.lowerings += 1;
        }
    }
    found
}

/// The hex digits of `id`, [`KEY_LEN`] of them (padded with zeros).
pub fn build_key(id: &str) -> String {
    let mut key: String = id.chars().filter(char::is_ascii_hexdigit).map(|c| c.to_ascii_lowercase()).take(KEY_LEN).collect();
    while key.len() < KEY_LEN {
        key.push('0');
    }
    key
}

fn build_dir_name(key: &str) -> String {
    format!("b{key}")
}

fn is_build_dir_name(name: &str) -> bool {
    name.len() == 1 + KEY_LEN && name.starts_with('b') && name[1..].bytes().all(|b| b.is_ascii_hexdigit())
}

/// Opens `base` for a process whose runtime id is `id`, with this process's places for it to keep the cache in.
pub fn open(base: Option<&Path>, id: &str, settings: &Settings) -> Opened {
    open_in(base, id, settings, &Places::from_process())
}

/// [`open`] with the places to try given. The order: `base` first unless it is temporary, then the home's `Library/Caches`,
/// then the system group containers', then a temporary `base` as the last resort (a cache for one boot is more than none).
/// The first the probe may write is the cache's.
pub fn open_in(base: Option<&Path>, id: &str, settings: &Settings, places: &Places) -> Opened {
    let key = build_key(id);
    if !settings.enabled {
        return Opened::empty(Status::Off, settings.cap_bytes, key);
    }
    let Some(given) = base else {
        return Opened::empty(Status::NoDir, settings.cap_bytes, key);
    };
    let temporary = is_temporary(given);
    let mut order: Vec<(Place, PathBuf, String)> = Vec::new();
    if !temporary {
        order.push((Place::Kept, given.to_path_buf(), shown_name(given)));
    }
    order.extend(alternatives(places));
    if temporary {
        order.push((Place::Temporary, given.to_path_buf(), shown_name(given)));
    }
    let name = build_dir_name(&key);
    let mut first: Option<(io::Error, Place, String)> = None;
    let mut chosen = None;
    // What each place refused with, for the `SC dir` row of a process that ends up in a temporary directory: the place's letter
    // and the errno (`g13`: the group container said EACCES).
    let mut failed = String::new();
    if places.groups.is_some() && !order.iter().any(|o| o.0 == Place::Group) {
        // no group container to try at all (`g-`): the folder of the groups could not be listed and the process knows none
        failed.push_str("g-");
    }
    for (place, path, shown) in order {
        let dir = path.join(&name);
        match probe(&dir) {
            Ok(()) => {
                chosen = Some((place, path, shown, dir));
                break;
            }
            Err(why) => {
                if failed.len() < 12 {
                    let letter = match place {
                        Place::Home => 'h',
                        Place::Group => 'g',
                        _ => 'k',
                    };
                    let code = why.raw_os_error().map_or_else(|| "?".to_string(), |c| c.to_string());
                    if !failed.is_empty() {
                        failed.push(' ');
                    }
                    failed.push_str(&format!("{letter}{code}"));
                }
                first.get_or_insert((why, place, shown));
            }
        }
    }
    let Some((place, base, shown, dir)) = chosen else {
        let (why, place, shown) = first.expect("an order of at least one place");
        let mut opened = Opened::empty(Status::Denied, settings.cap_bytes, key);
        opened.detail = match why.raw_os_error() {
            Some(code) => format!("errno {code}"),
            None => format!("{:?}", why.kind()),
        };
        opened.place = place;
        opened.shown = shown;
        return opened;
    };
    let mut opened = Opened::empty(Status::On, settings.cap_bytes, key);
    opened.place = place;
    opened.shown = shown;
    opened.builds_pruned = prune_builds(&base, &dir);
    opened.legacy_freed = remove_flat_files(&base);
    let (files, bytes, trimmed) = trim_blobs(&dir, settings.cap_bytes / 2);
    opened.blob_files = files;
    opened.blob_bytes = bytes;
    opened.blobs_trimmed = trimmed;
    opened.lowering_cap = Some(settings.cap_bytes / 2);
    let listing = list(&dir, SCAN_LIMIT);
    warm_in_background(&listing);
    opened.listing = Some(listing);
    opened.dir = Some(dir);
    opened.failed = failed;
    opened
}

/// Makes `dir` and writes and removes a file in it: the directory is the store's only if the process may do that. The
/// write also makes the directory the newest of its parent's builds.
fn probe(dir: &Path) -> io::Result<()> {
    fs::create_dir_all(dir)?;
    let file = dir.join(format!(".probe-{}", std::process::id()));
    fs::write(&file, b"1")?;
    fs::remove_file(&file)
}

/// Removes the build directories of `base` but the newest [`BUILDS_KEPT`], `own` among those kept. Returns how many went.
fn prune_builds(base: &Path, own: &Path) -> u32 {
    let Ok(entries) = fs::read_dir(base) else {
        return 0;
    };
    let mut others: Vec<(SystemTime, PathBuf)> = Vec::new();
    for entry in entries.flatten() {
        let name = entry.file_name();
        let Some(name) = name.to_str() else { continue };
        if !is_build_dir_name(name) || entry.path() == own {
            continue;
        }
        let Ok(meta) = entry.metadata() else { continue };
        if !meta.is_dir() {
            continue;
        }
        others.push((meta.modified().unwrap_or(SystemTime::UNIX_EPOCH), entry.path()));
    }
    others.sort_unstable_by(|a, b| b.0.cmp(&a.0).then_with(|| a.1.cmp(&b.1)));
    let mut gone = 0;
    for (_, path) in others.into_iter().skip(BUILDS_KEPT - 1) {
        if fs::remove_dir_all(&path).is_ok() {
            gone += 1;
        }
    }
    gone
}

fn is_hex64(text: &str) -> bool {
    text.len() == 64 && text.bytes().all(|b| b.is_ascii_hexdigit())
}

/// A blob's name: `pipelines-` and 64 hex digits, nothing after.
fn is_blob_name(name: &str) -> bool {
    name.strip_prefix(BLOB_PREFIX).is_some_and(is_hex64)
}

/// A name of the layout rt kept flat in the cache directory before the build key: a blob or its temporary file, a
/// generation directory holding lowerings, and the state file (24 or 40 bytes).
fn is_flat_name(base: &Path, name: &str, meta: &fs::Metadata) -> bool {
    if let Some(rest) = name.strip_prefix(BLOB_PREFIX) {
        let (digits, temp) = rest.split_once('.').map_or((rest, None), |(d, t)| (d, Some(t)));
        return meta.is_file() && is_hex64(digits) && temp.is_none_or(|t| t.ends_with(".tmp"));
    }
    if name == "state" {
        return meta.is_file() && matches!(meta.len(), 24 | 40);
    }
    if let Some(number) = name.strip_prefix('g') {
        return meta.is_dir()
            && !number.is_empty()
            && number.bytes().all(|b| b.is_ascii_digit())
            && ["translations", "renders", "pipelines"].iter().any(|sub| base.join(name).join(sub).is_dir());
    }
    false
}

/// Removes the flat files of the earlier layout from `base`, once (a marker records it). Returns the bytes freed.
fn remove_flat_files(base: &Path) -> u64 {
    let mark = base.join(LEGACY_MARK);
    if mark.exists() {
        return 0;
    }
    let mut freed = 0;
    if let Ok(entries) = fs::read_dir(base) {
        for entry in entries.flatten() {
            let name = entry.file_name();
            let Some(name) = name.to_str() else { continue };
            let Ok(meta) = fs::symlink_metadata(entry.path()) else { continue };
            if !is_flat_name(base, name, &meta) {
                continue;
            }
            let size = if meta.is_dir() { tree_bytes(&entry.path(), SCAN_LIMIT) } else { meta.len() };
            let gone = if meta.is_dir() { fs::remove_dir_all(entry.path()) } else { fs::remove_file(entry.path()) };
            if gone.is_ok() {
                freed += size;
            }
        }
    }
    let _ = fs::write(&mark, b"1\n");
    freed
}

/// The bytes of the files under `dir`, at most `limit` stat calls.
fn tree_bytes(dir: &Path, limit: u64) -> u64 {
    let mut bytes = 0;
    let mut calls = 0;
    let mut stack = vec![dir.to_path_buf()];
    while let Some(path) = stack.pop() {
        let Ok(entries) = fs::read_dir(&path) else { continue };
        for entry in entries.flatten() {
            if calls >= limit {
                return bytes;
            }
            calls += 1;
            let Ok(meta) = entry.metadata() else { continue };
            if meta.is_dir() {
                stack.push(entry.path());
            } else {
                bytes += meta.len();
            }
        }
    }
    bytes
}

/// Trims the pipeline blobs of `dir` to `budget` bytes, oldest first. Returns the blobs left, their bytes and how many went.
fn trim_blobs(dir: &Path, budget: u64) -> (u64, u64, u32) {
    let Ok(entries) = fs::read_dir(dir) else {
        return (0, 0, 0);
    };
    let mut blobs: Vec<(SystemTime, u64, PathBuf)> = Vec::new();
    for entry in entries.flatten() {
        let name = entry.file_name();
        if !name.to_str().is_some_and(is_blob_name) {
            continue;
        }
        let Ok(meta) = entry.metadata() else { continue };
        if meta.is_file() {
            blobs.push((meta.modified().unwrap_or(SystemTime::UNIX_EPOCH), meta.len(), entry.path()));
        }
    }
    blobs.sort_unstable_by(|a, b| a.0.cmp(&b.0).then_with(|| a.2.cmp(&b.2)));
    let mut total: u64 = blobs.iter().map(|b| b.1).sum();
    let mut trimmed = 0;
    let mut left = blobs.len() as u64;
    for (_, len, path) in &blobs {
        if total <= budget {
            break;
        }
        if fs::remove_file(path).is_ok() {
            total -= len;
            left -= 1;
            trimmed += 1;
        }
    }
    (left, total, trimmed)
}

/// What a walk of the lowerings found.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Scan {
    /// Lowering files (kernels, vertex and fragment functions, markers).
    pub lowerings: u64,
    /// Render content records.
    pub records: u64,
    /// Bytes of both.
    pub bytes: u64,
    /// The walk stopped at [`SCAN_LIMIT`].
    pub truncated: bool,
}

/// Walks `g*/translations` and `g*/renders` of `dir`.
pub fn scan(dir: &Path, limit: u64) -> Scan {
    let mut found = Scan::default();
    let mut calls = 0;
    let Ok(generations) = fs::read_dir(dir) else {
        return found;
    };
    for generation in generations.flatten() {
        let name = generation.file_name();
        let Some(name) = name.to_str() else { continue };
        if !name.strip_prefix('g').is_some_and(|n| !n.is_empty() && n.bytes().all(|b| b.is_ascii_digit())) {
            continue;
        }
        for (sub, records) in [("translations", false), ("renders", true)] {
            let Ok(files) = fs::read_dir(generation.path().join(sub)) else { continue };
            for file in files.flatten() {
                if calls >= limit {
                    found.truncated = true;
                    return found;
                }
                calls += 1;
                let Ok(meta) = file.metadata() else { continue };
                if !meta.is_file() {
                    continue;
                }
                found.bytes += meta.len();
                if records {
                    found.records += 1;
                } else {
                    found.lowerings += 1;
                }
            }
        }
    }
    found
}

/// The scan that runs after the device is made, and what it found; read by the verifier's rows.
#[derive(Debug, Default)]
pub struct Shared {
    /// 0 not started, 1 running, 2 done.
    pub scan_state: AtomicU32,
    pub lowerings: AtomicU64,
    pub records: AtomicU64,
    pub bytes: AtomicU64,
    pub truncated: AtomicU32,
}

impl Shared {
    pub fn store(&self, found: Scan) {
        self.lowerings.store(found.lowerings, Relaxed);
        self.records.store(found.records, Relaxed);
        self.bytes.store(found.bytes, Relaxed);
        self.truncated.store(found.truncated as u32, Relaxed);
        self.scan_state.store(2, Relaxed);
    }

    pub fn found(&self) -> Option<Scan> {
        (self.scan_state.load(Relaxed) == 2).then(|| Scan {
            lowerings: self.lowerings.load(Relaxed),
            records: self.records.load(Relaxed),
            bytes: self.bytes.load(Relaxed),
            truncated: self.truncated.load(Relaxed) != 0,
        })
    }
}

/// What a device keeps of its cache directory: how it was opened, and what the scan after the open found.
#[derive(Debug)]
pub struct Handle {
    pub opened: Opened,
    pub shared: Shared,
}

impl Handle {
    pub fn new(opened: Opened) -> Handle {
        Handle { opened, shared: Shared::default() }
    }
}

/// Starts the scan of `dir` on a thread of its own (a directory of thousands of files is not read on the launch path).
pub fn scan_in_background(dir: PathBuf, handle: std::sync::Arc<Handle>) {
    handle.shared.scan_state.store(1, Relaxed);
    let again = handle.clone();
    let started = std::thread::Builder::new().name("m2v-shcache-scan".into()).spawn(move || {
        // What the directory held at the open: the names listed then, so what this process writes since is not counted.
        let found = match &again.opened.listing {
            Some(listing) => scan_listing(listing),
            None => scan(&dir, SCAN_LIMIT),
        };
        again.shared.store(found);
    });
    if started.is_err() {
        handle.shared.store(Scan::default());
    }
}

/// The runtime's counters a row shows (rt's `Metrics` and `Gauges`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Counters {
    /// Lowerings taken from the directory.
    pub hits: u64,
    /// Lowerings the translator made.
    pub misses: u64,
    pub records_read: u64,
    pub records_stale: u64,
    pub pipelines: u64,
    pub pipeline_nanos: u64,
    /// Bytes written to the directory (lowerings and blobs).
    pub written: u64,
    pub dropped: u64,
    pub before_seed: u64,
    pub looks_skipped: u64,
    pub replaced: u64,
    pub writes_skipped: u64,
    /// The `VkPipelineCache`'s data at the reaper's last look.
    pub cache_bytes: u64,
}

fn mib(bytes: u64) -> String {
    if bytes >= 100 << 20 {
        format!("{}M", bytes >> 20)
    } else if bytes >= 1 << 20 {
        format!("{:.1}M", bytes as f64 / (1 << 20) as f64)
    } else {
        format!("{}K", bytes.div_ceil(1 << 10))
    }
}

fn fit(mut row: String) -> String {
    row.truncate(ROW_LEN);
    row
}

/// The verifier's rows of a process, each at most [`ROW_LEN`] characters:
///
/// * 0, what the open found: `SC loaded <bytes> B / <entries> entries b<key>`, or `SC off (asoft-shcache=0)` or
///   `SC denied <why>` or `SC nodir`; `SC loaded` counts the lowerings, records and blobs of the directory at open (`~`
///   after the entries where the scan has not finished, `+` where it was cut);
/// * 1, what the run did: `SC hit <lowerings loaded> miss <lowerings made> rec <records read>/<stale> pipe <n>/<s>s saved
///   <bytes> B`;
/// * 2, the rarer figures, empty where all are zero: the driver cache's size and its growth since the open, creations
///   before the seed, writes dropped or skipped, caches replaced.
pub fn rows(opened: &Opened, found: Option<Scan>, c: &Counters) -> [String; 3] {
    let a = match opened.status {
        Status::Off => "SC off (asoft-shcache=0)".to_string(),
        Status::NoDir => "SC nodir (memory only)".to_string(),
        Status::Denied => fit(format!("SC denied {} (memory only)", opened.detail)),
        Status::On => {
            let (entries, bytes, mark) = match found {
                Some(s) => (s.lowerings + s.records, s.bytes, if s.truncated { "+" } else { "" }),
                None => (0, 0, "~"),
            };
            fit(format!(
                "SC loaded {} B / {}{mark} entries b{}",
                bytes + opened.blob_bytes,
                entries + opened.blob_files,
                &opened.key[..8]
            ))
        }
    };
    let b = if opened.status == Status::On {
        let seconds = c.pipeline_nanos as f64 / 1e9;
        let full = format!(
            "SC hit {} miss {} rec {}/{} pipe {}/{:.1}s saved {} B",
            c.hits, c.misses, c.records_read, c.records_stale, c.pipelines, seconds, c.written
        );
        if full.len() <= ROW_LEN {
            full
        } else {
            fit(format!("SC hit {} miss {} pipe {}/{:.1}s saved {} B", c.hits, c.misses, c.pipelines, seconds, c.written))
        }
    } else {
        String::new()
    };
    let rare = [c.before_seed, c.dropped, c.looks_skipped, c.replaced, c.writes_skipped];
    let cc = if opened.status == Status::On && (c.cache_bytes > 0 || rare.iter().any(|n| *n > 0)) {
        let grew = c.cache_bytes.saturating_sub(opened.blob_bytes);
        fit(format!(
            "SC pc {} grew {} seedmiss {} drop {} skip {}/{} repl {}",
            mib(c.cache_bytes),
            mib(grew),
            c.before_seed,
            c.dropped,
            c.looks_skipped,
            c.writes_skipped,
            c.replaced
        ))
    } else {
        String::new()
    };
    [a, b, cc]
}

/// The verifier's fourth row, where the directory is: `SC dir <place> <name>`, `place` being `kept` (the directory the plug-in
/// gave), `home` or `group` (moved off a temporary directory a boot empties), or `temp` (it is one and nothing better could be
/// written: the cache does not outlive the boot). Empty where there is no directory (off, none).
pub fn dir_row(opened: &Opened) -> String {
    if matches!(opened.status, Status::Off | Status::NoDir) {
        return String::new();
    }
    let head = format!("SC dir {} ", opened.place.word());
    // A process that ended in a temporary directory says why the places before it were refused (`g13`).
    let tail = if opened.place == Place::Temporary && !opened.failed.is_empty() { format!(" {}", opened.failed) } else { String::new() };
    let room = ROW_LEN.saturating_sub(head.len() + tail.len());
    let shown = &opened.shown;
    if shown.len() <= room {
        format!("{head}{shown}{tail}")
    } else {
        // the end of the name tells the places apart
        let start = shown.len() - room.saturating_sub(2);
        let start = (start..=shown.len()).find(|i| shown.is_char_boundary(*i)).unwrap_or(shown.len());
        format!("{head}..{}{tail}", &shown[start..])
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;

    fn temp(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("asoft-shcache-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    const ID: &str = "0123456789abcdef0123456789abcdef";
    const HEX64: &str = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";

    fn on() -> Settings {
        Settings::parse(None, None)
    }

    /// The tests' open takes no home and no group container: only the given directory.
    fn open(base: Option<&Path>, id: &str, settings: &Settings) -> Opened {
        open_in(base, id, settings, &Places::none())
    }

    #[test]
    fn settings_switch_and_cap() {
        assert_eq!(Settings::parse(None, None), Settings { enabled: true, cap_bytes: 256 << 20 });
        for off in ["0", "off", "OFF", " false ", "no"] {
            assert!(!Settings::parse(Some(off), None).enabled, "{off}");
        }
        for stay in ["1", "on", "", "2", "yes"] {
            assert!(Settings::parse(Some(stay), None).enabled, "{stay}");
        }
        assert_eq!(Settings::parse(None, Some("64")).cap_bytes, 64 << 20);
        assert_eq!(Settings::parse(None, Some("1")).cap_bytes, 16 << 20);
        assert_eq!(Settings::parse(None, Some("999999")).cap_bytes, 4096 << 20);
        assert_eq!(Settings::parse(None, Some("lots")).cap_bytes, 256 << 20);
    }

    #[test]
    fn build_key_is_sixteen_hex_digits() {
        assert_eq!(build_key(ID), "0123456789abcdef");
        assert_eq!(build_key("ABCDEF"), "abcdef0000000000");
        assert_eq!(build_key("zz"), "0000000000000000");
        assert!(is_build_dir_name(&build_dir_name(&build_key(ID))));
        assert!(!is_build_dir_name("native-metal-shaders"));
        assert!(!is_build_dir_name("b0123"));
    }

    #[test]
    fn off_and_nodir_make_no_directory() {
        let base = temp("off");
        let off = open(Some(&base), ID, &Settings::parse(Some("0"), None));
        assert_eq!((off.status, off.dir.is_none()), (Status::Off, true));
        assert_eq!(fs::read_dir(&base).unwrap().count(), 0, "off touches nothing");
        let none = open(None, ID, &on());
        assert_eq!((none.status, none.dir.is_none()), (Status::NoDir, true));
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn on_makes_the_build_directory_and_the_caps() {
        let base = temp("on");
        let opened = open(Some(&base), ID, &on());
        assert_eq!(opened.status, Status::On);
        assert_eq!(opened.dir.as_deref(), Some(base.join("b0123456789abcdef").as_path()));
        assert_eq!(opened.lowering_cap, Some(128 << 20));
        assert!(base.join("b0123456789abcdef").is_dir());
        assert!(
            !base.join("b0123456789abcdef").join(format!(".probe-{}", std::process::id())).exists(),
            "the probe file is removed"
        );
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn a_denied_directory_is_memory_only_with_the_reason() {
        let base = temp("denied");
        // A file where the cache directory should be: the probe fails for every user, root too.
        let file = base.join("m2v");
        fs::write(&file, b"x").unwrap();
        let opened = open(Some(&file), ID, &on());
        assert_eq!(opened.status, Status::Denied);
        assert!(opened.dir.is_none() && opened.lowering_cap.is_none());
        assert!(!opened.detail.is_empty());
        let [a, b, c] = rows(&opened, None, &Counters::default());
        assert!(a.starts_with("SC denied") && b.is_empty() && c.is_empty(), "{a}");
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn older_builds_go_and_the_newest_two_stay() {
        let base = temp("builds");
        let names = ["b1111111111111111", "b2222222222222222", "b3333333333333333"];
        for (i, name) in names.iter().enumerate() {
            let dir = base.join(name);
            fs::create_dir_all(&dir).unwrap();
            fs::write(dir.join("marker"), b"x").unwrap();
            // older the lower the number
            let file = fs::File::open(&dir).unwrap();
            file.set_modified(SystemTime::UNIX_EPOCH + std::time::Duration::from_secs(1_000_000 + i as u64 * 1000)).unwrap();
        }
        fs::create_dir_all(base.join("native-metal-shaders")).unwrap();
        let opened = open(Some(&base), ID, &on());
        assert_eq!(opened.builds_pruned, 2);
        assert!(base.join("b3333333333333333").is_dir(), "the newest other build stays");
        assert!(!base.join("b1111111111111111").exists() && !base.join("b2222222222222222").exists());
        assert!(base.join("native-metal-shaders").is_dir(), "what is not a build directory stays");
        assert!(base.join("b0123456789abcdef").is_dir());
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn the_flat_files_of_the_earlier_layout_go_once() {
        let base = temp("flat");
        fs::write(base.join(format!("pipelines-{HEX64}")), vec![7u8; 1000]).unwrap();
        fs::write(base.join(format!("pipelines-{HEX64}.12.3.tmp")), vec![7u8; 10]).unwrap();
        fs::write(base.join("state"), [0u8; 40]).unwrap();
        fs::create_dir_all(base.join("g3/translations")).unwrap();
        fs::write(base.join("g3/translations/aa"), vec![1u8; 500]).unwrap();
        // not ours: stay
        fs::write(base.join("prime-done"), b"x").unwrap();
        fs::write(base.join("state-of-things"), b"x").unwrap();
        fs::create_dir_all(base.join("g2")).unwrap();
        fs::create_dir_all(base.join("graphics")).unwrap();
        let opened = open(Some(&base), ID, &on());
        assert_eq!(opened.legacy_freed, 1000 + 10 + 40 + 500);
        for gone in [format!("pipelines-{HEX64}"), "state".into(), "g3".into()] {
            assert!(!base.join(&gone).exists(), "{gone}");
        }
        for stay in ["prime-done", "state-of-things", "g2", "graphics"] {
            assert!(base.join(stay).exists(), "{stay}");
        }
        // a second open removes nothing more, even of what looks like it
        fs::write(base.join("state"), [0u8; 40]).unwrap();
        let again = open(Some(&base), ID, &on());
        assert_eq!(again.legacy_freed, 0);
        assert!(base.join("state").exists());
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn blobs_over_the_budget_go_oldest_first() {
        let base = temp("blobs");
        let dir = base.join("b0123456789abcdef");
        fs::create_dir_all(&dir).unwrap();
        let hex = |n: u8| format!("{n:02x}").repeat(32);
        for (n, age) in [(1u8, 300u64), (2, 200), (3, 100)] {
            let path = dir.join(format!("pipelines-{}", hex(n)));
            fs::write(&path, vec![n; 40 << 20]).unwrap();
            let file = fs::File::options().write(true).open(&path).unwrap();
            file.set_modified(SystemTime::UNIX_EPOCH + std::time::Duration::from_secs(2_000_000 - age)).unwrap();
        }
        // a cap of 128 MiB: 64 MiB for blobs, three of 40 leave one
        let opened = open(Some(&base), ID, &Settings::parse(None, Some("128")));
        assert_eq!((opened.blob_files, opened.blob_bytes, opened.blobs_trimmed), (1, 40 << 20, 2));
        assert!(dir.join(format!("pipelines-{}", hex(3))).exists(), "the newest stays");
        assert!(!dir.join(format!("pipelines-{}", hex(1))).exists());
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn the_scan_counts_lowerings_and_records_of_every_generation() {
        let base = temp("scan");
        let dir = base.join("b0123456789abcdef");
        for (generation, sub, n, len) in [("g4", "translations", 3, 100), ("g4", "renders", 2, 8), ("g3", "translations", 1, 1000)] {
            let place = dir.join(generation).join(sub);
            fs::create_dir_all(&place).unwrap();
            for i in 0..n {
                fs::write(place.join(format!("f{i}")), vec![0u8; len]).unwrap();
            }
        }
        fs::write(dir.join("state"), [0u8; 40]).unwrap();
        let found = scan(&dir, SCAN_LIMIT);
        assert_eq!(found, Scan { lowerings: 4, records: 2, bytes: 3 * 100 + 2 * 8 + 1000, truncated: false });
        let cut = scan(&dir, 3);
        assert!(cut.truncated && cut.lowerings + cut.records == 3);
        let handle = Arc::new(Handle::new(open(Some(&base), ID, &on())));
        assert_eq!(handle.shared.found(), None);
        scan_in_background(dir.clone(), handle.clone());
        for _ in 0..200 {
            if handle.shared.found().is_some() {
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(10));
        }
        assert_eq!(handle.shared.found(), Some(found));
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn rows_fit_the_kernels_text_row_and_say_what_was_loaded_and_made() {
        let mut opened = Opened::empty(Status::On, 256 << 20, build_key(ID));
        opened.blob_files = 1;
        opened.blob_bytes = 6_400_000;
        let c = Counters {
            hits: 812,
            misses: 12,
            records_read: 230,
            records_stale: 2,
            pipelines: 345,
            pipeline_nanos: 3_200_000_000,
            written: 3_407_872,
            cache_bytes: 7_700_000,
            ..Default::default()
        };
        let found = Scan { lowerings: 812, records: 230, bytes: 9_400_000, truncated: false };
        let [a, b, cc] = rows(&opened, Some(found), &c);
        assert_eq!(a, "SC loaded 15800000 B / 1043 entries b01234567");
        assert_eq!(b, "SC hit 812 miss 12 rec 230/2 pipe 345/3.2s saved 3407872 B");
        assert!(cc.starts_with("SC pc 7.3M grew 1.2M seedmiss 0 "), "{cc}");
        let pending = rows(&opened, None, &c)[0].clone();
        assert!(pending.contains("~ entries"), "{pending}");
        // the largest figures still fit a row
        let m = u64::MAX / 3;
        let big = Counters {
            hits: m,
            misses: m,
            records_read: m,
            records_stale: m,
            pipelines: m,
            pipeline_nanos: m,
            written: m,
            dropped: m,
            before_seed: m,
            looks_skipped: m,
            replaced: m,
            writes_skipped: m,
            cache_bytes: m,
        };
        for row in rows(&opened, Some(found), &big) {
            assert!(row.len() <= ROW_LEN, "{row}");
        }
        // off says so and shows no counters
        let off = Opened::empty(Status::Off, 0, build_key(ID));
        let [a, b, cc] = rows(&off, None, &c);
        assert_eq!((a.as_str(), b.as_str(), cc.as_str()), ("SC off (asoft-shcache=0)", "", ""));
    }

    /// What the plug-in gave a system daemon such as iconservicesagent, laid out as a guest's: a user temporary directory, a
    /// home that is the empty directory, and a group container with a writable `Library/Caches`.
    struct Guest {
        root: PathBuf,
        temp: PathBuf,
        places: Places,
    }

    impl Guest {
        fn new(name: &str, group: bool, home: bool) -> Guest {
            // not under /tmp: a cache directory below a `tmp` would count as temporary
            let root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join(format!("shcache-guest-{name}-{}", std::process::id()));
            assert!(!is_temporary(&root.join("x")), "{root:?} is under a temporary directory");
            let _ = fs::remove_dir_all(&root);
            let temp_dir = root.join("var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/T");
            fs::create_dir_all(&temp_dir).unwrap();
            let groups = root.join("var/containers/Shared/SystemGroup");
            if group {
                fs::create_dir_all(groups.join("systemgroup.com.apple.lsd.iconscache/Library/Caches")).unwrap();
            }
            fs::create_dir_all(&groups).unwrap();
            let home_dir = if home {
                fs::create_dir_all(root.join("var/mobile/Library/Caches")).unwrap();
                root.join("var/mobile")
            } else {
                root.join("var/empty")
            };
            let places = Places {
                home: Some(home_dir),
                groups: Some(groups),
                name: "iconservicesagent".into(),
                // the files are the test user's own
                euid: unsafe { libc::geteuid() },
            };
            Guest { root, temp: temp_dir, places }
        }

        /// What the plug-in passes: the user temporary directory's `m2v`.
        fn given(&self) -> PathBuf {
            self.temp.join("m2v")
        }

        /// A boot's clean-up of the temporary directories, as launchd's dirs_cleaner does at each boot.
        fn boot(&self) {
            for entry in fs::read_dir(&self.temp).unwrap().flatten() {
                let _ = fs::remove_dir_all(entry.path());
            }
        }
    }

    /// What rt leaves in a build directory: a lowering and a record.
    fn make_lowerings(dir: &Path, n: usize) {
        for sub in ["translations", "renders"] {
            fs::create_dir_all(dir.join("g4").join(sub)).unwrap();
        }
        for i in 0..n {
            fs::write(dir.join("g4/translations").join(format!("t{i}")), vec![5u8; 200]).unwrap();
        }
        fs::write(dir.join("g4/renders/r0"), vec![6u8; 50]).unwrap();
    }

    #[test]
    fn temporary_directories_are_told_from_caches() {
        for temporary in [
            "/private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/T/m2v",
            "/var/folders/ab/cdef/T/m2v",
            "/private/var/mobile/tmp/m2v",
            "/var/tmp/m2v",
            "/tmp/m2v",
            "/private/var/mobile/Containers/Data/Application/AAAA/tmp/m2v",
            "/private/var/folders/ab/cdef/T/TemporaryItems/m2v",
        ] {
            assert!(is_temporary(Path::new(temporary)), "{temporary}");
        }
        for cache in [
            "/private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/C/m2v",
            "/private/var/mobile/Library/Caches/com.apple.springboard/m2v",
            "/private/var/mobile/Containers/Data/PluginKitPlugin/AAAA/Library/Caches/m2v",
            "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.asoft.m2v/x",
            // only the parents count: the cache's own name may be anything
            "/private/var/mobile/Library/Caches/tmp",
        ] {
            assert!(!is_temporary(Path::new(cache)), "{cache}");
        }
        assert!(!usable_home(Path::new("/var/empty")) && !usable_home(Path::new("/private/var/empty")));
        assert!(!usable_home(Path::new("relative")));
        assert!(usable_home(Path::new("/var/mobile")) && usable_home(Path::new("/var/root")));
        assert_eq!(folder_name("iconservicesagent"), "iconservicesagent");
        assert_eq!(folder_name("a b/c"), "a_b_c");
        assert_eq!(folder_name(".."), "client");
    }

    /// The failure of the first two-boot phone run (iconservicesagent: `SC loaded 0 B / 0 entries` on both boots although it
    /// saved 7.9 MB and 7.5 MB): the plug-in gives a system daemon its user temporary directory, nothing in the old open
    /// questioned it, and the next boot's clean-up emptied it.
    #[test]
    fn a_daemons_cache_in_a_temporary_directory_does_not_survive_a_boot_unless_it_moves() {
        // before: only the given directory
        let g = Guest::new("daemon-before", true, false);
        let first = open_in(Some(&g.given()), ID, &on(), &Places::none());
        assert_eq!((first.status, first.place), (Status::On, Place::Temporary));
        make_lowerings(first.dir.as_ref().unwrap(), 3);
        g.boot();
        let second = open_in(Some(&g.given()), ID, &on(), &Places::none());
        assert_eq!(scan_listing(second.listing.as_ref().unwrap()), Scan::default(), "the boot emptied it: loaded 0");
        let _ = fs::remove_dir_all(&g.root);

        // now: the cache moves to the group container and the boot leaves it
        let g = Guest::new("daemon-after", true, false);
        let first = open_in(Some(&g.given()), ID, &on(), &g.places);
        assert_eq!((first.status, first.place), (Status::On, Place::Group), "{:?}", first.dir);
        let dir = first.dir.clone().unwrap();
        assert!(dir.starts_with(g.root.join("var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches")));
        assert!(dir.ends_with("com.asoft.m2v/iconservicesagent/b0123456789abcdef"), "{dir:?}");
        assert!(!g.given().exists(), "nothing was made in the temporary directory");
        make_lowerings(&dir, 3);
        g.boot();
        let second = open_in(Some(&g.given()), ID, &on(), &g.places);
        let loaded = scan_listing(second.listing.as_ref().unwrap());
        assert_eq!((loaded.lowerings, loaded.records, loaded.bytes), (3, 1, 3 * 200 + 50), "loaded after the boot");
        assert_eq!(second.dir, first.dir, "the same directory on the next boot");
        let [a, ..] = rows(&second, Some(loaded), &Counters::default());
        assert_eq!(a, "SC loaded 650 B / 4 entries b01234567");
        assert_eq!(dir_row(&second), "SC dir group com.apple.lsd.iconscache/iconservicesagent");
        let _ = fs::remove_dir_all(&g.root);
    }

    #[test]
    fn a_home_comes_before_a_group_and_a_cache_directory_stays_put() {
        let g = Guest::new("home", true, true);
        let moved = open_in(Some(&g.given()), ID, &on(), &g.places);
        assert_eq!(moved.place, Place::Home);
        assert!(moved.dir.clone().unwrap().starts_with(g.root.join("var/mobile/Library/Caches/com.asoft.m2v/iconservicesagent")));
        assert_eq!(dir_row(&moved), "SC dir home ~/iconservicesagent");
        // a user cache directory (not temporary) is the process's own choice: kept, nothing else touched
        let cache = g.root.join("var/mobile/Library/Caches/com.apple.springboard/m2v");
        fs::create_dir_all(cache.parent().unwrap()).unwrap();
        let kept = open_in(Some(&cache), ID, &on(), &g.places);
        assert_eq!(kept.place, Place::Kept);
        assert_eq!(kept.dir.as_deref(), Some(cache.join("b0123456789abcdef").as_path()));
        assert_eq!(dir_row(&kept), "SC dir kept com.apple.springboard/m2v");
        let _ = fs::remove_dir_all(&g.root);
    }

    #[test]
    fn with_nowhere_better_a_temporary_directory_still_serves_and_says_so() {
        let g = Guest::new("nowhere", false, false);
        let only = open_in(Some(&g.given()), ID, &on(), &g.places);
        assert_eq!((only.status, only.place), (Status::On, Place::Temporary));
        assert!(only.dir.clone().unwrap().starts_with(g.given()));
        assert!(dir_row(&only).starts_with("SC dir temp "), "{}", dir_row(&only));
        // a denied given directory (a file in its way) falls through to a group container
        let g2 = Guest::new("denied-then-group", true, false);
        fs::create_dir_all(g2.root.join("var/mobile/Library/Caches")).unwrap();
        let blocked = g2.root.join("var/mobile/Library/Caches/blocked");
        fs::write(&blocked, b"x").unwrap();
        let moved = open_in(Some(&blocked.join("m2v")), ID, &on(), &g2.places);
        assert_eq!((moved.status, moved.place), (Status::On, Place::Group));
        // and with nothing else, it is denied and says where
        let none = open_in(Some(&blocked.join("m2v")), ID, &on(), &Places::none());
        assert_eq!(none.status, Status::Denied);
        assert_eq!(dir_row(&none), "SC dir kept blocked/m2v");
        // off and none have no row
        assert_eq!(dir_row(&open_in(None, ID, &on(), &Places::none())), "");
        let _ = fs::remove_dir_all(&g.root);
        let _ = fs::remove_dir_all(&g2.root);
    }

    /// The cold boot's backboardd row, `SC loaded 14322 B / 1 entries` on a build directory nothing had been in: the scan ran
    /// after the device was made, and the device's first compile had already written a lowering by then.
    #[test]
    fn what_the_process_writes_after_the_open_is_not_counted_as_loaded() {
        let base = temp("race");
        let opened = open(Some(&base), ID, &on());
        let dir = opened.dir.clone().unwrap();
        // the device is made, and the process compiles its first function before the scan thread has run
        fs::create_dir_all(dir.join("g4/translations")).unwrap();
        fs::write(dir.join("g4/translations/first"), vec![1u8; 14322]).unwrap();
        // what the old scan, which walked the directory when it ran, counted
        assert_eq!(scan(&dir, SCAN_LIMIT).lowerings, 1);
        // what the listing of the open says
        let handle = Arc::new(Handle::new(opened));
        scan_in_background(dir.clone(), handle.clone());
        for _ in 0..200 {
            if handle.shared.found().is_some() {
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(10));
        }
        assert_eq!(handle.shared.found(), Some(Scan::default()), "a first boot loads nothing");
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn the_dir_row_fits_the_kernels_row() {
        let mut opened = Opened::empty(Status::On, 256 << 20, build_key(ID));
        opened.place = Place::Group;
        opened.shown = "com.apple.some.very.long.group.name.that.goes.on/and.a.long.process.name.too".into();
        let row = dir_row(&opened);
        assert!(row.len() <= ROW_LEN && row.starts_with("SC dir group ..") && row.ends_with("process.name.too"), "{row}");
    }

    #[test]
    fn a_daemon_known_by_name_gets_its_group_without_the_folder_of_the_groups_being_listed() {
        // The sandbox of iconservicesagent does not let it read /private/var/containers/Shared/SystemGroup, only its own
        // group's subtree: a folder of the groups that cannot be listed (here: a file, so that reading it and looking below it
        // both fail, with an error that is not "not found") must still give the group the process is known to be allowed into.
        let unlistable = temp("unlistable").join("SystemGroup");
        fs::write(&unlistable, b"not a directory").unwrap();
        let places = Places { home: None, groups: Some(unlistable.clone()), name: "iconservicesagent".into(), euid: 276 };
        let found = alternatives(&places);
        assert_eq!(found.len(), 1, "{found:?}");
        assert_eq!(found[0].0, Place::Group);
        assert_eq!(
            found[0].1,
            unlistable.join("systemgroup.com.apple.lsd.iconscache/Library/Caches/com.asoft.m2v/iconservicesagent")
        );
        assert_eq!(found[0].2, "com.apple.lsd.iconscache/iconservicesagent");
        // a folder of the groups that lacks the group has no such place
        let lacking = temp("lacking");
        let none = Places { groups: Some(lacking.clone()), ..places.clone() };
        assert!(alternatives(&none).is_empty());
        let _ = fs::remove_dir_all(&lacking);
        // other processes have none of their own by name
        let other = Places { name: "backboardd".into(), ..places };
        assert!(alternatives(&other).is_empty());
    }

    #[test]
    fn a_group_found_by_name_and_by_the_listing_is_tried_once() {
        let g = Guest::new("known-and-listed", true, false);
        let places = Places { name: "iconservicesagent".into(), ..g.places.clone() };
        let found = alternatives(&places);
        let groups = found.iter().filter(|f| f.0 == Place::Group).count();
        assert_eq!(groups, 1, "{found:?}");
    }

    #[test]
    fn the_dir_row_of_a_temporary_cache_says_what_the_places_before_it_refused() {
        let mut opened = Opened::empty(Status::On, 256 << 20, build_key(ID));
        opened.place = Place::Temporary;
        opened.shown = "var/tmp/m2v".into();
        assert_eq!(dir_row(&opened), "SC dir temp var/tmp/m2v");
        opened.failed = "g13".into();
        assert_eq!(dir_row(&opened), "SC dir temp var/tmp/m2v g13");
        opened.place = Place::Group;
        assert_eq!(dir_row(&opened), "SC dir group var/tmp/m2v", "only a temporary directory carries the reasons");
    }

    #[test]
    fn the_open_of_a_process_in_a_temporary_directory_records_the_refusal_of_its_group() {
        let g = Guest::new("refused-group", true, false);
        // the known group's Library/Caches is a file: its probe fails; the temporary directory then serves
        let caches = g.root.join("var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches");
        fs::remove_dir_all(&caches).unwrap();
        fs::write(&caches, b"not a directory").unwrap();
        let places = Places { name: "iconservicesagent".into(), ..g.places.clone() };
        let given = g.root.join("tmp").join("m2v");
        fs::create_dir_all(g.root.join("tmp")).unwrap();
        let opened = open_in(Some(&given), ID, &on(), &places);
        assert_eq!(opened.place, Place::Temporary);
        assert!(opened.failed.starts_with('g'), "{:?}", opened.failed);
        assert!(dir_row(&opened).starts_with("SC dir temp "), "{}", dir_row(&opened));
        assert!(dir_row(&opened).len() <= ROW_LEN);
    }

    #[test]
    fn the_warm_up_reads_the_listed_files() {
        let dir = temp("warm");
        let listing = Listing {
            files: (0..7)
                .map(|n| {
                    let path = dir.join(format!("f{n}"));
                    fs::write(&path, vec![n as u8; 1000 + n]).unwrap();
                    (path, n % 2 == 0)
                })
                .collect(),
            truncated: false,
        };
        let (before, _, _) = crate::boottime::warm_figures();
        warm_in_background(&listing);
        let mut files = 0;
        for _ in 0..200 {
            files = crate::boottime::warm_figures().0 - before;
            if files >= 7 {
                break;
            }
            std::thread::sleep(std::time::Duration::from_millis(25));
        }
        // other tests' opens warm up too: at least these
        assert!(files >= 7, "{files}");
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_quiet_run_has_no_rare_row() {
        let opened = Opened::empty(Status::On, 256 << 20, build_key(ID));
        let [_, b, c] = rows(&opened, None, &Counters::default());
        assert_eq!(b, "SC hit 0 miss 0 rec 0/0 pipe 0/0.0s saved 0 B");
        assert_eq!(c, "");
    }
}
