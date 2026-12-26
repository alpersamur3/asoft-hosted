//! `oneios-tool image patches [--stage DIR]`: whether the FairPlay / Apple ID / SAPD pieces are applied to the
//! staged set on the phone (the app's status screen; docs/sapd.md, docs/corefp.md, docs/image-format.md).
//!
//! Read-only and cheap: the staged kernel collection is scanned in 1 MiB chunks (never held whole in memory), the
//! boot add-on in play is unpacked once, the set's manifest and owner trust are read, then the session config and
//! the newest session log line by line. Nothing is written anywhere, nothing is started, there is no network.
//!
//! What decides each item, in the printed order ([`IDS`]):
//!
//! - `kernel`: `STAGE/image/kernel.kc` is a file.
//! - `kernel-fairplay`, `kernel-service-addon`, `kernel-sapd-inject`, `kernel-appleid-compat`: the kernel image's
//!   bytes carry the boot-arg literals `oneios-fairplay`, `oneios-service-addon`, `oneios-sapd-inject`,
//!   `oneios-appleid-compat` (the scan xnuhost makes of `oneios-appleid-compat`, runtime/xnuhost/src/addon.rs
//!   `APPLEID_COMPAT_BOOT_ARG`, session/board.rs). No kernel to scan: `unknown`.
//! - `addon`: which boot add-on is in play, as xnuhost picks it (session/board.rs, addon.rs): the image set's own
//!   sidecar `image/kernel.kc.gpuaddon` when it is there, else the staged runtime's `runtime/kernel/<build>/gpuaddon`
//!   or `runtime/kernel/gpuaddon` -- and the runtime's is only in play when its `.cdhashes` list is there and every
//!   plug-in bundle's `oneios-target` names the image set's build.
//! - `shim-appleid`, `shim-activation`, `shim-location`, `shim-fairplay`: the shim dylib is a member of the add-on in
//!   play and, when the image sidecar is the one in play, its CDHash is in `image/overlay/userland/owner-trust.json`.
//! - `sapd-service`: the add-on carries `oneios/services.d/sapd.conf`, `oneios/enabled/sapd`,
//!   `oneios/bin/oneios-init` and `oneios/sapd/sapd-ios`, each as `oneios_ios::addon::validate_service_file` wants it.
//! - `sapd-mescal`: `addons/libhakios-mescal.dylib` and `addons/libhakios-store.dylib` are members.
//! - `sapd-assets`: the four Apple asset files under the add-on's sapd-home path (`oneios_sapd::ASSET_NAMES`).
//! - `corefp-kit`: `image/manifest.json` lists entries under `overlay/userland/corefp/` and those files are there.
//! - `conf`: no kill-switch (`oneios-fairplay=0`, `oneios-service-addon=0`, `oneios-sapd-inject=0`,
//!   `oneios-appleid-compat=0`) in the session config, read as xnuhost reads it: every `xnuhost.conf` xnuhost reads
//!   for a staged set, in its own order (`image/xnuhost.conf`, the legacy `image/overlay/userland/xnuhost.conf`,
//!   then `config/xnuhost.conf`, each key a later file gives replacing the earlier file's; config.rs
//!   `finish_with`), a boot-arg switch being a word of `boot-args=` or `boot-args-add=`, never a key of its own
//!   (oneios-conf conf.rs). The file a kill-switch comes from is named.
//! - `boot`: the newest session log under `STAGE/session/` holds `oneios-fairplay:`, `oneios-service-addon:` or
//!   `OneiOS sapd-inject:`.
//!
//! Output, one line per item and then the summary (the app parses these):
//!
//! ```text
//! @@PATCH <id> <applied|missing|unknown> <detail>
//! @@PATCHES done: N items, A applied, M missing, U unknown
//! @@PATCHES error: WHY                     (an unreadable stage, exit 1)
//! ```
//!
//! Exit: 0 the report (whatever its states); 1 an unreadable stage; 3 a wrong command line.

use oneios_common::json::{self, Value};
use oneios_ios::addon::{self, AddonFile};
use std::collections::{BTreeMap, BTreeSet};
use std::io::{BufRead, BufReader, Read};
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};

/// The stage a phone uses (`oneios-tool phone`'s STAGE).
pub const DEFAULT_STAGE: &str = "/data/local/tmp/oneios";

/// The items, in the order they are printed.
pub const IDS: [&str; 16] = [
    "kernel",
    "kernel-fairplay",
    "kernel-service-addon",
    "kernel-sapd-inject",
    "kernel-appleid-compat",
    "addon",
    "shim-appleid",
    "shim-activation",
    "shim-location",
    "shim-fairplay",
    "sapd-service",
    "sapd-mescal",
    "sapd-assets",
    "corefp-kit",
    "conf",
    "boot",
];

/// The kernel boot-arg literals of the four kernel pieces (the ids of the items that scan for them).
const KERNEL_ARGS: [(&str, &str); 4] = [
    ("kernel-fairplay", "oneios-fairplay"),
    ("kernel-service-addon", "oneios-service-addon"),
    ("kernel-sapd-inject", "oneios-sapd-inject"),
    ("kernel-appleid-compat", "oneios-appleid-compat"),
];

/// The compatibility shims the boot add-on carries under `addons/` (hosted 0031 mounts them into
/// `/System/Library/Extensions/`, hosted 0124 injects them): the item id and the member's path.
const SHIMS: [(&str, &str); 4] = [
    ("shim-appleid", oneios_sapd::APPLEID_ADDON_PATH),
    ("shim-activation", oneios_sapd::ACTIVATION_ADDON_PATH),
    ("shim-location", oneios_sapd::LOCATION_ADDON_PATH),
    ("shim-fairplay", oneios_sapd::FAIRPLAY_ADDON_PATH),
];

/// The Mescal inject library and the store library under `addons/`. `oneios-tool image sapd-patch` packs the store
/// library only under `oneios/sapd/lib/` (oneios_sapd::STORE_DYLIB), never here; the item is this path all the same.
const MESCAL: &str = oneios_sapd::MESCAL_ADDON_PATH;
const STORE: &str = "addons/libhakios-store.dylib";
/// Where sapd-patch does put the store library (named in the detail when only that one is there).
const STORE_IN_SEED: &str = "oneios/sapd/lib/libhakios-store.dylib";

/// The kill-switches of the session config (a boot-arg word set to 0).
const KILL_SWITCHES: [&str; 4] =
    ["oneios-fairplay", "oneios-service-addon", "oneios-sapd-inject", "oneios-appleid-compat"];

/// The boot's evidence lines in a session log: the name the detail uses and the text looked for.
const BOOT_LINES: [(&str, &str); 3] = [
    ("fairplay", "oneios-fairplay:"),
    ("service-addon", "oneios-service-addon:"),
    ("sapd-inject", "OneiOS sapd-inject:"),
];

/// The prefix of the FairPlay kit in an image set (oneios-corefp place.rs).
const COREFP: &str = "overlay/userland/corefp/";

/// What an item is found to be.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum State {
    Applied,
    Missing,
    Unknown,
}

impl State {
    /// The word the line carries.
    pub fn as_str(self) -> &'static str {
        match self {
            State::Applied => "applied",
            State::Missing => "missing",
            State::Unknown => "unknown",
        }
    }
}

impl std::fmt::Display for State {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(self.as_str())
    }
}

/// One item of the report.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Item {
    pub id: &'static str,
    pub state: State,
    /// One line, never empty of meaning: what was found (sanitized by [`Item::new`]).
    pub detail: String,
}

impl Item {
    fn new(id: &'static str, state: State, detail: impl AsRef<str>) -> Item {
        Item { id, state, detail: clean(detail.as_ref()) }
    }
}

/// A detail as one short line: no control character, no doubled space, no `@@`, at most 200 characters.
fn clean(text: &str) -> String {
    let mut out: String = text.chars().map(|c| if c.is_control() { ' ' } else { c }).collect();
    out = out.split_whitespace().collect::<Vec<_>>().join(" ");
    out = out.replace("@@", "@ @");
    while out.starts_with('@') {
        out.remove(0);
    }
    if out.chars().count() > 200 {
        out = out.chars().take(197).collect::<String>() + "...";
    }
    out
}

/// The boot add-on in play for the staged image, as xnuhost picks it.
struct Addon {
    /// its path under the stage
    at: String,
    bytes: u64,
    files: Vec<AddonFile>,
    /// the image set's own sidecar: its code is trusted by the set's owner-trust.json (the runtime's is trusted by
    /// its own `.cdhashes` list, which xnuhost refuses the add-on without)
    image: bool,
    /// every signed Mach-O's CDHash by member path (`addon::cdhashes`, read once: `describe` is not cheap)
    ledger: BTreeMap<String, Vec<String>>,
}

enum InPlay {
    /// No add-on at all, and why.
    None(String),
    /// One is there but cannot be used, and why.
    Broken(String),
    Some(Addon),
}

impl InPlay {
    fn addon(&self) -> Option<&Addon> {
        match self {
            InPlay::Some(a) => Some(a),
            _ => None,
        }
    }

    /// Why there is no usable add-on (for the items that are `unknown` then).
    fn why(&self) -> String {
        match self {
            InPlay::None(why) | InPlay::Broken(why) => why.clone(),
            InPlay::Some(_) => String::new(),
        }
    }

    /// The member's bytes, when it is there.
    fn member<'a>(&'a self, path: &str) -> Option<&'a AddonFile> {
        self.addon()?.files.iter().find(|(name, _, _)| name == path)
    }

    /// The member's CDHashes (one per signed Mach-O slice); empty when it is not a signed Mach-O.
    fn hashes(&self, path: &str) -> Vec<String> {
        self.addon().and_then(|a| a.ledger.get(path)).cloned().unwrap_or_default()
    }
}

/// A file's bytes, at most `limit`.
fn read_limited(path: &Path, limit: u64) -> Result<Vec<u8>, String> {
    let file = std::fs::File::open(path).map_err(|e| format!("{}: {e}", path.display()))?;
    let mut out = Vec::new();
    file.take(limit).read_to_end(&mut out).map_err(|e| format!("{}: {e}", path.display()))?;
    Ok(out)
}

/// Whether `hay` holds `needle`.
fn holds(hay: &[u8], needle: &[u8]) -> bool {
    !needle.is_empty() && hay.len() >= needle.len() && hay.windows(needle.len()).any(|w| w == needle)
}

/// Which of `needles` a file's bytes hold, read in 1 MiB chunks with the tail of the chunk kept so a literal that
/// straddles two chunks is still found (a kernel collection is hundreds of MB: it is never held whole).
fn scan_file(path: &Path, needles: &[&[u8]]) -> Result<Vec<bool>, String> {
    let mut file = std::fs::File::open(path).map_err(|e| format!("{}: {e}", path.display()))?;
    let keep = needles.iter().map(|n| n.len()).max().unwrap_or(1).saturating_sub(1);
    let mut buf = vec![0u8; (1 << 20) + keep];
    let mut found = vec![false; needles.len()];
    let mut have = 0usize;
    loop {
        let read = file.read(&mut buf[have..]).map_err(|e| format!("{}: {e}", path.display()))?;
        if read == 0 {
            break;
        }
        let total = have + read;
        for (i, needle) in needles.iter().enumerate() {
            if !found[i] {
                found[i] = holds(&buf[..total], needle);
            }
        }
        if found.iter().all(|f| *f) {
            break;
        }
        have = keep.min(total);
        buf.copy_within(total - have..total, 0);
    }
    Ok(found)
}

/// Which of `needles` a text file's lines hold, line by line (a session log is never held whole).
fn scan_lines(path: &Path, needles: &[&[u8]]) -> Result<Vec<bool>, String> {
    let file = std::fs::File::open(path).map_err(|e| format!("{}: {e}", path.display()))?;
    let mut reader = BufReader::new(file);
    let mut found = vec![false; needles.len()];
    let mut line = Vec::new();
    loop {
        line.clear();
        let read = reader.read_until(b'\n', &mut line).map_err(|e| format!("{}: {e}", path.display()))?;
        if read == 0 {
            break;
        }
        for (i, needle) in needles.iter().enumerate() {
            if !found[i] {
                found[i] = holds(&line, needle);
            }
        }
        if found.iter().all(|f| *f) {
            break;
        }
    }
    Ok(found)
}

/// `ios addon`'s CDHash list as xnuhost reads it (`addon.rs::parse_cdhashes`): every line a 40-hex-digit hash and a
/// name, no line empty. The why when it is not one.
fn cdhash_list_ok(text: &[u8]) -> Result<usize, String> {
    let text = std::str::from_utf8(text).map_err(|_| "not a text list".to_string())?;
    let mut count = 0;
    for line in text.lines().map(str::trim).filter(|l| !l.is_empty() && !l.starts_with('#')) {
        let word = line.split_whitespace().next().unwrap_or("");
        if word.len() != 40 || !word.bytes().all(|b| b.is_ascii_hexdigit()) {
            return Err(format!("{line:?} is not a CDHash line (40 hex digits, then the file's name)"));
        }
        count += 1;
    }
    Ok(count)
}

/// The add-on at `path` (its path under the stage in `at`), when it is one; the why when it is not.
fn read_addon(path: &Path, at: &str, image: bool) -> Result<Addon, String> {
    let bytes = read_limited(path, addon::ADDON_MAX as u64 + 1)?;
    if bytes.len() > addon::ADDON_MAX {
        return Err(format!("{at}: over xnuhost's {} MiB limit for a sidecar", addon::ADDON_MAX >> 20));
    }
    let files = addon::read(&bytes).map_err(|e| format!("{at}: {e:#}"))?;
    let mut ledger: BTreeMap<String, Vec<String>> = BTreeMap::new();
    for line in addon::cdhashes(&files).lines() {
        let mut fields = line.split_ascii_whitespace();
        if let (Some(hash), Some(name)) = (fields.next(), fields.next()) {
            ledger.entry(name.to_string()).or_default().push(hash.to_string());
        }
    }
    Ok(Addon { at: at.to_string(), bytes: bytes.len() as u64, files, image, ledger })
}

/// The add-on in play for the staged image, as xnuhost chooses it (session/board.rs: the image set's own sidecar
/// first, then the runtime's for the set's build; addon.rs: the runtime's is refused without its `.cdhashes` list or
/// when one of its plug-ins is for another build).
fn in_play(stage: &Path, build: Option<&str>) -> InPlay {
    let sidecar = stage.join("image/kernel.kc.gpuaddon");
    if sidecar.is_file() {
        return match read_addon(&sidecar, "image/kernel.kc.gpuaddon", true) {
            Ok(addon) => InPlay::Some(addon),
            Err(why) => InPlay::Broken(why),
        };
    }
    let build = build.filter(|b| !b.is_empty() && b.bytes().all(|c| c.is_ascii_alphanumeric()));
    let (path, at) = match build {
        Some(build) if stage.join("runtime/kernel").join(build).join("gpuaddon").exists() => {
            (stage.join("runtime/kernel").join(build).join("gpuaddon"), format!("runtime/kernel/{build}/gpuaddon"))
        }
        _ => (stage.join("runtime/kernel/gpuaddon"), "runtime/kernel/gpuaddon".to_string()),
    };
    if !path.exists() {
        return InPlay::None("no image/kernel.kc.gpuaddon and no runtime/kernel/gpuaddon".into());
    }
    let refuse = |why: String| InPlay::None(format!("{at}: {why}"));
    let addon = match read_addon(&path, &at, false) {
        Ok(addon) => addon,
        Err(why) => return InPlay::Broken(why),
    };
    // the list is `<path>.cdhashes` (the sidecar's file name has no extension to replace)
    let list = match read_limited(Path::new(&format!("{}.cdhashes", path.display())), 1 << 16) {
        Ok(list) => list,
        Err(_) => return refuse("its .cdhashes list is missing: xnuhost refuses the runtime's add-on".into()),
    };
    match cdhash_list_ok(&list) {
        Ok(0) => return refuse("its .cdhashes list names no CDHash: xnuhost refuses the runtime's add-on".into()),
        Ok(_) => {}
        Err(why) => return refuse(format!("its .cdhashes list: {why}: xnuhost refuses the runtime's add-on")),
    }
    if let Some(build) = build {
        for (name, _, data) in &addon.files {
            let Some(bundle) = name.strip_prefix("addons/").and_then(|r| r.strip_suffix(".bundle/oneios-target"))
            else {
                continue;
            };
            if bundle.contains('/') {
                continue;
            }
            let line = String::from_utf8_lossy(data).trim().to_string();
            if line.split_whitespace().nth(1) != Some(build) {
                return refuse(format!(
                    "its {bundle} plug-in is for \"{line}\", the image set is build {build}: xnuhost leaves it out"
                ));
            }
        }
    }
    InPlay::Some(addon)
}

/// The CDHashes the image set's owner trust lists (lower case), when the file is there.
fn owner_trust(stage: &Path) -> Option<BTreeSet<String>> {
    let doc = json::load(stage.join("image/overlay/userland/owner-trust.json")).ok()?;
    let list = doc.get("cdhashes")?.as_list()?;
    Some(list.iter().filter_map(Value::as_str).map(|h| h.to_ascii_lowercase()).collect())
}

/// The four members of the sapd service in an add-on (oneios_sapd's `service_files`).
fn service_files() -> [String; 4] {
    [
        "oneios/services.d/sapd.conf".to_string(),
        "oneios/enabled/sapd".to_string(),
        addon::SERVICE_MANAGER.to_string(),
        format!("oneios/sapd/{}", oneios_sapd::SAPD_DAEMON),
    ]
}

/// A member of the add-on in play that is there and as `validate_service_file` wants it.
fn service_member(in_play: &InPlay, path: &str) -> bool {
    in_play
        .member(path)
        .is_some_and(|(name, mode, data)| addon::validate_service_file(name, *mode, data.len() as u64).is_ok())
}

/// One compatibility shim: the dylib is a member and, when the image set's own sidecar is the one in play, its
/// CDHash is in the set's owner trust.
fn shim_item(id: &'static str, path: &str, in_play: &InPlay, trust: Option<&BTreeSet<String>>) -> Item {
    let Some(addon) = in_play.addon() else {
        return Item::new(id, State::Unknown, in_play.why());
    };
    if in_play.member(path).is_none() {
        return Item::new(id, State::Missing, format!("{path} is not in {}", addon.at));
    }
    if !addon.image {
        return Item::new(
            id,
            State::Applied,
            format!("{path} is in {} (the runtime's own CDHash list is its trust)", addon.at),
        );
    }
    let hashes = in_play.hashes(path);
    if hashes.is_empty() {
        return Item::new(id, State::Missing, format!("{path} is in {} but is not a signed Mach-O", addon.at));
    }
    match trust {
        Some(trust) if hashes.iter().all(|h| trust.contains(&h.to_ascii_lowercase())) => {
            Item::new(id, State::Applied, format!("{path} is in {} and its CDHash is trusted", addon.at))
        }
        Some(_) => Item::new(
            id,
            State::Missing,
            format!(
                "{path} is in {} but its CDHash {} is not in image/overlay/userland/owner-trust.json",
                addon.at, hashes[0]
            ),
        ),
        None => Item::new(
            id,
            State::Missing,
            format!("{path} is in {} but image/overlay/userland/owner-trust.json is not there", addon.at),
        ),
    }
}

/// The FairPlay kit of the image set: manifest entries under `overlay/userland/corefp/` whose files are staged.
fn corefp_item(stage: &Path, manifest: Option<&Value>) -> Item {
    let Some(manifest) = manifest else {
        return Item::new("corefp-kit", State::Unknown, "image/manifest.json is not readable");
    };
    let listed: Vec<&str> = manifest
        .get("files")
        .and_then(Value::as_list)
        .map(|files| {
            files
                .iter()
                .filter_map(|f| f.get("path").and_then(Value::as_str))
                .filter(|p| p.starts_with(COREFP))
                .collect()
        })
        .unwrap_or_default();
    if listed.is_empty() {
        return Item::new("corefp-kit", State::Missing, "image/manifest.json lists no overlay/userland/corefp/ entry");
    }
    let mut bytes = 0u64;
    let mut absent = Vec::new();
    for path in &listed {
        // a manifest path is the set's own: never anything outside it
        let inside = !path.starts_with('/') && !path.split('/').any(|p| p == "..");
        match std::fs::metadata(stage.join("image").join(path)).ok().filter(|m| m.is_file() && inside) {
            Some(meta) => bytes += meta.len(),
            None => absent.push(*path),
        }
    }
    if !absent.is_empty() {
        let names = absent.iter().take(3).copied().collect::<Vec<_>>().join(", ");
        return Item::new(
            "corefp-kit",
            State::Missing,
            format!("{} of {} manifest entries are not staged: {names}", absent.len(), listed.len()),
        );
    }
    Item::new("corefp-kit", State::Applied, format!("{} manifest entries under {COREFP}, {bytes} bytes", listed.len()))
}

/// The `boot-args=` and `boot-args-add=` of one conf file (its last line for each key), as xnuhost reads them.
fn conf_args(path: &Path) -> Result<(Option<String>, Option<String>), String> {
    let text = std::fs::read(path).map_err(|e| format!("{}: {e}", path.display()))?;
    let text = String::from_utf8_lossy(&text);
    let (mut args, mut add) = (None, None);
    for line in text.lines() {
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        match line.split_once('=') {
            Some(("boot-args", value)) => args = Some(value.to_string()),
            Some(("boot-args-add", value)) => add = Some(value.to_string()),
            _ => {}
        }
    }
    Ok((args, add))
}

/// The `xnuhost.conf` files xnuhost reads for a staged set, lowest precedence first (config.rs `finish_with`): the
/// image set's own, its legacy userland one, then the stage's separate mutable session config. A key a later file
/// gives replaces the earlier file's whole value, so the last file naming `boot-args=` (or `boot-args-add=`) is the
/// one in force.
const CONF_FILES: [&str; 3] = ["image/xnuhost.conf", "image/overlay/userland/xnuhost.conf", "config/xnuhost.conf"];

/// The kill-switches in force for the staged set, each with the file it comes from: every conf file xnuhost reads, in
/// xnuhost's order (the image set's own, its legacy one, then the session config, which wins). A boot-arg word is
/// only read from `boot-args=` or `boot-args-add=`; `boot-args=` wins over `boot-args-add=` (`add_boot_args`), and of
/// a word given twice in `boot-args=` the last one counts, of one given twice in `boot-args-add=` the first.
fn kill_switches(stage: &Path) -> Result<Vec<(String, String)>, String> {
    let (mut args, mut add) = (None::<(String, String)>, None::<(String, String)>);
    for name in CONF_FILES {
        let path = stage.join(name);
        if !path.is_file() {
            continue;
        }
        let (a, b) = conf_args(&path)?;
        if let Some(a) = a {
            args = Some((a, name.to_string()));
        }
        if let Some(b) = b {
            add = Some((b, name.to_string()));
        }
    }
    let mut out = Vec::new();
    for name in KILL_SWITCHES {
        let in_args = args.as_ref().and_then(|(text, file)| boot_arg_value(text, name, true).map(|v| (v, file)));
        let in_add = add.as_ref().and_then(|(text, file)| boot_arg_value(text, name, false).map(|v| (v, file)));
        if let Some(("0", file)) = in_args.or(in_add) {
            out.push((name.to_string(), file.clone()));
        }
    }
    Ok(out)
}

/// The value of the boot-arg word `name` in `text`: the last one that names it (`boot-args=`, as xnuhost's
/// `boot_arg_is_zero`) or the first (`boot-args-add=`, whose words are added unless boot-args names the argument).
fn boot_arg_value<'a>(text: &'a str, name: &str, last: bool) -> Option<&'a str> {
    let mut words = text
        .split_whitespace()
        .filter(|w| w.strip_prefix(name).is_some_and(|rest| rest.is_empty() || rest.starts_with('=')));
    let word = if last { words.next_back() } else { words.next() }?;
    Some(word.split_once('=').map(|(_, value)| value).unwrap_or(""))
}

/// The session config's item.
fn conf_item(stage: &Path) -> Item {
    let files = CONF_FILES.iter().filter(|name| stage.join(name).is_file()).count();
    match kill_switches(stage) {
        Err(why) => Item::new("conf", State::Unknown, why),
        Ok(off) if off.is_empty() => Item::new(
            "conf",
            State::Applied,
            format!("no kill-switch in {files} xnuhost.conf file(s) (boot-args, boot-args-add)"),
        ),
        Ok(off) => {
            let names = off.iter().map(|(n, f)| format!("{n}=0 in {f}")).collect::<Vec<_>>().join(", ");
            Item::new("conf", State::Missing, format!("kill-switch: {names}"))
        }
    }
}

/// The newest session log under `STAGE/session/`: the newest of the `xnuhost*.log` files (the kernel's console, where
/// the evidence lines are), else the newest `*.log` there. None when there is none.
fn newest_session_log(stage: &Path) -> Option<PathBuf> {
    let dir = stage.join("session");
    let mut best: Option<(bool, (i64, i64), String, PathBuf)> = None;
    for entry in std::fs::read_dir(&dir).ok()?.flatten() {
        let name = entry.file_name().to_string_lossy().into_owned();
        if !name.ends_with(".log") {
            continue;
        }
        let Ok(meta) = entry.metadata() else { continue };
        if !meta.is_file() {
            continue;
        }
        let rank = (name.starts_with("xnuhost"), (meta.mtime(), meta.mtime_nsec()));
        let better = match &best {
            None => true,
            Some((xnuhost, when, was, _)) => rank > (*xnuhost, *when) || (rank == (*xnuhost, *when) && name < *was),
        };
        if better {
            best = Some((rank.0, rank.1, name, entry.path()));
        }
    }
    best.map(|(_, _, _, path)| path)
}

/// The boot's evidence in the newest session log.
fn boot_item(stage: &Path) -> Item {
    let Some(path) = newest_session_log(stage) else {
        return Item::new("boot", State::Unknown, "no session log under session/");
    };
    let name = path.strip_prefix(stage).unwrap_or(&path).to_string_lossy().into_owned();
    let needles: Vec<&[u8]> = BOOT_LINES.iter().map(|(_, text)| text.as_bytes()).collect();
    let seen = match scan_lines(&path, &needles) {
        Ok(seen) => seen,
        Err(why) => return Item::new("boot", State::Unknown, why),
    };
    let names: Vec<&str> = BOOT_LINES.iter().zip(&seen).filter(|(_, s)| **s).map(|((n, _), _)| *n).collect();
    // the FairPlay bridge's own line is what says the kernel piece ran
    if seen[0] {
        Item::new("boot", State::Applied, format!("{name}: {}", names.join(", ")))
    } else if names.is_empty() {
        Item::new("boot", State::Missing, format!("{name} has none of the three lines"))
    } else {
        Item::new("boot", State::Missing, format!("{name}: {} (no fairplay line)", names.join(", ")))
    }
}

/// Every item of the staged set, in [`IDS`]' order. Err: the stage cannot be read.
pub fn scan(stage: &Path) -> Result<Vec<Item>, String> {
    if !stage.is_dir() {
        return Err(format!("{}: not a folder", stage.display()));
    }
    std::fs::read_dir(stage).map_err(|e| format!("{}: {e}", stage.display()))?;
    let image = stage.join("image");
    let manifest = json::load(image.join("manifest.json")).ok();
    let build = manifest.as_ref().and_then(|m| m.get("build")).and_then(Value::as_str).map(str::to_string);

    let mut items = Vec::with_capacity(IDS.len());
    // kernel, and the four boot-arg literals in its bytes
    let kernel = image.join("kernel.kc");
    let kernel_meta = std::fs::metadata(&kernel).ok().filter(|m| m.is_file());
    items.push(match kernel_meta.as_ref() {
        Some(meta) => Item::new("kernel", State::Applied, format!("image/kernel.kc, {} bytes", meta.len())),
        None => Item::new("kernel", State::Missing, "image/kernel.kc is not staged (or is not a file)"),
    });
    let scanned = match &kernel_meta {
        Some(_) => {
            let needles: Vec<&[u8]> = KERNEL_ARGS.iter().map(|(_, arg)| arg.as_bytes()).collect();
            scan_file(&kernel, &needles)
        }
        None => Err("no image/kernel.kc to scan".to_string()),
    };
    for (id, arg) in KERNEL_ARGS {
        items.push(match &scanned {
            Ok(found) => {
                let i = KERNEL_ARGS.iter().position(|(other, _)| *other == id).unwrap_or(0);
                if found[i] {
                    Item::new(id, State::Applied, format!("the kernel image names {arg}"))
                } else {
                    Item::new(id, State::Missing, format!("the kernel image does not name {arg}"))
                }
            }
            Err(why) => Item::new(id, State::Unknown, why),
        });
    }

    // the boot add-on in play, and what it carries
    let play = in_play(stage, build.as_deref());
    items.push(match &play {
        InPlay::Some(addon) => Item::new(
            "addon",
            State::Applied,
            format!("{}, {} bytes, {} members", addon.at, addon.bytes, addon.files.len()),
        ),
        InPlay::None(why) => Item::new("addon", State::Missing, why.clone()),
        InPlay::Broken(why) => Item::new("addon", State::Unknown, why.clone()),
    });
    let trust = owner_trust(stage);
    for (id, path) in SHIMS {
        items.push(shim_item(id, path, &play, trust.as_ref()));
    }
    let service = service_files();
    items.push(match &play {
        InPlay::None(why) | InPlay::Broken(why) => Item::new("sapd-service", State::Unknown, why.clone()),
        InPlay::Some(addon) => {
            let absent: Vec<&str> = service.iter().map(|p| p.as_str()).filter(|p| !service_member(&play, p)).collect();
            if absent.is_empty() {
                Item::new("sapd-service", State::Applied, format!("{} carries the four sapd service files", addon.at))
            } else {
                Item::new("sapd-service", State::Missing, format!("not in {}: {}", addon.at, absent.join(", ")))
            }
        }
    });
    items.push(match &play {
        InPlay::None(why) | InPlay::Broken(why) => Item::new("sapd-mescal", State::Unknown, why.clone()),
        InPlay::Some(addon) => {
            let mescal = play.member(MESCAL).is_some();
            let store = play.member(STORE).is_some();
            if mescal && store {
                Item::new("sapd-mescal", State::Applied, format!("{MESCAL} and {STORE} are in {}", addon.at))
            } else {
                let mut absent: Vec<String> = Vec::new();
                if !mescal {
                    absent.push(MESCAL.to_string());
                }
                if !store {
                    absent.push(STORE.to_string());
                    if play.member(STORE_IN_SEED).is_some() {
                        absent.push(format!("(the store library is only at {STORE_IN_SEED})"));
                    }
                }
                Item::new("sapd-mescal", State::Missing, format!("not in {}: {}", addon.at, absent.join(", ")))
            }
        }
    });
    items.push(match &play {
        InPlay::None(why) | InPlay::Broken(why) => Item::new("sapd-assets", State::Unknown, why.clone()),
        InPlay::Some(addon) => {
            if !service.iter().all(|p| service_member(&play, p)) {
                Item::new("sapd-assets", State::Unknown, "the sapd service is not in the add-on")
            } else {
                let wanted: Vec<String> = oneios_sapd::ASSET_NAMES
                    .iter()
                    .map(|name| format!("oneios/sapd/{}/{name}", oneios_sapd::SAPD_ASSETS_DIR))
                    .collect();
                let absent: Vec<&str> =
                    wanted.iter().map(|p| p.as_str()).filter(|p| play.member(p).is_none()).collect();
                if absent.is_empty() {
                    Item::new("sapd-assets", State::Applied, format!("the four Apple asset files are in {}", addon.at))
                } else {
                    Item::new("sapd-assets", State::Missing, format!("not in {}: {}", addon.at, absent.join(", ")))
                }
            }
        }
    });

    items.push(corefp_item(stage, manifest.as_ref()));
    items.push(conf_item(stage));
    items.push(boot_item(stage));
    debug_assert_eq!(items.iter().map(|i| i.id).collect::<Vec<_>>(), IDS);
    Ok(items)
}

/// The lines of a report: one per item, then the summary.
pub fn lines(items: &[Item]) -> Vec<String> {
    let mut out: Vec<String> = items
        .iter()
        .map(|item| {
            if item.detail.is_empty() {
                format!("@@PATCH {} {}", item.id, item.state)
            } else {
                format!("@@PATCH {} {} {}", item.id, item.state, item.detail)
            }
        })
        .collect();
    let count = |state: State| items.iter().filter(|i| i.state == state).count();
    out.push(format!(
        "@@PATCHES done: {} items, {} applied, {} missing, {} unknown",
        items.len(),
        count(State::Applied),
        count(State::Missing),
        count(State::Unknown)
    ));
    out
}

const USAGE: &str = "usage: oneios-tool image patches [--stage DIR]
  whether the FairPlay / Apple ID / SAPD pieces are applied to the staged set (default stage /data/local/tmp/oneios):
  one `@@PATCH <id> <applied|missing|unknown> <detail>` line per item, then
  `@@PATCHES done: N items, A applied, M missing, U unknown`; `@@PATCHES error: WHY` (exit 1) for an unreadable stage.
  Reads only: nothing is written, no network. Exit 3 for a wrong command line.";

/// `oneios-tool image patches [--stage DIR]` (the app's status screen). 0 the report; 1 an unreadable stage; 3 a
/// wrong command line.
pub fn patches_cmd(args: &[String]) -> i32 {
    let mut stage: Option<String> = None;
    let mut it = args.iter();
    while let Some(arg) = it.next() {
        match arg.as_str() {
            "--stage" => match it.next() {
                Some(value) => stage = Some(value.clone()),
                None => {
                    eprintln!("{USAGE}");
                    return 3;
                }
            },
            "-h" | "--help" => {
                println!("{USAGE}");
                return 0;
            }
            other => match other.strip_prefix("--stage=") {
                Some(value) if !value.is_empty() => stage = Some(value.to_string()),
                _ => {
                    eprintln!("{USAGE}");
                    return 3;
                }
            },
        }
    }
    let stage = stage.unwrap_or_else(|| DEFAULT_STAGE.to_string());
    match scan(Path::new(&stage)) {
        Ok(items) => {
            for line in lines(&items) {
                println!("{line}");
            }
            0
        }
        Err(why) => {
            println!("@@PATCHES error: {}", clean(&why));
            1
        }
    }
}

#[cfg(test)]
#[path = "patches_tests.rs"]
mod tests;
