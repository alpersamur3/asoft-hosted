//! `oneios-tool phone pull-log OUT_DIR`: iOS's own log of one boot, without copying the Data store (the owner,
//! 2026-11-22: "the data.img keeps getting pulled for logs which seems unrequired"). `pull-data` moves the whole store
//! (a 32 GiB sparse file, 1.7-2.8 GB written) to read a few hundred MB of log files. Here the runtime's own oneios-tool
//! (`STAGE/runtime/bin/oneios-tool`, aarch64 Android) reads the staged store on the phone (`ioslog show`, our APFS
//! reader: no mount), writes the boot's entries as text, busybox gzips it, and only that stream crosses adb. Then the
//! text gets `ioslog health`, `ioslog keyboard` and `ioslog haptics` here, beside it.
//!
//! Works beside an open session: the store is then being written, and `ioslog` reads its newest checkpoint that
//! passes the reader's checks (it says so); what iOS logged in the last seconds may not be in it yet.

use crate::adb::{plain, Adb, BUSYBOX, STAGE};
use crate::pull::ioslog_health;
use anyhow::{bail, Context, Result};
use std::io::Write;
use std::path::Path;
use std::time::Instant;

/// The text file, the keyboard and haptics reports, beside the health report (`pull::HEALTH_FILE`).
pub const TEXT_FILE: &str = "ioslog.txt";
pub const KEYBOARD_FILE: &str = "ioslog-keyboard.txt";
pub const HAPTICS_FILE: &str = "ioslog-haptics.txt";
/// What the phone says when the boot's text is empty; the store's boots table follows it (2026-11-23: a pull beside
/// an open session gave "20 bytes", an empty gzip, and nothing said why).
pub const EMPTY_SAID: &str = "pull-log: no entries of that boot in the store as read; its boots:";

/// The phone's side: refuse without a runtime tool or a store, write the boot's text, gzip it, print its size.
/// `tmp` is the text file's path on the phone (the `.gz` beside it is what is pulled).
pub fn phone_script(tool: &str, store: &str, tmp: &str, boot: &str) -> String {
    format!(
        "set -e\n\
         [ -x {tool} ] || {{ echo 'no {tool}: stage a runtime first (oneios-tool phone stage runtime DIR)'; exit 3; }}\n\
         [ -f {store} ] || {{ echo 'no {store}: no session has made a Data store yet'; exit 3; }}\n\
         mkdir -p {dir}\n\
         rm -f {tmp} {tmp}.gz\n\
         {tool} ioslog show {store} --boot {boot} -o {tmp}\n\
         [ -s {tmp} ] || {{ echo '{EMPTY_SAID}'; {tool} ioslog boots {store} || true; }}\n\
         {BUSYBOX} gzip -1 {tmp}\n\
         {BUSYBOX} stat -c %s {tmp}.gz\n",
        dir = Path::new(tmp).parent().map(|p| p.display().to_string()).unwrap_or_else(|| ".".into()),
    )
}

/// The phone's side for `--live` (and open-session fallback): gzip the live `oneios-oslog` stream
/// (`session/ioslog.log` or `logs/ioslog.log`) to `tmp_gz` without modifying the source, and print its size.
pub fn live_phone_script(live_path: &str, tmp_gz: &str) -> String {
    format!(
        "set -e\n\
         [ -s {live_path} ] || {{ echo 'no non-empty live ioslog at {live_path}'; exit 3; }}\n\
         mkdir -p {dir}\n\
         rm -f {tmp_gz}\n\
         {BUSYBOX} gzip -1 -c {live_path} > {tmp_gz}\n\
         {BUSYBOX} stat -c %s {tmp_gz}\n",
        dir = Path::new(tmp_gz).parent().map(|p| p.display().to_string()).unwrap_or_else(|| ".".into()),
    )
}

fn unpack_gz_from_phone(adb: &Adb, tmp_gz: &str, text: &Path, keep: bool, rm_also: Option<&str>) -> Result<u64> {
    let mut child = adb.exec_out(&adb.root_cmd(&format!("cat {tmp_gz}")))?;
    let from = child.stdout.take().expect("piped");
    let mut file = std::fs::File::create(text).with_context(|| text.display().to_string())?;
    let copied = std::io::copy(&mut flate2::read::MultiGzDecoder::new(from), &mut file);
    let status = child.wait().context("waiting for adb")?;
    let bytes = copied.with_context(|| format!("unpacking {tmp_gz} from the phone"))?;
    file.flush()?;
    if !status.success() {
        bail!("adb exec-out cat {tmp_gz} ended with {status}");
    }
    if !keep {
        let rm_cmd = match rm_also {
            Some(extra) => format!("rm -f {extra} {tmp_gz}\n"),
            None => format!("rm -f {tmp_gz}\n"),
        };
        let _ = adb.root(&rm_cmd);
    }
    Ok(bytes)
}

fn run_reports(text: &Path, out_dir: &Path) -> Result<()> {
    let source = text.display().to_string();
    ioslog_health(&source, out_dir)?;
    for (name, table, file) in [
        ("keyboard", oneios_ioslog::keyboard::KEYBOARD, KEYBOARD_FILE),
        ("haptics", oneios_ioslog::haptics::HAPTICS, HAPTICS_FILE),
    ] {
        let report = oneios_ioslog::health::read_with(table, &source, &Default::default(), "last", 3)
            .map_err(|e| anyhow::anyhow!("ioslog {name}: {e:#}"))?;
        let path = out_dir.join(file);
        std::fs::write(&path, report.text(oneios_ioslog::health::TOP, true))
            .with_context(|| path.display().to_string())?;
        println!("--- ioslog {name} {source}");
        print!("{}", report.text(oneios_ioslog::health::TOP, false));
        println!("{}: these lines, and under each kind its texts, every process and example lines", path.display());
    }
    Ok(())
}

fn pull_live_stream(adb: &Adb, text: &Path, tmp_gz: &str, keep: bool) -> Result<(u64, u64, String)> {
    let live_path = crate::log::resolve_path(adb, "ioslog")?;
    let started = Instant::now();
    let said = adb.root_ok(&live_phone_script(&live_path, tmp_gz), "gzipping live ioslog on the phone")?;
    let gz: u64 = said.lines().last().unwrap_or_default().trim().parse().unwrap_or(0);
    println!(
        "pull-log: gzipped live os_log stream ({live_path}): {gz} bytes ({:.1} s)",
        started.elapsed().as_secs_f64()
    );
    let pulled = Instant::now();
    let bytes = unpack_gz_from_phone(adb, tmp_gz, text, keep, None)?;
    if bytes > 0 {
        println!(
            "pull-log: {} ({bytes} bytes of live os_log text from {gz} over adb, {:.1} s; source: {live_path}){}",
            text.display(),
            pulled.elapsed().as_secs_f64(),
            if keep { format!("; kept on the phone: {tmp_gz}") } else { String::new() }
        );
    }
    Ok((bytes, gz, live_path))
}

pub fn pull_log(adb: &Adb, out_dir: &str, boot: &str, keep: bool, live: bool) -> Result<()> {
    adb.need_root()?;
    plain(boot, "--boot")?;
    let open = adb.session_open().unwrap_or(false);
    let tool = format!("{STAGE}/runtime/bin/oneios-tool");
    let store = format!("{STAGE}/data/data.img");
    let tmp = format!("{STAGE}/logs/pull-log.txt");
    let tmp_gz = format!("{tmp}.gz");
    let text = Path::new(out_dir).join(TEXT_FILE);
    std::fs::create_dir_all(out_dir).with_context(|| out_dir.to_string())?;

    if live {
        let (bytes, _, src) = pull_live_stream(adb, &text, &tmp_gz, keep)?;
        if bytes == 0 {
            bail!("pull-log --live: {src} had 0 bytes");
        }
        return run_reports(&text, Path::new(out_dir));
    }

    if open {
        eprintln!("pull-log: a session is open: the store is being written; the newest checkpoint that passes the checks is read");
    }
    let started = Instant::now();
    let said = match adb.root_ok(&phone_script(&tool, &store, &tmp, boot), "ioslog show on the phone") {
        Ok(said) => said,
        Err(show_err) => {
            if open {
                if let Ok((live_bytes, _, src)) = pull_live_stream(adb, &text, &tmp_gz, keep) {
                    if live_bytes > 0 {
                        eprintln!("pull-log: reading data.img failed while a session is open ({show_err:#}); fell back to live os_log stream ({src})");
                        return run_reports(&text, Path::new(out_dir));
                    }
                }
            }
            return Err(show_err);
        }
    };
    let gz: u64 = said.lines().last().unwrap_or_default().trim().parse().unwrap_or(0);
    println!(
        "pull-log: the phone wrote the boot's log as text and gzipped it: {gz} bytes ({:.1} s)",
        started.elapsed().as_secs_f64()
    );

    // Only the gzip stream crosses adb; it is unpacked as it comes.
    let pulled = Instant::now();
    let bytes = unpack_gz_from_phone(adb, &tmp_gz, &text, keep, Some(&tmp))?;
    if bytes == 0 {
        if open {
            if let Ok((live_bytes, _, src)) = pull_live_stream(adb, &text, &tmp_gz, keep) {
                if live_bytes > 0 {
                    eprintln!("pull-log: data.img had 0 entries for boot {boot} while a session is open; fell back to live os_log stream ({src})");
                    return run_reports(&text, Path::new(out_dir));
                }
            }
        }
        bail!("{}", empty_text_help(&said, boot, open));
    }
    println!(
        "pull-log: {} ({bytes} bytes of text from {gz} over adb, {:.1} s){}",
        text.display(),
        pulled.elapsed().as_secs_f64(),
        if keep { format!("; kept on the phone: {tmp_gz}") } else { String::new() }
    );

    run_reports(&text, Path::new(out_dir))
}

/// The error for a boot whose text came back empty: the store's boots as the phone listed them (the lines after
/// [`EMPTY_SAID`], without the gzip's size), and what to try.
pub fn empty_text_help(said: &str, boot: &str, open: bool) -> String {
    let lines: Vec<&str> = said.lines().collect();
    let table = match lines.iter().position(|l| l.trim() == EMPTY_SAID) {
        Some(at) => lines[at + 1..lines.len().saturating_sub(1)].join("\n"),
        None => String::new(),
    };
    format!(
        "pull-log: boot {boot}: no entries in the store as read{}\n{}\n{}",
        if open {
            " (a session is open: logd's newest file may not be in a checkpoint the reader takes yet)"
        } else {
            ""
        },
        if table.is_empty() { "(the phone listed no boots)".to_owned() } else { table },
        "try again after the return (`phone return`), or name a listed boot with --boot UUID-START"
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn an_empty_text_says_why() {
        let said = format!("{EMPTY_SAID}\ndata.img: 4 tracev3 files\nboot  start\nABCD  2026-11-23\n20\n");
        let help = empty_text_help(&said, "last", true);
        assert!(help.starts_with("pull-log: boot last: no entries in the store as read (a session is open:"), "{help}");
        assert!(
            help.contains("data.img: 4 tracev3 files\nboot  start\nABCD  2026-11-23\n") && !help.contains("\n20\n"),
            "{help}"
        );
        assert!(empty_text_help("20\n", "9A6A", false)
            .contains("boot 9A6A: no entries in the store as read\n(the phone listed no boots)"));
    }

    #[test]
    fn the_phone_script() {
        let s = phone_script("/s/runtime/bin/oneios-tool", "/s/data/data.img", "/s/logs/pull-log.txt", "last");
        assert!(s.starts_with("set -e\n"));
        assert!(s.contains("[ -x /s/runtime/bin/oneios-tool ] ||"));
        assert!(s.contains("[ -f /s/data/data.img ] ||"));
        assert!(s.contains("mkdir -p /s/logs\n"));
        assert!(
            s.contains("/s/runtime/bin/oneios-tool ioslog show /s/data/data.img --boot last -o /s/logs/pull-log.txt\n")
        );
        assert!(s.contains(&format!("[ -s /s/logs/pull-log.txt ] || {{ echo '{EMPTY_SAID}'; /s/runtime/bin/oneios-tool ioslog boots /s/data/data.img || true; }}\n")));
        assert!(s.contains(&format!("{BUSYBOX} gzip -1 /s/logs/pull-log.txt\n")));
        assert!(s.ends_with(&format!("{BUSYBOX} stat -c %s /s/logs/pull-log.txt.gz\n")));
    }

    #[test]
    fn the_live_phone_script() {
        let s = live_phone_script("/s/session/ioslog.log", "/s/logs/pull-log.txt.gz");
        assert!(s.starts_with("set -e\n"));
        assert!(s.contains("[ -s /s/session/ioslog.log ] ||"));
        assert!(s.contains("mkdir -p /s/logs\n"));
        assert!(s.contains(&format!("{BUSYBOX} gzip -1 -c /s/session/ioslog.log > /s/logs/pull-log.txt.gz\n")));
        assert!(s.ends_with(&format!("{BUSYBOX} stat -c %s /s/logs/pull-log.txt.gz\n")));
    }

    #[test]
    fn live_oslog_format_parses_in_ioslog_health() {
        let sample = "\
2026-12-06 03:15:10.123456Z SpringBoard[66] Default [com.apple.SpringBoard:Common] Boot completed
2026-12-06 03:15:11.000001Z Preferences[120] Error [com.apple.HangTracer:hang] Hang detected: 2.50 s
2026-12-06 03:15:12.500000Z kernel[0] Fault memorystatus: killing pid 120 [Preferences]
";
        let path = std::env::temp_dir().join(format!("oneios-live-oslog-test-{}.txt", std::process::id()));
        std::fs::write(&path, sample).unwrap();
        let report = oneios_ioslog::health::read(&path.display().to_string(), &Default::default(), "last", 3).unwrap();
        let _ = std::fs::remove_file(&path);
        assert_eq!(report.entries, 3);
        let hangs = report.kinds.iter().find(|k| k.kind.name == "hangs").unwrap();
        assert_eq!(hangs.all.count, 1);
        let jetsam = report.kinds.iter().find(|k| k.kind.name == "jetsam").unwrap();
        assert_eq!(jetsam.all.count, 1);
    }
}
