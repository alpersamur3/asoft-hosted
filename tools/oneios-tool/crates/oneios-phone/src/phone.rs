//! `oneios-tool phone`: the adb workflow of docs/building.md section 6 ("Test cycle on the phone").
//! `stage` and `sums` are scripts/phone/stage.sh, command for command.

use crate::adb::{last_lines, plain, Adb, BUSYBOX, STAGE};
use crate::sparse;
use anyhow::{anyhow, bail, Context, Result};
use oneios_common::json;
use std::collections::BTreeMap;
use std::fs;
use std::io::IsTerminal;
use std::time::{Duration, Instant};

/// Where `adb push` puts the files before root's script takes them (stage.sh's TMP).
const TMP: &str = "/data/local/tmp/oneios-stage-tmp";
pub const APP_ID: &str = "com.fahadali.oneos";
const ROOT_SH: &str = "/data/local/tmp/oneios/bin/oneios_root.sh";

/// The phone's clock, in seconds.
pub fn phone_epoch(adb: &Adb) -> Result<u64> {
    let r = adb.shell("date +%s")?;
    r.out.trim().parse().map_err(|_| anyhow!("the phone's `date +%s` gave \"{}\"", r.out.trim()))
}

/// `versionCode=N` and `versionName=X` of the installed app (`dumpsys package`), if it is installed.
pub fn installed_app(adb: &Adb, id: &str) -> Result<Option<(u64, String)>> {
    plain(id, "the application id")?;
    let r = adb.shell(&format!("dumpsys package {id}"))?;
    let field = |key: &str| -> Option<String> {
        r.out
            .lines()
            .find_map(|line| line.split_whitespace().find_map(|word| word.strip_prefix(key).map(str::to_string)))
    };
    Ok(match (field("versionCode=").and_then(|v| v.parse().ok()), field("versionName=")) {
        (Some(code), name) => Some((code, name.unwrap_or_default())),
        _ => None,
    })
}

// ---------------------------------------------------------------- status

/// The lines of `oneios_root.sh status` (`@@RESULT ...`), read only.
pub fn root_status(adb: &Adb) -> Result<Vec<String>> {
    let out = adb.root_ok(&format!("sh {ROOT_SH} status\n"), "oneios_root.sh status")?;
    Ok(out.lines().map(str::to_string).collect())
}

pub fn status(adb: &Adb) -> Result<()> {
    println!("phone: {}", adb.serial);
    adb.need_root()?;
    println!("root: yes");
    // the phone xnuhost will find at its start (runtime/bridges/hw/host_device.rs's table): getprop and two sysfs files
    println!("{}", crate::host::line(&crate::host::read(adb)?));
    match installed_app(adb, APP_ID)? {
        Some((code, name)) => println!("app: {APP_ID} {name} (versionCode {code})"),
        None => println!("app: {APP_ID} is not installed"),
    }
    // The session pid file survives a successful return; do not fall back to it for a live-process report.
    let probe = adb.root(&format!(
        "printf '@@STANDALONE %s\\n' \"$(getprop ro.oneios.treble.standalone 2>/dev/null)\"; \
         printf '@@SLOT %s\\n' \"$(getprop ro.boot.slot_suffix 2>/dev/null)\"; \
         printf '@@ROOTSH %s\\n' \"$(if [ -f {ROOT_SH} ]; then echo 1; else echo 0; fi)\"; \
         printf '@@XPID %s\\n' \"$(pidof xnuhost 2>/dev/null)\"; \
         printf '@@SLOG %s\\n' \"$(stat -c '%s %Y' {STAGE}/session/xnuhost.log 2>/dev/null || true)\"; \
         printf '@@TLOG %s\\n' \"$(stat -c '%s %Y' {STAGE}/logs/xnuhost.log 2>/dev/null || true)\"; \
         printf '@@TINIT %s\\n' \"$(stat -c '%s %Y' {STAGE}/logs/treble-init.log 2>/dev/null || true)\"\n"
    ))?;
    let info = parse_layout_probe(&probe.out);
    if info.treble_standalone {
        let slot = if info.slot.is_empty() { "unknown" } else { &info.slot };
        println!("mode: treble-standalone (slot {slot})");
    } else if !info.slot.is_empty() && !info.has_root_sh {
        println!("mode: treble (slot {})", info.slot);
    }
    let session_open = adb.session_open()? || !info.xnuhost_pids.is_empty();
    println!("session: {}", if session_open { "open" } else { "none" });
    if !info.xnuhost_pids.is_empty() {
        println!("xnuhost: running (pid {})", info.xnuhost_pids);
    }
    // the boot screen's two files (the fork's feeder, oneos/interface.md section 4): one read, gone after a return
    let r = adb.root(&format!(
        "printf '@@P %s\\n' \"$(cat {STAGE}/control/bootui/progress 2>/dev/null)\"; printf '@@N %s\\n' \"$(cat {STAGE}/control/bootui/next 2>/dev/null)\"\n"
    ))?;
    println!("{}", bootui_line(&r.out));
    if info.has_root_sh {
        for line in root_status(adb)? {
            println!("{line}");
        }
    } else {
        println!("oneos: oneios_root.sh is not staged (Treble / standalone layout)");
        if let Some((bytes, mtime)) = info.treble_xnuhost_log {
            println!("log: logs/xnuhost.log ({bytes} bytes, changed {mtime})");
        } else if let Some((bytes, mtime)) = info.session_xnuhost_log {
            println!("log: session/xnuhost.log ({bytes} bytes, changed {mtime})");
        }
        if let Some((bytes, mtime)) = info.treble_init_log {
            println!("log: logs/treble-init.log ({bytes} bytes, changed {mtime})");
        }
    }
    Ok(())
}

#[derive(Debug, Default, PartialEq, Eq)]
struct LayoutProbe {
    treble_standalone: bool,
    slot: String,
    has_root_sh: bool,
    xnuhost_pids: String,
    session_xnuhost_log: Option<(u64, u64)>,
    treble_xnuhost_log: Option<(u64, u64)>,
    treble_init_log: Option<(u64, u64)>,
}

fn parse_stat_pair(s: &str) -> Option<(u64, u64)> {
    let mut parts = s.split_whitespace();
    let size = parts.next()?.parse().ok()?;
    let mtime = parts.next()?.parse().ok()?;
    Some((size, mtime))
}

fn parse_layout_probe(out: &str) -> LayoutProbe {
    let field = |tag: &str| out.lines().find_map(|l| l.strip_prefix(tag)).map(str::trim).unwrap_or("");
    let standalone = field("@@STANDALONE ");
    LayoutProbe {
        treble_standalone: standalone == "1" || standalone.eq_ignore_ascii_case("true"),
        slot: field("@@SLOT ").to_string(),
        has_root_sh: field("@@ROOTSH ") == "1",
        xnuhost_pids: field("@@XPID ").to_string(),
        session_xnuhost_log: parse_stat_pair(field("@@SLOG ")),
        treble_xnuhost_log: parse_stat_pair(field("@@TLOG ")),
        treble_init_log: parse_stat_pair(field("@@TINIT ")),
    }
}

/// `boot screen: ...` from `@@P <progress>` and `@@N <next>`: `progress` is `<step> <steps> <fraction>`, `next` the
/// next step's name (empty at the last step, after a panic, or when xnuhost ended).
pub fn bootui_line(out: &str) -> String {
    let field = |tag: &str| out.lines().find_map(|l| l.strip_prefix(tag)).map(str::trim).unwrap_or("");
    let (progress, next) = (field("@@P "), field("@@N "));
    let w: Vec<&str> = progress.split_whitespace().collect();
    let parsed = match w.as_slice() {
        [step, steps, frac] => match (step.parse::<u32>(), steps.parse::<u32>(), frac.parse::<f64>()) {
            (Ok(s), Ok(n), Ok(f)) if s >= 1 && s <= n && (0.0..=1.0).contains(&f) => Some((s, n, f)),
            _ => None,
        },
        _ => None,
    };
    match parsed {
        Some((s, n, f)) => format!(
            "boot screen: step {s} of {n}, {:.0}% (control/bootui/progress){}",
            f * 100.0,
            if next.is_empty() { String::new() } else { format!(", next: {next}") }
        ),
        None if progress.is_empty() => {
            "boot screen: no progress file (no session start, or the return removed it)".to_string()
        }
        None => format!("boot screen: control/bootui/progress is not `<step> <steps> <fraction>`: \"{progress}\""),
    }
}

#[cfg(test)]
mod bootui_tests {
    use super::bootui_line;

    #[test]
    fn a_step_and_the_next() {
        assert_eq!(
            bootui_line("@@P 7 12 0.235\n@@N Starting iOS's system services\n"),
            "boot screen: step 7 of 12, 24% (control/bootui/progress), next: Starting iOS's system services"
        );
    }

    #[test]
    fn the_last_step_has_no_next() {
        assert_eq!(
            bootui_line("@@P 12 12 1.000\n@@N \n"),
            "boot screen: step 12 of 12, 100% (control/bootui/progress)"
        );
    }

    #[test]
    fn no_file_and_a_bad_file() {
        assert!(bootui_line("@@P \n@@N \n").contains("no progress file"));
        assert!(bootui_line("").contains("no progress file"));
        assert!(bootui_line("@@P 13 12 0.5\n@@N x\n").contains("is not `<step> <steps> <fraction>`"));
        assert!(bootui_line("@@P 3 12\n@@N x\n").contains("is not"));
    }

    #[test]
    fn treble_layout_probe_parses() {
        let probe = super::parse_layout_probe(
            "@@STANDALONE 1\n@@SLOT _b\n@@ROOTSH 0\n@@XPID 1273 1275\n@@SLOG \n@@TLOG 1732835 1796069400\n@@TINIT 1714 1796067180\n",
        );
        assert!(probe.treble_standalone);
        assert_eq!(probe.slot, "_b");
        assert!(!probe.has_root_sh);
        assert_eq!(probe.xnuhost_pids, "1273 1275");
        assert_eq!(probe.session_xnuhost_log, None);
        assert_eq!(probe.treble_xnuhost_log, Some((1732835, 1796069400)));
        assert_eq!(probe.treble_init_log, Some((1714, 1796067180)));
    }
}

// ---------------------------------------------------------------- switch and return

/// Start a session as the app does: the root script's preflight, then the switch, detached.
pub fn switch(adb: &Adb, version_code: Option<u64>) -> Result<u64> {
    adb.need_root()?;
    adb.refuse_in_session()?;
    // before One UI is stopped: a set xnuhost would refuse ends the session seconds after the switch
    let n = image_check(adb)?;
    println!("image: manifest.json and the {n} files it lists agree");
    let code = match version_code {
        Some(code) => code,
        None => installed_app(adb, APP_ID)?
            .ok_or_else(|| anyhow!("{APP_ID} is not installed, so there is no versionCode to give the switch (install it: oneios-tool app install; or --version-code N)"))?
            .0,
    };
    let before = phone_epoch(adb)?;
    let r = adb.shell(&adb.root_cmd(&format!("{BUSYBOX} setsid sh {ROOT_SH} switch {code} 1")))?;
    let said = format!("{}{}", r.out, r.err);
    print!("{}", r.out);
    if let Some(why) =
        said.lines().find(|l| l.starts_with("@@REFUSED") || l.starts_with("@@ERROR") || l.starts_with("@@USAGE"))
    {
        bail!("the switch did not start: {why}");
    }
    if !said.lines().any(|l| l.trim() == "@@OK switch") {
        // setsid may have let adb go before the script answered: the switch's own log says whether it started
        let deadline = Instant::now() + Duration::from_secs(15);
        loop {
            let log = adb.root(&format!("grep epoch {STAGE}/switch.log | tail -n 1\n"))?;
            let epoch =
                log.out.split_whitespace().skip_while(|w| *w != "epoch").nth(1).and_then(|e| e.parse::<u64>().ok());
            if epoch.is_some_and(|e| e >= before) {
                break;
            }
            if Instant::now() > deadline {
                bail!("the switch gave no answer and switch.log has no new start line: {}", last_lines(&said, 3));
            }
            std::thread::sleep(Duration::from_secs(1));
        }
    }
    println!("switch started (versionCode {code}); One UI stops in about 40 s. Watch: oneios-tool phone log --follow --markers");
    Ok(code)
}

/// How a return ended.
pub enum Returned {
    /// No session was open: nothing was asked.
    Nothing,
    /// One UI's restore line came, after this many seconds.
    Restored(u64, String),
}

/// Ask the session to end (session/return.request, which the watcher sees within a second) and wait for One UI's
/// restore line in return.log.
pub fn return_to_one_ui(adb: &Adb, note: &str, timeout: u64) -> Result<Returned> {
    adb.need_root()?;
    if !adb.session_open()? {
        return Ok(Returned::Nothing);
    }
    let note: String = note.chars().filter(|c| c.is_ascii_alphanumeric() || " .:_-".contains(*c)).collect();
    // the log's length first: only what the return writes after it counts
    let size =
        adb.root_ok(&format!("stat -c %s {STAGE}/return.log 2>/dev/null || echo 0\n"), "reading return.log's size")?;
    let size: u64 = size.trim().parse().map_err(|_| anyhow!("return.log's size is \"{}\"", size.trim()))?;
    adb.root_ok(&format!("echo '{note}' > {STAGE}/session/return.request\n"), "writing session/return.request")?;
    eprintln!("return asked; waiting for One UI (about 45 s, at most {timeout} s)");
    let start = Instant::now();
    let mut dropped = 0;
    loop {
        std::thread::sleep(Duration::from_secs(2));
        let waited = start.elapsed().as_secs();
        match adb.root(&format!("tail -c +{} {STAGE}/return.log | grep 'One UI restored' | tail -n 1\n", size + 1)) {
            Ok(r) if r.ok() && !r.out.trim().is_empty() => {
                return Ok(Returned::Restored(waited, r.out.trim().to_string()))
            }
            Ok(r) if r.ok() || r.status == 1 => dropped = 0,
            // adb drops for a moment when the framework starts; a phone that restarted (the failsafe) stays away longer
            _ => dropped += 1,
        }
        if waited >= timeout {
            let tail = adb
                .root(&format!("tail -n 5 {STAGE}/return.log; cat {STAGE}/return.outcome\n"))
                .map(|r| r.out)
                .unwrap_or_default();
            bail!(
                "no restore line after {waited} s{}. return.log and return.outcome: {}",
                if dropped > 3 {
                    " and the phone does not answer on adb (a restart is the return's failsafe: wait for it, root it again)"
                } else {
                    ""
                },
                last_lines(&tail, 6)
            );
        }
    }
}

pub fn do_return(adb: &Adb, note: &str, timeout: u64) -> Result<()> {
    match return_to_one_ui(adb, note, timeout)? {
        Returned::Nothing => println!("no session is open: nothing to return from"),
        Returned::Restored(seconds, line) => println!("{line} ({seconds} s)"),
    }
    let outcome = adb.root(&format!("cat {STAGE}/return.outcome\n"))?;
    println!("return.outcome: {}", if outcome.out.trim().is_empty() { "none" } else { outcome.out.trim() });
    Ok(())
}

// ---------------------------------------------------------------- stage and sums (scripts/phone/stage.sh)

fn sha256_of(bytes: &[u8]) -> String {
    oneios_common::sha256_hex(bytes)
}

fn json_word(v: &serde_json::Value, key: &str) -> Result<String> {
    let word = match v.get(key) {
        Some(serde_json::Value::String(s)) => s.clone(),
        Some(serde_json::Value::Number(n)) => n.to_string(),
        _ => bail!("runtime.json has no \"{key}\""),
    };
    plain(&word, &format!("runtime.json's {key}"))?;
    Ok(word)
}

/// The script root runs for `stage runtime` (`asis`: each file's own size and SHA-256 instead of runtime.json's).
pub fn runtime_script(dir: &str, asis: bool) -> Result<String> {
    let raw = fs::read(format!("{dir}/runtime.json")).with_context(|| format!("{dir} has no runtime.json"))?;
    let j: serde_json::Value = serde_json::from_slice(&raw).with_context(|| format!("{dir}/runtime.json"))?;
    let mut files = vec![("runtime.json".to_string(), raw.len().to_string(), sha256_of(&raw), "0644".to_string())];
    for f in j.get("files").and_then(|f| f.as_array()).ok_or_else(|| anyhow!("runtime.json has no \"files\" list"))? {
        let path = json_word(f, "path")?;
        let (size, sha) = if asis {
            let bytes = fs::read(format!("{dir}/{path}")).with_context(|| format!("{dir}/{path}"))?;
            (bytes.len().to_string(), sha256_of(&bytes))
        } else {
            (json_word(f, "size")?, json_word(f, "sha256")?)
        };
        let mode = if f.get("mode").is_some() { json_word(f, "mode")? } else { "0644".to_string() };
        files.push((path, size, sha, mode));
    }
    let formats: Vec<String> = j
        .get("image_formats")
        .and_then(|f| f.as_array())
        .ok_or_else(|| anyhow!("runtime.json has no \"image_formats\" list"))?
        .iter()
        .map(|x| x.as_str().map(str::to_string).unwrap_or_else(|| x.to_string()))
        .collect();
    let formats = formats.join(",");
    plain(&formats, "runtime.json's image_formats")?;
    let placeholder = match j.get("placeholder") {
        None | Some(serde_json::Value::Null) | Some(serde_json::Value::Bool(false)) => 0,
        Some(serde_json::Value::Number(n)) if n.as_f64() == Some(0.0) => 0,
        Some(serde_json::Value::String(s)) if s.is_empty() => 0,
        _ => 1,
    };
    // The kernel's three facts (runtime.json's `kernel`: build id, SHA-256, xnu), or `none` for a runtime without
    // one: the fork's `finish runtime` takes them since 53abb04 (ten fields) and records them in runtime.conf.
    let (krb, ksha, kxnu) = match j.get("kernel") {
        Some(k @ serde_json::Value::Object(_)) => {
            (json_word(k, "build_id")?, json_word(k, "sha256")?, json_word(k, "xnu")?)
        }
        _ => ("none".to_string(), "none".to_string(), "none".to_string()),
    };
    let mut script = format!("set -e; R=\"sh {STAGE}/bin/oneios_root.sh\"\n$R begin runtime\n");
    for (path, size, sha, mode) in &files {
        script += &format!("$R receive runtime {path} {size} {sha} {mode} < {TMP}/{path}\n");
    }
    script += &format!(
        "$R finish runtime {} {} {} {} {formats} {placeholder} {krb} {ksha} {kxnu}\n",
        files.len(),
        json_word(&j, "version")?,
        json_word(&j, "session_abi")?,
        json_word(&j, "xnuhost")?
    );
    script += &format!("cat {STAGE}/runtime.conf; rm -rf {TMP}\n");
    Ok(script)
}

/// Every regular file below `dir`, relative, sorted (stage.sh's `find . -type f | sort`). A walk of a local
/// folder, never of the phone.
fn local_files(dir: &str) -> Result<Vec<String>> {
    fn walk(top: &str, rel: &str, out: &mut Vec<String>) -> Result<()> {
        let here = if rel.is_empty() { top.to_string() } else { format!("{top}/{rel}") };
        for entry in fs::read_dir(&here).with_context(|| here.clone())? {
            let entry = entry?;
            let name = entry.file_name().into_string().map_err(|n| anyhow!("{here}: the name {n:?} is not UTF-8"))?;
            let path = if rel.is_empty() { name } else { format!("{rel}/{name}") };
            let kind = entry.file_type()?;
            if kind.is_dir() {
                walk(top, &path, out)?;
            } else if kind.is_file() {
                out.push(path);
            }
        }
        Ok(())
    }
    let mut out = Vec::new();
    walk(dir, "", &mut out)?;
    out.sort();
    Ok(out)
}

/// The script root runs for `stage image`. With an image already staged (`image/` and `image.conf`): each file
/// replaces the staged one, and its lines in image.sha256 and image.ids are written again (image_replace_script,
/// unchanged). With none: the first import, through oneios_root.sh `begin/receive/finish image` (what the OneOS
/// app's import does), each pushed copy removed once it is received. Ported from YumikoHayamato/OneiOS 1fadd759.
pub fn image_script(dir: &str) -> Result<String> {
    let replace = image_replace_script(dir)?;
    // A folder of changed files only (kernel.kc and its hashes, the usual test boot) has no manifest.json: it can
    // still replace staged files, and only the phone knows whether a set is staged, so the import's refusal is
    // said there, not here.
    let import = match image_import_script(dir) {
        Ok(s) => s,
        Err(e) => {
            let why: String =
                format!("{e:#}").chars().filter(|c| c.is_ascii_alphanumeric() || " ._:/,-".contains(*c)).collect();
            format!("echo 'no image is staged, and this folder is not a whole image set to import: {why}'\nexit 1\n")
        }
    };
    Ok(format!(
        "cd {STAGE} || exit 1\nif [ -d image ] && [ -f image.conf ]; then\n(\n{replace})\nelse\n(\n{import})\nfi\n"
    ))
}

/// The first import of an image set: every file with its size and SHA-256 (manifest.json's; the manifest's own and
/// any file it does not list computed here), then `finish image FILES FORMAT VERSION BUILD` from the manifest
/// (oneios_root.sh's `receive <kind> <path> <bytes> <sha256> <mode>` and `finish image <files> <format> <version>
/// <build>`).
pub fn image_import_script(dir: &str) -> Result<String> {
    if !fs::metadata(dir).map(|m| m.is_dir()).unwrap_or(false) {
        bail!("no folder {dir}");
    }
    let raw = fs::read(format!("{dir}/manifest.json")).with_context(|| format!("{dir} has no manifest.json"))?;
    let m: serde_json::Value = serde_json::from_slice(&raw).with_context(|| format!("{dir}/manifest.json"))?;
    let word = |key: &str| -> Result<String> {
        let w = match m.get(key) {
            Some(serde_json::Value::String(s)) => s.clone(),
            Some(serde_json::Value::Number(n)) => n.to_string(),
            _ => bail!("manifest.json has no \"{key}\""),
        };
        plain(&w, &format!("manifest.json's {key}"))?;
        Ok(w)
    };
    let (format, version, build) = (word("format")?, word("version")?, word("build")?);
    if format.is_empty() || !format.bytes().all(|b| b.is_ascii_digit()) {
        bail!("manifest.json's format {format:?} is not a number (oneios_root.sh finish image)");
    }
    let mut listed = BTreeMap::new();
    for f in m.get("files").and_then(|f| f.as_array()).ok_or_else(|| anyhow!("manifest.json has no \"files\" list"))? {
        if let (Some(p), Some(s)) = (f.get("path").and_then(|p| p.as_str()), f.get("sha256").and_then(|s| s.as_str())) {
            listed.insert(p.to_string(), s.to_ascii_lowercase());
        }
    }
    let files = local_files(dir)?;
    let mut script = format!("set -e; R=\"sh {STAGE}/bin/oneios_root.sh\"\n$R begin image\n");
    for p in &files {
        plain(p, "the file name")?;
        let path = format!("{dir}/{p}");
        let size = fs::metadata(&path).with_context(|| path.clone())?.len();
        let sha = match listed.get(p) {
            Some(s) => s.clone(),
            None if p == "manifest.json" => sha256_of(&raw),
            None => oneios_common::sha256_file(&path)?.1,
        };
        script += &format!("$R receive image {p} {size} {sha} 0644 < {TMP}/{p}; rm -f {TMP}/{p}\n");
    }
    script += &format!("$R finish image {} {format} {version} {build}\n", files.len());
    script += &format!("cat {STAGE}/image.conf; rm -rf {TMP}\n");
    Ok(script)
}

/// Replacing the files of a staged image set (image_script).
fn image_replace_script(dir: &str) -> Result<String> {
    if !fs::metadata(dir).map(|m| m.is_dir()).unwrap_or(false) {
        bail!("no folder {dir}");
    }
    let mut script = format!("set -e; cd {STAGE}\n");
    for p in local_files(dir)? {
        plain(&p, "the file name")?;
        if SIDECARS.contains(&p.as_str()) || is_session_config(&p) || is_overlay_maybe_new(&p) {
            // a sidecar, session config, or a new overlay file may be new: make its folder, and add its lines to
            // the lists when missing (the fairplay/sapd patches add overlay/userland/corefp and friends that no
            // earlier staging has; xnuhost verifies only what it reads, so an unlisted overlay file is not a boot
            // problem — it just must get onto the phone)
            script += &format!("f=image/{p}\nmkdir -p \"$(dirname \"$f\")\"\n");
            script += &format!("cp {TMP}/{p} \"$f.part\" && chown root:root \"$f.part\" && chmod 0644 \"$f.part\" && mv -f \"$f.part\" \"$f\"\n");
            script += "s=$(sha256sum \"$f\" | cut -d' ' -f1); i=$(stat -c '%d:%i:%s:%Y' \"$f\")\n";
            script += &format!("awk -v p='{p}' -v s=\"$s\" '$2 == p {{ print s \"  \" p; d = 1; next }} {{ print }} END {{ if (!d) print s \"  \" p }}' image.sha256 > image.sha256.new && mv -f image.sha256.new image.sha256\n");
            script += &format!("awk -v p='{p}' -v i=\"$i\" '$2 == p {{ print i \" \" p; d = 1; next }} {{ print }} END {{ if (!d) print i \" \" p }}' image.ids > image.ids.new && mv -f image.ids.new image.ids\n");
            if SIDECARS.contains(&p.as_str()) {
                script += "echo \"staged $s  $f (a sidecar of the kernel collection)\"\n";
            } else {
                script += "echo \"staged $s  $f\"\n";
            }
            continue;
        }
        script += &format!("f=image/{p}; [ -f \"$f\" ] || {{ echo \"not staged: $f\"; exit 1; }}\n");
        script += &format!("cp {TMP}/{p} \"$f.part\" && chown root:root \"$f.part\" && chmod 0644 \"$f.part\" && mv -f \"$f.part\" \"$f\"\n");
        script += "s=$(sha256sum \"$f\" | cut -d' ' -f1); i=$(stat -c '%d:%i:%s:%Y' \"$f\")\n";
        script += &format!("awk -v p='{p}' -v s=\"$s\" '$2 == p {{ print s \"  \" p; next }} {{ print }}' image.sha256 > image.sha256.new && mv -f image.sha256.new image.sha256\n");
        script += &format!("awk -v p='{p}' -v i=\"$i\" '$2 == p {{ print i \" \" p; next }} {{ print }}' image.ids > image.ids.new && mv -f image.ids.new image.ids\n");
        script += "echo \"staged $s  $f\"\n";
    }
    script += &format!("chmod 0600 image.sha256 image.ids; sync; rm -rf {TMP}\n");
    Ok(script)
}

pub const SUMS_SCRIPT: &str = "cd /data/local/tmp/oneios && sha256sum image/kernel.kc image/kernel.kc.hashes image/manifest.json && { [ ! -f image/overlay/userland/xnuhost.conf ] || sha256sum image/overlay/userland/xnuhost.conf; } && { [ ! -f config/xnuhost.conf ] || sha256sum config/xnuhost.conf; } && grep ' data.seed$' image.sha256 && cat runtime.conf && cat runtime.sha256\n";

pub fn stage(adb: &Adb, kind: &str, dir: &str) -> Result<()> {
    let dir = dir.trim_end_matches('/');
    let script = match kind {
        "runtime" => runtime_script(dir, false)?,
        "runtime-asis" => runtime_script(dir, true)?,
        "image" => image_script(dir)?,
        _ => bail!("stage runtime|runtime-asis|image DIR"),
    };
    adb.need_root()?;
    adb.refuse_in_session()?;
    let r = adb.shell(&format!("rm -rf {TMP}"))?;
    if !r.ok() {
        bail!("cannot clear {TMP} on the phone: {}", last_lines(&r.err, 2));
    }
    adb.push(dir, TMP)?;
    let r = adb.root(&script)?;
    print!("{}", r.out);
    eprint!("{}", r.err);
    if !r.ok() {
        bail!("staging stopped on the phone with status {} (the files pushed are still in {TMP})", r.status);
    }
    if kind == "image" {
        // said now, not at the switch: the files staged may need a manifest of their own
        match image_check(adb) {
            Ok(n) => println!("image: manifest.json and the {n} files it lists agree"),
            Err(e) => eprintln!("warning: {e:#}"),
        }
    }
    Ok(())
}

/// The staged files' sha256 (stage.sh sums), as text. Unlike stage.sh's, it refuses while a session is open:
/// it reads the whole kernel collection, and only status, return and log run beside a session.
pub fn sums_text(adb: &Adb) -> Result<String> {
    adb.need_root()?;
    adb.refuse_in_session()?;
    adb.root_ok(SUMS_SCRIPT, "reading the staged sums")
}

// ---------------------------------------------------------------- the image set's manifest

/// `image.sha256`'s lines (`sha256  path`, paths under image/) as path -> sha256.
pub fn parse_image_sums(text: &str) -> BTreeMap<String, String> {
    text.lines()
        .filter_map(|line| line.split_once("  "))
        .map(|(sha, path)| (path.trim().trim_start_matches("./").to_string(), sha.trim().to_string()))
        .collect()
}

/// The staged set's own record: its manifest.json and image.sha256 (the sums `stage image` and the app write when
/// they stage a file). Read only, and cheap: nothing is hashed on the phone.
pub fn phone_image_record(adb: &Adb) -> Result<(json::Value, BTreeMap<String, String>)> {
    let text = adb.root_ok(&format!("cat {STAGE}/image/manifest.json\n"), "reading image/manifest.json")?;
    let manifest = json::parse(&text).map_err(|e| anyhow!("the phone's image/manifest.json: {e}"))?;
    let sums = adb.root_ok(&format!("cat {STAGE}/image.sha256\n"), "reading image.sha256")?;
    Ok((manifest, parse_image_sums(&sums)))
}

/// Read both rollback files and verify their bytes against the staged manifest.
pub fn pull_kernel(adb: &Adb, dir: &str) -> Result<()> {
    use std::path::Path;

    adb.need_root()?;
    adb.refuse_in_session()?;
    let (manifest, sums) = phone_image_record(adb)?;
    let entries = manifest_entries(&manifest)?;
    let files = ["kernel.kc", "kernel.kc.hashes"].map(|name| {
        entries
            .iter()
            .find(|(path, hash, size)| path == name && *size > 0 && sums.get(name) == Some(hash))
            .ok_or_else(|| anyhow!("the staged manifest and image.sha256 disagree or omit {name}"))
    });
    let [kernel, chunks] = files;
    let files = [kernel?, chunks?];
    let dir = Path::new(dir);
    fs::DirBuilder::new().create(dir).with_context(|| format!("creating new rollback directory {}", dir.display()))?;
    for (name, hash, size) in files {
        if let Err(error) = copy_staged_file(adb, dir, name, *size, hash) {
            for name in ["kernel.kc", "kernel.kc.hashes"] {
                let _ = fs::remove_file(dir.join(name));
            }
            let _ = fs::remove_dir(dir);
            return Err(error);
        }
    }
    println!("saved verified kernel rollback files to {}", dir.display());
    Ok(())
}

/// Copy a fixed image path and check its size and hash before using it for rollback.
fn copy_staged_file(adb: &Adb, dir: &std::path::Path, name: &str, size: u64, hash: &str) -> Result<()> {
    use std::io::Read;

    let path = dir.join(name);
    let mut output = fs::File::create_new(&path)?;
    let mut child = adb.exec_out(&adb.root_cmd(&format!("cat {STAGE}/image/{name}")))?;
    let copied =
        std::io::copy(&mut child.stdout.take().expect("piped stdout").take(size.saturating_add(1)), &mut output);
    if !child.wait()?.success() || copied? != size || hash_file(&path.to_string_lossy())?.1 != hash {
        bail!("the copied {name} does not match the staged size and SHA-256");
    }
    Ok(())
}

/// manifest.json's `files`: (path, sha256, size) of each entry.
pub fn manifest_entries(manifest: &json::Value) -> Result<Vec<(String, String, u64)>> {
    let files = manifest
        .get("files")
        .and_then(|f| f.as_list())
        .ok_or_else(|| anyhow!("manifest.json has no \"files\" list"))?;
    files
        .iter()
        .map(|f| {
            let path =
                f.get("path").and_then(|p| p.as_str()).ok_or_else(|| anyhow!("a manifest.json entry has no path"))?;
            let sha = f
                .get("sha256")
                .and_then(|s| s.as_str())
                .ok_or_else(|| anyhow!("manifest.json's {path} has no sha256"))?;
            Ok((path.to_string(), sha.to_string(), f.get("size").and_then(|s| s.as_u64()).unwrap_or(0)))
        })
        .collect()
}

/// Mutable session config paths inside `image/` that are never verified against `manifest.json` (both new manifests
/// that omit them and legacy manifests that still list `overlay/userland/xnuhost.conf`).
pub fn is_session_config(rel: &str) -> bool {
    matches!(rel, "xnuhost.conf" | "overlay/userland/xnuhost.conf")
}

/// An `overlay/` file that may be new: a patch (`oneios-tool image fairplay-patch`) legitimately adds a new
/// directory under the overlay (`overlay/userland/corefp/`) that no earlier staging has. The runtime hands the
/// whole `overlay/userland` tree to the guest, and xnuhost verifies only the files it reads (`imageset::listed`),
/// never the whole tree, so an unlisted overlay file is not a boot problem: it only must get onto the phone, like
/// a sidecar or session config (mkdir -p, and add its lines to image.sha256/image.ids when missing). Files of the
/// base set directly under `overlay/userland/` (owner-trust.json, boot-contract.json, ...) are not "new": they
/// must already be staged, as the test below asserts.
pub fn is_overlay_maybe_new(rel: &str) -> bool {
    let Some((area, _)) = rel.strip_prefix("overlay/userland/").and_then(|rest| rest.split_once('/')) else {
        return false;
    };
    matches!(area, "corefp" | "sapd" | "bin" | "addons" | "services.d" | "enabled")
}

/// The separate user/session config file in the phone's stage, outside `image/` and `manifest.json`
/// (`/data/local/tmp/oneios/config/xnuhost.conf`, visible to xnuhost as `/data/config/xnuhost.conf`).
pub const USER_CONF: &str = "config/xnuhost.conf";
/// Maximum size of a user `xnuhost.conf` written by `phone conf` (same 64 KiB cap as `oneios_root.sh`).
pub const USER_CONF_MAX: usize = 65536;

/// Where manifest.json and the staged files (image.sha256) disagree, one line each; `skip`: paths not to look at.
/// xnuhost refuses a set whose files are not the ones its manifest lists ("trust caches of /data/image: a file of
/// the image set is not the one manifest.json lists", phone 2026-11-12 23:04: a manifest of another set was staged,
/// and the session ended 2 s after One UI was stopped). Session config files (`xnuhost.conf`) are always skipped so
/// editing them never blocks a boot even on legacy manifests that still list `overlay/userland/xnuhost.conf`.
pub fn manifest_problems(
    manifest: &json::Value,
    sums: &BTreeMap<String, String>,
    skip: &[String],
) -> Result<Vec<String>> {
    let mut problems = Vec::new();
    for (path, sha, _) in manifest_entries(manifest)? {
        if skip.contains(&path) || is_session_config(&path) {
            continue;
        }
        match sums.get(&path) {
            None => {
                problems.push(format!("{path}: manifest.json lists it, image.sha256 has no staged file of that name"))
            }
            Some(staged) if *staged != sha => problems.push(format!(
                "{path}: manifest.json lists {}, the staged file is {}",
                &sha[..16.min(sha.len())],
                &staged[..16.min(staged.len())]
            )),
            Some(_) => {}
        }
    }
    Ok(problems)
}

fn checked_image_manifest(adb: &Adb) -> Result<json::Value> {
    let (manifest, sums) = phone_image_record(adb)?;
    let problems = manifest_problems(&manifest, &sums, &[])?;
    if !problems.is_empty() {
        bail!(
            "the staged image set's manifest.json does not list the staged files (xnuhost would refuse the set):\n  {}\nmake a manifest for the files you staged: oneios-tool phone manifest DIR --stage",
            problems.join("\n  ")
        );
    }
    Ok(manifest)
}

/// The check before a switch: the staged manifest.json lists the staged files. Err with every difference.
pub fn image_check(adb: &Adb) -> Result<usize> {
    Ok(manifest_entries(&checked_image_manifest(adb)?)?.into_iter().filter(|(p, _, _)| !is_session_config(p)).count())
}

/// Updates `manifest`'s `"files"` list with `(path, size, sha256)` entries from `updates`.
/// If `overlay/userland/xnuhost.conf` is in `updates` and missing from `manifest.json` (e.g. an image built with
/// v0.1.54), it is inserted in sorted path order so OneOS app `<= 0.5.104` (`oneios_root.sh` `manifest_refile`) can
/// edit switches again (issue #109). Image-root `xnuhost.conf` is never added.
pub fn apply_manifest_updates(manifest: &mut json::Value, updates: &[(&str, u64, &str)]) -> Vec<String> {
    let mut changed = Vec::new();
    if let Some(json::Value::List(files)) = manifest.get_mut("files") {
        for f in files.iter_mut() {
            let Some(path) = f.get("path").and_then(|p| p.as_str()).map(str::to_string) else { continue };
            let Some((_, size, sha)) = updates.iter().find(|(p, _, _)| *p == path) else { continue };
            if path == "xnuhost.conf" {
                continue;
            }
            if f.get("sha256").and_then(|s| s.as_str()) != Some(*sha)
                || f.get("size").and_then(|s| s.as_u64()) != Some(*size)
            {
                changed.push(format!("{path} {} ({size} bytes)", &sha[..16.min(sha.len())]));
            }
            f.set("sha256", json::Value::str(*sha));
            f.set("size", json::Value::Int(*size as i128));
        }
        let existing: std::collections::BTreeSet<String> =
            files.iter().filter_map(|f| f.get("path").and_then(|p| p.as_str()).map(str::to_string)).collect();
        for (path, size, sha) in updates {
            if existing.contains(*path)
                || *path == "xnuhost.conf"
                || (*path != "overlay/userland/xnuhost.conf" && !is_overlay_maybe_new(path))
            {
                continue;
            }
            let mut entry = json::Value::dict();
            entry.set("path", *path);
            entry.set("size", json::Value::Int(*size as i128));
            entry.set("sha256", json::Value::str(*sha));
            entry.set("role", "overlay");
            files.push(entry);
            changed.push(format!("{path} {} ({size} bytes)", &sha[..16.min(sha.len())]));
        }
        files.sort_by(|a, b| {
            a.get("path").and_then(json::Value::as_str).cmp(&b.get("path").and_then(json::Value::as_str))
        });
    }
    changed
}

/// The phone's manifest.json with the entries of DIR's files (at their paths in the set) set to those files'
/// SHA-256 and size. Every other entry must already list the staged file. DIR's own manifest.json is ignored.
pub fn manifest_for(adb: &Adb, dir: &str) -> Result<(String, Vec<String>)> {
    let (mut manifest, sums) = phone_image_record(adb)?;
    let local: Vec<String> = local_files(dir)?.into_iter().filter(|p| p != "manifest.json").collect();
    if local.is_empty() {
        bail!("{dir} has no file of the image set (kernel.kc, kernel.kc.hashes, ... at their paths)");
    }
    let listed: Vec<String> = manifest_entries(&manifest)?.into_iter().map(|e| e.0).collect();
    if let Some(p) = local.iter().find(|p| {
        !listed.contains(p) && !SIDECARS.contains(&p.as_str()) && !is_session_config(p) && !is_overlay_maybe_new(p)
    }) {
        bail!("{p} is not a file of the phone's image set (its manifest.json does not list it)");
    }
    let problems = manifest_problems(&manifest, &sums, &local)?;
    if !problems.is_empty() {
        bail!(
            "the phone's image set is not consistent apart from DIR's files; a new manifest would not fix it:\n  {}",
            problems.join("\n  ")
        );
    }
    let mut loaded: Vec<(String, u64, String)> = Vec::new();
    for path in &local {
        if SIDECARS.contains(&path.as_str()) || path == "xnuhost.conf" {
            continue;
        }
        let (bytes, sha) = hash_file(&format!("{dir}/{path}"))?;
        loaded.push((path.clone(), bytes, sha));
    }
    let refs: Vec<(&str, u64, &str)> = loaded.iter().map(|(p, sz, sha)| (p.as_str(), *sz, sha.as_str())).collect();
    let changed = apply_manifest_updates(&mut manifest, &refs);
    // The OS the staged files belong to: DIR's own manifest names it, and it is trusted only when every one of
    // DIR's files it lists has on disk the SHA-256 it records, and one of them is an OS image. Then each staged
    // file takes the set's whole entry, not only its size and hash: an OS image's entry names its APFS volumes,
    // and xnuhost tells the kernel which one to mount as root by that UUID (a 27.2.1 os.img with the 27.0.1
    // entry's volumes left the guest waiting for a disk that was not there, S24 Ultra, 2026-12-04 08:00).
    if let Some(own) = os_of_dir(dir, &refs) {
        adopt_entries(&mut manifest, &own, &refs);
        for key in OS_FIELDS {
            if let Some(value) = own.get(key) {
                manifest.set(key, value.clone());
            }
        }
    }
    Ok((json::dumps(&manifest, Some(2), false) + "\n", changed))
}

/// Every entry of the phone's manifest whose path is among `staged` becomes the set's own entry for it
/// (`own` lists it with the SHA-256 that is on disk); an entry the set does not list is left as it is.
fn adopt_entries(manifest: &mut json::Value, own: &json::Value, staged: &[(&str, u64, &str)]) {
    let Some(json::Value::List(entries)) = manifest.get_mut("files") else {
        return;
    };
    let listed: Vec<json::Value> =
        own.get("files").and_then(json::Value::as_list).map(|l| l.to_vec()).unwrap_or_default();
    for entry in entries.iter_mut() {
        let Some(path) = entry.get("path").and_then(json::Value::as_str) else {
            continue;
        };
        if staged.iter().any(|(p, _, _)| *p == path) {
            if let Some(replacement) = listed.iter().find(|e| e.get("path").and_then(json::Value::as_str) == Some(path))
            {
                *entry = replacement.clone();
            }
        }
    }
}

/// The fields of manifest.json that name the set's OS.
const OS_FIELDS: [&str; 4] = ["os", "version", "build", "device"];

/// A file's size and SHA-256, streamed in chunks so 10+ GiB OS images are never held in memory.
fn hash_file(path: &str) -> Result<(u64, String)> {
    oneios_common::sha256_file(path)
}

/// DIR's manifest.json when it describes DIR's files as they are on disk and at least one of them is an OS image
/// (`os`, `systemos`, `app`); otherwise None, and the phone's manifest keeps its own OS fields.
fn os_of_dir(dir: &str, staged: &[(&str, u64, &str)]) -> Option<json::Value> {
    let text = fs::read_to_string(format!("{dir}/manifest.json")).ok()?;
    let own = json::parse(&text).ok()?;
    let files = own.get("files")?.as_list()?;
    let mut matched_image = false;
    for (path, _, sha) in staged {
        let Some(entry) = files.iter().find(|f| f.get("path").and_then(json::Value::as_str) == Some(*path)) else {
            continue;
        };
        if entry.get("sha256").and_then(json::Value::as_str) != Some(*sha) {
            return None;
        }
        if entry.get("role").and_then(json::Value::as_str).is_some_and(|r| matches!(r, "os" | "systemos" | "app")) {
            matched_image = true;
        }
    }
    matched_image.then_some(own)
}

/// `phone manifest DIR`: write the manifest for DIR's files (to --out, or print it); with `stage`, stage DIR's
/// files and that manifest together.
pub fn manifest_cmd(adb: &Adb, dir: &str, out: Option<&str>, stage_too: bool) -> Result<()> {
    adb.need_root()?;
    adb.refuse_in_session()?;
    let dir = dir.trim_end_matches('/');
    let (text, changed) = manifest_for(adb, dir)?;
    eprintln!(
        "manifest.json: the phone's, {}",
        if changed.is_empty() {
            "no entry changed".to_string()
        } else {
            format!("new entries: {}", changed.join(", "))
        }
    );
    if let Some(path) = out {
        fs::write(path, &text).with_context(|| path.to_string())?;
        eprintln!("written: {path}");
    } else if !stage_too {
        print!("{text}");
    }
    if stage_too {
        let part = std::env::temp_dir().join(format!("oneios-manifest-stage-{}", std::process::id()));
        let _ = fs::remove_dir_all(&part);
        for p in local_files(dir)?.into_iter().filter(|p| p != "manifest.json") {
            let dst = part.join(&p);
            fs::create_dir_all(dst.parent().expect("a file's folder"))?;
            if fs::hard_link(format!("{dir}/{p}"), &dst).is_err() {
                fs::copy(format!("{dir}/{p}"), &dst).with_context(|| format!("{dir}/{p}"))?;
            }
        }
        fs::write(part.join("manifest.json"), &text)?;
        let r = stage(adb, "image", &part.display().to_string());
        let _ = fs::remove_dir_all(&part);
        r?;
        let n = image_check(adb)?;
        println!("image: manifest.json and the {n} files it lists agree");
    }
    Ok(())
}

// ---------------------------------------------------------------- the boot addon (hosted 0031, 0090)

/// The kernel collection's sidecars that may be staged beside the set although its manifest.json does not list them:
/// xnuhost reads `<kernel>.<suffix>` beside the kernel itself (docs/booter.md). Only the boot addon: what it carries
/// runs only with its CDHashes in owner-trust.json, which the manifest does list.
pub const SIDECARS: &[&str] = &["kernel.kc.gpuaddon"];

/// Save the exact sidecar and matching owner trust file for `phone manifest DIR --stage`.
pub fn addon_backup(adb: &Adb, dir: &str) -> Result<()> {
    use std::path::Path;

    const ADDON: &str = "kernel.kc.gpuaddon";
    const TRUST: &str = "overlay/userland/owner-trust.json";
    adb.need_root()?;
    adb.refuse_in_session()?;
    let (manifest, sums) = phone_image_record(adb)?;
    let entries = manifest_entries(&manifest)?;
    let (_, trust_hash, trust_size) = entries
        .iter()
        .find(|(path, hash, size)| path == TRUST && *size > 0 && sums.get(path) == Some(hash))
        .ok_or_else(|| anyhow!("the staged manifest and image.sha256 disagree or omit {TRUST}"))?;
    let metadata = adb.root_ok(
        &format!("set -e\ncd {STAGE}/image\nstat -c %s {ADDON}\nsha256sum {ADDON}\n"),
        "reading the staged addon size and hash",
    )?;
    let mut fields = metadata.split_whitespace();
    let size = fields
        .next()
        .and_then(|value| value.parse::<u64>().ok())
        .filter(|size| (8..=(64 << 20)).contains(size))
        .ok_or_else(|| anyhow!("the staged addon is empty or exceeds the sidecar size limit"))?;
    let hash = fields.next().ok_or_else(|| anyhow!("the staged addon SHA-256 is missing"))?;
    if entries.iter().any(|(path, expected, len)| path == ADDON && (expected != hash || *len != size))
        || sums.get(ADDON).is_some_and(|expected| expected != hash)
    {
        bail!("the staged addon does not match its recorded size and SHA-256");
    }

    let dir = Path::new(dir);
    fs::create_dir(dir).with_context(|| format!("creating new rollback directory {}", dir.display()))?;
    let result = (|| -> Result<()> {
        fs::create_dir_all(dir.join("overlay/userland"))?;
        copy_staged_file(adb, dir, ADDON, size, hash)?;
        copy_staged_file(adb, dir, TRUST, *trust_size, trust_hash)?;
        Ok(())
    })();
    if result.is_err() {
        let _ = fs::remove_dir_all(dir);
    }
    result?;
    println!("saved verified addon rollback files to {}", dir.display());
    Ok(())
}

/// The CDHashes of a `CDHASH NAME` list (`ios addon`'s OUTPUT.cdhashes; `image tweaks cdhash` lines too).
pub fn cdhash_list(text: &str) -> Result<Vec<String>> {
    let mut out = Vec::new();
    for line in text.lines().map(str::trim).filter(|l| !l.is_empty() && !l.starts_with('#')) {
        let word = line.split_whitespace().next().unwrap_or("").to_ascii_lowercase();
        if word.len() != 40 || !word.chars().all(|c| c.is_ascii_hexdigit()) {
            bail!("{line:?}: not a CDHash line (40 hex digits, then the name)");
        }
        out.push(word);
    }
    Ok(out)
}

/// owner-trust.json's text with `add` in its "cdhashes" list (sorted, each once; every other key kept), and how many
/// were new.
pub fn owner_trust_with(text: &str, add: &[String]) -> Result<(String, usize)> {
    let mut trust = json::parse(text).map_err(|e| anyhow!("owner-trust.json: {e}"))?;
    let mut all: Vec<String> = trust
        .get("cdhashes")
        .and_then(|c| c.as_list())
        .ok_or_else(|| anyhow!("owner-trust.json has no \"cdhashes\" list"))?
        .iter()
        .map(|v| {
            v.as_str()
                .map(str::to_ascii_lowercase)
                .ok_or_else(|| anyhow!("owner-trust.json: a CDHash that is not a string"))
        })
        .collect::<Result<_>>()?;
    let before = all.len();
    all.extend(add.iter().cloned());
    all.sort();
    all.dedup();
    let new = all.len() - before.min(all.len());
    trust.set("cdhashes", json::Value::List(all.into_iter().map(json::Value::str).collect()));
    Ok((json::dumps(&trust, Some(2), false) + "\n", new))
}

/// `phone addon FILE [--cdhashes LIST]`: the boot addon (`ios addon`'s) staged as image/kernel.kc.gpuaddon, with the
/// phone's overlay/userland/owner-trust.json plus the addon's CDHashes (LIST, default FILE.cdhashes) and a manifest
/// for both; the kernel writes the addon into the Data store at the next boot (hosted 0031, 0090).
pub fn addon_cmd(adb: &Adb, file: &str, cdhashes: Option<&str>) -> Result<()> {
    adb.need_root()?;
    adb.refuse_in_session()?;
    let blob = fs::read(file).with_context(|| file.to_string())?;
    if blob.get(..8) != Some(b"NGPUADD2".as_slice()) {
        bail!("{file}: not a boot addon (NGPUADD2): make one with oneios-tool ios addon");
    }
    if blob.len() > 64 << 20 {
        bail!("{file}: {} bytes, over xnuhost's 64 MiB limit for the sidecar", blob.len());
    }
    let list = cdhashes.map(str::to_string).unwrap_or_else(|| format!("{file}.cdhashes"));
    let add = cdhash_list(
        &fs::read_to_string(&list).with_context(|| format!("{list} (the addon's CDHashes: ios addon writes it)"))?,
    )?;
    let trust_path = "overlay/userland/owner-trust.json";
    let (manifest, _) = phone_image_record(adb)?;
    if !manifest_entries(&manifest)?.iter().any(|e| e.0 == trust_path) {
        bail!("the phone's image set lists no {trust_path}: the addon's code would not be trusted");
    }
    let text = adb.root_ok(&format!("cat {STAGE}/image/{trust_path}\n"), "reading the staged owner-trust.json")?;
    let (trust, new) = owner_trust_with(&text, &add)?;
    let part = std::env::temp_dir().join(format!("oneios-addon-stage-{}", std::process::id()));
    let _ = fs::remove_dir_all(&part);
    fs::create_dir_all(part.join("overlay/userland"))?;
    fs::write(part.join("kernel.kc.gpuaddon"), &blob)?;
    fs::write(part.join(trust_path), &trust)?;
    println!(
        "addon: {file} ({} bytes) as image/kernel.kc.gpuaddon; owner-trust.json: {} CDHashes of the addon, {new} new",
        blob.len(),
        add.len()
    );
    let r = manifest_cmd(adb, &part.display().to_string(), None, true);
    let _ = fs::remove_dir_all(&part);
    r
}

/// `phone addon --remove`: no boot addon at the next boot (the Data store keeps what an addon wrote, and the
/// kernel's unions go back to the seed's folders). owner-trust.json is left as it is.
pub fn addon_remove(adb: &Adb) -> Result<()> {
    adb.need_root()?;
    adb.refuse_in_session()?;
    let mut script = format!("set -e; cd {STAGE}\n");
    for p in SIDECARS {
        script += &format!(
            "if [ -f image/{p} ]; then rm -f image/{p}; echo \"removed image/{p}\"; else echo \"no image/{p}\"; fi\n"
        );
        script += &format!(
            "awk -v p='{p}' '$2 != p' image.sha256 > image.sha256.new && mv -f image.sha256.new image.sha256\n"
        );
        script += &format!("awk -v p='{p}' '$2 != p' image.ids > image.ids.new && mv -f image.ids.new image.ids\n");
    }
    script += "chmod 0600 image.sha256 image.ids; sync\n";
    print!("{}", adb.root_ok(&script, "removing the boot addon")?);
    let n = image_check(adb)?;
    println!("image: manifest.json and the {n} files it lists agree");
    Ok(())
}

// ---------------------------------------------------------------- separate user config (STAGE/config/xnuhost.conf)

/// The root script that installs `TMP/xnuhost.conf` as `STAGE/config/xnuhost.conf` without touching `image/`,
/// `manifest.json`, `image.sha256`, or `image.ids`.
pub fn user_conf_install_script() -> String {
    format!(
        "set -e; cd {STAGE}\n\
         mkdir -p config && chown root:root config && chmod 0700 config\n\
         cp {TMP}/xnuhost.conf {USER_CONF}.part && chown root:root {USER_CONF}.part && chmod 0644 {USER_CONF}.part\n\
         mv -f {USER_CONF}.part {USER_CONF}\n\
         s=$(sha256sum {USER_CONF} | cut -d' ' -f1)\n\
         sync; rm -rf {TMP}\n\
         echo \"staged $s  {USER_CONF}\"\n"
    )
}

/// Validates user `xnuhost.conf` text against the built-in switch catalog. Returns warnings; fails on errors unless
/// `force` is true (or if the text exceeds `USER_CONF_MAX`).
pub fn validate_user_conf(text: &str, force: bool) -> Result<Vec<String>> {
    if text.len() > USER_CONF_MAX {
        bail!("xnuhost.conf is {} bytes (limit: {USER_CONF_MAX} bytes)", text.len());
    }
    let cat = oneios_conf::catalog::Catalog::builtin();
    let parsed = oneios_conf::conf::parse(&cat, text);
    let warnings: Vec<String> = parsed.warnings.iter().map(|w| format!("line {}: {}", w.line, w.message)).collect();
    if !parsed.errors.is_empty() && !force {
        let errs: Vec<String> = parsed.errors.iter().map(|e| format!("  line {}: {}", e.line, e.message)).collect();
        bail!("xnuhost.conf has {} error(s) (pass --force to push anyway):\n{}", parsed.errors.len(), errs.join("\n"));
    }
    Ok(warnings)
}

fn push_user_conf_text(adb: &Adb, text: &str) -> Result<()> {
    adb.need_root()?;
    adb.refuse_in_session()?;
    let part = std::env::temp_dir().join(format!("oneios-phone-conf-{}", std::process::id()));
    let _ = fs::remove_dir_all(&part);
    fs::create_dir_all(&part)?;
    fs::write(part.join("xnuhost.conf"), text.as_bytes())?;
    let r = adb.shell(&format!("rm -rf {TMP}"))?;
    if !r.ok() {
        let _ = fs::remove_dir_all(&part);
        bail!("cannot clear {TMP} on the phone: {}", last_lines(&r.err, 2));
    }
    let pushed = adb.push(&part.display().to_string(), TMP);
    let _ = fs::remove_dir_all(&part);
    pushed?;
    let r = adb.root(&user_conf_install_script())?;
    print!("{}", r.out);
    eprint!("{}", r.err);
    if !r.ok() {
        bail!("staging {USER_CONF} stopped on the phone with status {}", r.status);
    }
    Ok(())
}

/// `STAGE/config/xnuhost.conf` as text (None when there is none), for `phone identity` too.
pub fn read_user_conf(adb: &Adb) -> Result<Option<String>> {
    read_user_conf_text(adb)
}

fn read_user_conf_text(adb: &Adb) -> Result<Option<String>> {
    let r = adb.root(&format!("if [ -f {STAGE}/{USER_CONF} ]; then cat {STAGE}/{USER_CONF}; else exit 42; fi\n"))?;
    if r.ok() {
        Ok(Some(r.out))
    } else if r.status == 42 {
        Ok(None)
    } else {
        bail!("reading {USER_CONF}: {}", last_lines(&r.err, 2));
    }
}

/// `phone conf show`: prints `STAGE/config/xnuhost.conf` (read-only, works beside an open session) and notes any
/// legacy image-bundled `xnuhost.conf` files that act as lower-precedence defaults.
pub fn conf_show(adb: &Adb) -> Result<()> {
    adb.need_root()?;
    match read_user_conf_text(adb)? {
        Some(text) => {
            println!("# {STAGE}/{USER_CONF}");
            print!("{text}");
            if !text.is_empty() && !text.ends_with('\n') {
                println!();
            }
        }
        None => println!("# {STAGE}/{USER_CONF} (not set; using image/host defaults)"),
    }
    let legacy = adb.root(&format!(
        "for f in image/xnuhost.conf image/overlay/userland/xnuhost.conf; do [ -f {STAGE}/$f ] && echo \"$f\"; done\n"
    ))?;
    let present: Vec<&str> = legacy.out.lines().map(str::trim).filter(|l| !l.is_empty()).collect();
    if !present.is_empty() {
        eprintln!("image defaults present (lower precedence than {USER_CONF}): {}", present.join(", "));
    }
    Ok(())
}

/// `phone conf push FILE [--force]`: validates and stages `FILE` to `STAGE/config/xnuhost.conf` without touching
/// `manifest.json` or `image/`.
pub fn conf_push(adb: &Adb, file: &str, force: bool) -> Result<()> {
    let text = fs::read_to_string(file).with_context(|| file.to_string())?;
    for w in validate_user_conf(&text, force)? {
        eprintln!("warning: {w}");
    }
    push_user_conf_text(adb, &text)
}

/// `phone conf set NAME=VALUE...` / `phone conf unset NAME...`: updates `STAGE/config/xnuhost.conf` in place without
/// touching `manifest.json` or `image/`.
pub fn conf_edit(adb: &Adb, changes: &[oneios_conf::conf::Change]) -> Result<()> {
    adb.need_root()?;
    adb.refuse_in_session()?;
    let current = read_user_conf_text(adb)?.unwrap_or_default();
    let cat = oneios_conf::catalog::Catalog::builtin();
    let next = oneios_conf::conf::edit(&cat, &current, changes).map_err(|e| anyhow!("{e}"))?;
    if next == current && !current.is_empty() {
        println!("{USER_CONF}: unchanged");
        return Ok(());
    }
    push_user_conf_text(adb, &next)
}

/// `phone conf clear`: removes `STAGE/config/xnuhost.conf` so defaults apply on the next boot.
pub fn conf_clear(adb: &Adb) -> Result<()> {
    adb.need_root()?;
    adb.refuse_in_session()?;
    let script = format!(
        "set -e; cd {STAGE}\n\
         if [ -f {USER_CONF} ]; then rm -f {USER_CONF}; sync; echo \"removed {USER_CONF}\"; else echo \"no {USER_CONF}\"; fi\n"
    );
    print!("{}", adb.root_ok(&script, "clearing config/xnuhost.conf")?);
    Ok(())
}

/// Configure a repair on the next boot. The kernel and iOS do the staging and registration.
pub fn system_apps(adb: &Adb, command: crate::SystemAppsCommand) -> Result<()> {
    use crate::SystemAppsCommand::*;

    const STAGE: &str = "oneios-app-stage";
    adb.need_root()?;
    adb.refuse_in_session()?;

    if matches!(command, Clear) {
        let current = read_user_conf_text(adb)?.unwrap_or_default();
        let parsed = oneios_conf::conf::parse(&oneios_conf::catalog::Catalog::builtin(), &current);
        if parsed.boot_args_add.iter().any(|(name, _)| name == STAGE) {
            conf_edit(adb, &[(STAGE.to_owned(), None)])?;
        } else {
            println!("No system app request is set.");
        }
        return Ok(());
    }

    let manifest = checked_image_manifest(adb)?;
    let (_, hash, _) = manifest_entries(&manifest)?
        .into_iter()
        .find(|(p, _, _)| p == "os.img")
        .ok_or_else(|| anyhow!("the staged image has no os.img entry"))?;
    if hash.len() != 64 || !hash.bytes().all(|b| b.is_ascii_hexdigit()) {
        bail!("the staged OS has an invalid SHA-256");
    }
    let (mode, action) =
        if matches!(command, PrepareUpgrade) { ("1", "Upgrade preparation") } else { ("2", "Registration rebuild") };
    conf_edit(adb, &[(STAGE.to_owned(), Some(mode.to_owned()))])?;
    println!("{action} queued for OS {}. Requires hosted patch 0123. Switch to iOS to apply, then clear the request in One UI.", &hash[..12]);
    Ok(())
}

// ---------------------------------------------------------------- sparse-write (pull-data: pull.rs)

fn progress_line(start: Instant, last: &mut Instant, size: u64, data: u64, total: Option<u64>) {
    if last.elapsed() < Duration::from_secs(2) {
        return;
    }
    *last = Instant::now();
    let gib = |n: u64| n as f64 / (1u64 << 30) as f64;
    let of = total.map(|t| format!(" of {:.1}", gib(t))).unwrap_or_default();
    let end = if std::io::stderr().is_terminal() { "\r" } else { "\n" };
    eprint!("{:.1}{of} GiB read, {:.2} GiB of data, {} s{end}", gib(size), gib(data), start.elapsed().as_secs());
}

/// `phone sparse-write OUT`: stdin to OUT, zero runs as holes.
pub fn sparse_write(out: &str, gunzip: bool, expect: Option<u64>) -> Result<()> {
    let file = fs::File::create(out).with_context(|| out.to_string())?;
    let stdin = std::io::stdin().lock();
    let (start, mut last) = (Instant::now(), Instant::now());
    let show = |size, data| progress_line(start, &mut last, size, data, expect);
    let w = if gunzip {
        sparse::copy(flate2::read::MultiGzDecoder::new(stdin), &file, show)?
    } else {
        sparse::copy(stdin, &file, show)?
    };
    println!("{out}: {} bytes, {} of them written ({} s)", w.size, w.data, start.elapsed().as_secs());
    if let Some(expect) = expect.filter(|e| *e != w.size) {
        bail!("{out}: {} bytes came, {expect} were expected", w.size);
    }
    Ok(())
}

#[cfg(test)]
mod addon_tests {
    use super::{cdhash_list, image_import_script, image_replace_script, image_script, owner_trust_with};

    #[test]
    fn cdhash_lines_and_the_trust_file() {
        let a = "3927e183aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        let b = "0000000000000000000000000000000000000001";
        assert_eq!(
            cdhash_list(&format!("{a} camera/MediaCapture/H9ISP.mediacapture\n\n# x\n{} y\n", b.to_uppercase()))
                .unwrap(),
            [a, b]
        );
        assert!(cdhash_list("nothex camera\n").is_err());
        let (text, new) = owner_trust_with(
            &format!("{{\"cdhashes\": [\"{b}\"], \"files\": [], \"schema\": 1}}"),
            &[a.into(), b.into()],
        )
        .unwrap();
        assert_eq!(new, 1);
        assert_eq!(
            text,
            format!("{{\n  \"cdhashes\": [\n    \"{b}\",\n    \"{a}\"\n  ],\n  \"files\": [],\n  \"schema\": 1\n}}\n")
        );
        assert_eq!(owner_trust_with(&text, &[a.into()]).unwrap().1, 0);
        assert!(owner_trust_with("{\"files\": []}", &[]).is_err());
    }

    #[test]
    fn a_sidecar_may_be_staged_new() {
        let dir = std::env::temp_dir().join(format!("oneios-phone-sidecar-{}", std::process::id()));
        std::fs::create_dir_all(dir.join("overlay/userland")).unwrap();
        std::fs::write(dir.join("kernel.kc.gpuaddon"), b"NGPUADD2").unwrap();
        std::fs::write(dir.join("overlay/userland/owner-trust.json"), b"{}").unwrap();
        let s = image_replace_script(&dir.display().to_string()).unwrap();
        // the sidecar: no "not staged" refusal, its lines added when missing; every other file as before
        assert!(!s.contains("not staged: $f\"; exit 1; }\ncp /data/local/tmp/oneios-stage-tmp/kernel.kc.gpuaddon"));
        assert!(s.contains("f=image/kernel.kc.gpuaddon\n"));
        assert!(s.contains("END { if (!d) print s \"  \" p }"));
        assert!(s.contains(
            "f=image/overlay/userland/owner-trust.json; [ -f \"$f\" ] || { echo \"not staged: $f\"; exit 1; }"
        ));
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn optional_overlay_components_may_be_new() {
        use super::is_overlay_maybe_new;
        for path in [
            "overlay/userland/corefp/STAGED.txt",
            "overlay/userland/sapd/oneios/sapd/sapd-ios",
            "overlay/userland/bin/oneios-seed",
            "overlay/userland/bin/oneios-init",
            "overlay/userland/addons/Extensions/NativeAdrenoMetal",
            "overlay/userland/services.d/sapd.conf",
            "overlay/userland/enabled/sapd",
        ] {
            assert!(is_overlay_maybe_new(path), "{path}");
        }
        for path in ["overlay/userland/owner-trust.json", "overlay/userland/extra.txt", "overlay/other/file"] {
            assert!(!is_overlay_maybe_new(path), "{path}");
        }
    }

    #[test]
    fn the_first_import_of_an_image_set() {
        use sha2::{Digest, Sha256};
        let dir = std::env::temp_dir().join(format!("oneios-phone-import-{}", std::process::id()));
        std::fs::create_dir_all(dir.join("overlay/userland")).unwrap();
        std::fs::write(dir.join("kernel.kc"), b"KC").unwrap();
        std::fs::write(dir.join("overlay/userland/extra.txt"), b"hello").unwrap();
        let listed = "a".repeat(64);
        let manifest = format!(
            "{{\"format\": 3, \"version\": \"27.0.1\", \"build\": \"24A446\", \"files\": [{{\"path\": \"kernel.kc\", \"sha256\": \"{}\"}}]}}",
            listed.to_uppercase()
        );
        std::fs::write(dir.join("manifest.json"), &manifest).unwrap();
        let d = dir.display().to_string();
        let s = image_import_script(&d).unwrap();
        let tmp = "/data/local/tmp/oneios-stage-tmp";
        assert!(s.starts_with("set -e; R=\"sh /data/local/tmp/oneios/bin/oneios_root.sh\"\n$R begin image\n"), "{s}");
        // manifest.json's SHA-256 for the files it lists, the file's own for the manifest and the rest
        assert!(
            s.contains(&format!(
                "$R receive image kernel.kc 2 {listed} 0644 < {tmp}/kernel.kc; rm -f {tmp}/kernel.kc\n"
            )),
            "{s}"
        );
        let own = |b: &[u8]| oneios_common::hex(&Sha256::digest(b));
        assert!(
            s.contains(&format!(
                "$R receive image manifest.json {} {} 0644 <",
                manifest.len(),
                own(manifest.as_bytes())
            )),
            "{s}"
        );
        assert!(s.contains(&format!("$R receive image overlay/userland/extra.txt 5 {} 0644 <", own(b"hello"))), "{s}");
        assert!(s.contains("$R finish image 3 3 27.0.1 24A446\n"), "{s}");
        assert!(s.ends_with(&format!("cat /data/local/tmp/oneios/image.conf; rm -rf {tmp}\n")), "{s}");
        // the whole script: the replace path when a set is staged, the import when none is; the replace unchanged
        let whole = image_script(&d).unwrap();
        let replace = image_replace_script(&d).unwrap();
        assert!(
            whole.starts_with("cd /data/local/tmp/oneios || exit 1\nif [ -d image ] && [ -f image.conf ]; then\n(\n")
        );
        assert!(whole.contains(&format!("(\n{replace})\nelse\n(\n{s})\nfi\n")), "{whole}");
        assert!(replace.contains("f=image/kernel.kc; [ -f \"$f\" ] || { echo \"not staged: $f\"; exit 1; }"));
        // refusals: no manifest, a format that is not a number, a name with a space
        std::fs::write(
            dir.join("manifest.json"),
            "{\"format\": \"x\", \"version\": \"1\", \"build\": \"b\", \"files\": []}",
        )
        .unwrap();
        assert!(image_import_script(&d).is_err());
        std::fs::write(dir.join("manifest.json"), &manifest).unwrap();
        std::fs::write(dir.join("a b"), b"").unwrap();
        assert!(image_import_script(&d).is_err());
        std::fs::remove_file(dir.join("a b")).unwrap();
        std::fs::remove_file(dir.join("manifest.json")).unwrap();
        assert!(image_import_script(&d).is_err());
        // changed files only (no manifest.json): the replace path stays, the import is refused on the phone
        let (whole, replace) = (image_script(&d).unwrap(), image_replace_script(&d).unwrap());
        assert!(whole.contains(&format!("(\n{replace})\nelse\n(\necho 'no image is staged, and this folder is not a whole image set to import: ")), "{whole}");
        assert!(whole.ends_with("'\nexit 1\n)\nfi\n"), "{whole}");
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn manifest_problems_ignores_session_config_on_legacy_manifests() {
        use super::{is_session_config, manifest_problems, user_conf_install_script, validate_user_conf};
        use oneios_common::json;
        use std::collections::BTreeMap;

        assert!(is_session_config("xnuhost.conf"));
        assert!(is_session_config("overlay/userland/xnuhost.conf"));
        assert!(!is_session_config("overlay/userland/owner-trust.json"));

        let kc_sha = "a".repeat(64);
        let old_conf_sha = "b".repeat(64);
        let new_conf_sha = "c".repeat(64);
        let legacy = json::parse(&format!(
            "{{\"format\":1,\"files\":[\
              {{\"path\":\"kernel.kc\",\"size\":10,\"sha256\":\"{kc_sha}\"}},\
              {{\"path\":\"overlay/userland/xnuhost.conf\",\"size\":8,\"sha256\":\"{old_conf_sha}\"}}\
            ]}}"
        ))
        .unwrap();

        // Editing overlay/userland/xnuhost.conf produces no manifest problem on a legacy manifest.
        let mut sums = BTreeMap::new();
        sums.insert("kernel.kc".to_string(), kc_sha.clone());
        sums.insert("overlay/userland/xnuhost.conf".to_string(), new_conf_sha);
        assert!(manifest_problems(&legacy, &sums, &[]).unwrap().is_empty());

        // Removing overlay/userland/xnuhost.conf also produces no manifest problem.
        sums.remove("overlay/userland/xnuhost.conf");
        assert!(manifest_problems(&legacy, &sums, &[]).unwrap().is_empty());

        // Non-config tampering (kernel.kc) is still caught.
        sums.insert("kernel.kc".to_string(), "d".repeat(64));
        let probs = manifest_problems(&legacy, &sums, &[]).unwrap();
        assert_eq!(probs.len(), 1);
        assert!(probs[0].starts_with("kernel.kc:"), "{}", probs[0]);

        // Separate user config install script writes to STAGE/config/xnuhost.conf without touching manifest.json or image/.
        let script = user_conf_install_script();
        assert!(script.contains("config/xnuhost.conf"));
        assert!(!script.contains("manifest.json"));
        assert!(!script.contains("image.sha256"));
        assert!(!script.contains("image/"));

        // Validation accepts valid config, refuses bad values unless --force.
        assert!(validate_user_conf("pen=auto\nencoder=auto\n", false).is_ok());
        assert!(validate_user_conf("gpu-down=top\n", false).is_err());
        assert!(validate_user_conf("gpu-down=top\n", true).is_ok());

        // apply_manifest_updates repairs a v0.1.54 manifest missing overlay/userland/xnuhost.conf in sorted order,
        // updates it when already present, and never inserts root xnuhost.conf.
        let mut missing_conf = json::parse(&format!(
            "{{\"format\":1,\"files\":[\
              {{\"path\":\"kernel.kc\",\"size\":10,\"sha256\":\"{kc_sha}\"}},\
              {{\"path\":\"trust/static.trustcache\",\"size\":5,\"sha256\":\"{kc_sha}\"}}\
            ]}}"
        ))
        .unwrap();
        let conf_sha = "e".repeat(64);
        let changed = super::apply_manifest_updates(
            &mut missing_conf,
            &[("overlay/userland/xnuhost.conf", 12, &conf_sha), ("xnuhost.conf", 4, &conf_sha)],
        );
        assert_eq!(changed.len(), 1);
        let paths: Vec<&str> = missing_conf
            .get("files")
            .unwrap()
            .as_list()
            .unwrap()
            .iter()
            .map(|f| f.get("path").unwrap().as_str().unwrap())
            .collect();
        assert_eq!(paths, ["kernel.kc", "overlay/userland/xnuhost.conf", "trust/static.trustcache"]);
        let conf_entry = &missing_conf.get("files").unwrap().as_list().unwrap()[1];
        assert_eq!(conf_entry.get("role").and_then(json::Value::as_str), Some("overlay"));
        assert_eq!(conf_entry.get("size").and_then(json::Value::as_u64), Some(12));
        assert_eq!(conf_entry.get("sha256").and_then(json::Value::as_str), Some(conf_sha.as_str()));

        let mut helpers = json::parse("{\"files\":[]}").unwrap();
        let changed = super::apply_manifest_updates(
            &mut helpers,
            &[("overlay/userland/bin/oneios-seed", 69_728, &conf_sha), ("overlay/userland/extra.txt", 1, &conf_sha)],
        );
        assert_eq!(changed.len(), 1);
        let files = helpers.get("files").unwrap().as_list().unwrap();
        assert_eq!(files.len(), 1);
        assert_eq!(files[0].get("path").and_then(json::Value::as_str), Some("overlay/userland/bin/oneios-seed"));
        assert_eq!(files[0].get("role").and_then(json::Value::as_str), Some("overlay"));
    }

    /// The S24 Ultra's staging of iOS 27.2.1 (2026-12-04): the phone's manifest took the set's OS only from images
    /// that are on disk as the set's manifest records them.
    #[test]
    fn the_staged_set_names_the_os_only_when_its_images_match() {
        use super::os_of_dir;
        use oneios_common::json;
        let dir = std::env::temp_dir().join(format!("oneios-os-of-dir-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let (image, seed, hashes) = (b"an os image".to_vec(), b"a seed".to_vec(), b"the hash list".to_vec());
        for (name, data) in [("os.img", &image), ("data.seed", &seed), ("os.img.hashes", &hashes)] {
            std::fs::write(dir.join(name), data).unwrap();
        }
        let entry = |path: &str, role: &str, data: &[u8]| {
            format!(
                r#"{{"path": "{path}", "size": {}, "sha256": "{}", "role": "{role}"}}"#,
                data.len(),
                super::sha256_of(data)
            )
        };
        let own = format!(
            r#"{{"format": 1, "name": "oneios-image", "os": "iOS", "version": "27.2.1", "build": "24B156", "device": "iPhone18,2", "files": [{}, {}, {}]}}"#,
            entry("os.img", "os", &image),
            entry("os.img.hashes", "hashes", &hashes),
            entry("data.seed", "data-seed", &seed)
        );
        fn staged(dir: &std::path::Path, names: &[&str]) -> Vec<(String, u64, String)> {
            names
                .iter()
                .map(|n| {
                    let data = std::fs::read(dir.join(n)).unwrap();
                    let sha = super::sha256_of(&data);
                    (n.to_string(), data.len() as u64, sha)
                })
                .collect()
        }
        fn refs(v: &[(String, u64, String)]) -> Vec<(&str, u64, &str)> {
            v.iter().map(|(p, s, h)| (p.as_str(), *s, h.as_str())).collect()
        }
        let (d, at) = (dir.as_path(), dir.to_str().unwrap());
        let os = |names: &[&str]| os_of_dir(at, &refs(&staged(d, names)));

        // no manifest of its own: nothing is named
        assert!(os(&["os.img"]).is_none());
        std::fs::write(dir.join("manifest.json"), &own).unwrap();

        // the image as the set records it: the set's OS fields
        let named = os(&["os.img", "os.img.hashes", "data.seed"]).expect("the set's manifest");
        assert_eq!(named.get("version").and_then(json::Value::as_str), Some("27.2.1"));
        assert_eq!(named.get("build").and_then(json::Value::as_str), Some("24B156"));

        // only the seed and the hash list (no OS image): the phone's own OS fields stay
        assert!(os(&["data.seed", "os.img.hashes"]).is_none());

        // an image that differs from what the set's manifest records: nothing is named
        std::fs::write(dir.join("os.img"), b"another os image").unwrap();
        assert!(os(&["os.img", "data.seed"]).is_none());
        // a file the set's manifest does not list beside a matching image still names the set
        std::fs::write(dir.join("os.img"), &image).unwrap();
        std::fs::write(dir.join("kernel.kc"), b"kernel").unwrap();
        assert!(os(&["os.img", "kernel.kc"]).is_some());
        std::fs::remove_dir_all(&dir).unwrap();
    }

    /// A replaced file takes the set's whole entry (its APFS volumes with it); a file that is not staged keeps its own.
    #[test]
    fn a_staged_image_takes_the_whole_entry_of_its_set() {
        use super::adopt_entries;
        use oneios_common::json::{self, Value};
        let entry = |path: &str, uuid: &str| {
            let sha = "a".repeat(64);
            format!(
                r#"{{"path": "{path}", "size": 10, "sha256": "{sha}", "role": "os", "apfs": {{"volumes": [{{"uuid": "{uuid}"}}]}}}}"#
            )
        };
        let mut phone = json::parse(&format!(
            r#"{{"files": [{}, {{"path": "data.seed", "sha256": "{}"}}]}}"#,
            entry("os.img", "OLD-UUID"),
            "b".repeat(64)
        ))
        .unwrap();
        let own = json::parse(&format!(r#"{{"files": [{}]}}"#, entry("os.img", "NEW-UUID"))).unwrap();

        adopt_entries(&mut phone, &own, &[("os.img", 10, &"a".repeat(64))]);

        let files = phone.get("files").unwrap().as_list().unwrap();
        let volumes = files[0].get("apfs").and_then(|v| v.get("volumes")).and_then(Value::as_list).unwrap();
        assert_eq!(volumes[0].get("uuid").and_then(Value::as_str), Some("NEW-UUID"));
        assert_eq!(files[1].get("path").and_then(Value::as_str), Some("data.seed"));
        assert_eq!(files[1].get("sha256").and_then(Value::as_str), Some("b".repeat(64).as_str()));
        // a file the set does not list is left as it is
        adopt_entries(&mut phone, &own, &[("data.seed", 2, "bbbb")]);
        assert_eq!(phone.get("files").unwrap().as_list().unwrap().len(), 2);
        assert_eq!(
            phone.get("files").unwrap().as_list().unwrap()[1].get("sha256").and_then(Value::as_str),
            Some("b".repeat(64).as_str())
        );
    }
}
