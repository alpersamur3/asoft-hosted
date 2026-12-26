//! Normal iOS screenshot in native takeover. Do not read DRM scanout or existing photo payloads.
use crate::adb::{session_check_script, Adb, STAGE};
use anyhow::{bail, Context, Result};
use std::collections::BTreeSet;
use std::io::{Read, Write};
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

const DCIM: &str = "/mobile/Media/DCIM";
const PNG: &[u8; 8] = b"\x89PNG\r\n\x1a\n";
const MAX_BYTES: u64 = 32 * 1024 * 1024;

fn apple_folder(s: &str) -> bool {
    s.len() == 8 && s.ends_with("APPLE") && s.as_bytes()[0] != b'0' && s.as_bytes()[..3].iter().all(u8::is_ascii_digit)
}

fn screenshot_name(s: &str) -> bool {
    s.len() == 12 && s.starts_with("IMG_") && s.ends_with(".PNG") && s.as_bytes()[4..8].iter().all(u8::is_ascii_digit)
}

fn listing(adb: &Adb, path: &str) -> Result<String> {
    let script = format!(
        "{STAGE}/runtime/bin/oneios-tool image apfs-ls --apfs own --volume Data --newest {STAGE}/data/data.img {path}\n"
    );
    adb.root_ok(&script, "checking the guest screenshot directory")
}

fn snapshots(adb: &Adb) -> Result<BTreeSet<String>> {
    let mut result = BTreeSet::new();
    for dir in listing(adb, DCIM)?.lines().filter_map(|line| line.split_whitespace().last()).filter(|s| apple_folder(s))
    {
        let path = format!("{DCIM}/{dir}");
        for name in listing(adb, &path)?
            .lines()
            .filter_map(|line| line.split_whitespace().last())
            .filter(|s| screenshot_name(s))
        {
            result.insert(format!("{path}/{name}"));
        }
    }
    Ok(result)
}

fn select_new<'a>(before: &'a BTreeSet<String>, after: &'a BTreeSet<String>) -> Result<&'a str> {
    let mut diff = after.difference(before);
    let Some(shot) = diff.next() else {
        bail!("No new screenshot was saved. Use iOS Settings > General > Screen Capture: disable Full-Screen Previews and select SDR, then retry.")
    };
    if diff.next().is_some() {
        bail!("More than one new PNG appeared; no photo was copied.");
    }
    Ok(shot)
}

fn guest_chord_script() -> String {
    format!(
        "OPEN=$( {} );\n{}",
        session_check_script(),
        r#"
set -e
[ "$OPEN" = open ] || { echo 'No active guest'; exit 2; }
s=/data/local/tmp/oneios
grep -aq 'session: Android takeover' "$s/session/xnuhost.log"
grep -aq 'guest ready: first frame' "$s/session/xnuhost.log"
awk '/brightness: iOS.s display (on|off) / { seen=1; on=($0~/display on /) } END {exit !(seen&&on)}' "$s/session/xnuhost.log"
awk '($1>=150 && $1<=400) {safe=1} END {exit !safe}' /sys/class/power_supply/battery/lrp
pick() {
    found=
    for n in /sys/class/input/event*; do
        [ "$(cat "$n/device/name" 2>/dev/null)" = "$1" ] || continue
        x=/dev/input/${n##*/}
        getevent -lp "$x" 2>/dev/null | grep -qw "$2" || continue
        [ -z "$found" ] || return 1
        found=$x
    done
    [ -n "$found" ] && echo "$found"
}
power=$(pick pmic_pwrkey KEY_POWER)
vol=$(pick gpio-keys KEY_VOLUMEUP)
release() {
    sendevent "$vol" 1 115 0; sendevent "$vol" 0 0 0
    sendevent "$power" 1 116 0; sendevent "$power" 0 0 0
}
trap release EXIT
sendevent "$power" 1 116 1; sendevent "$power" 0 0 0
sendevent "$vol" 1 115 1; sendevent "$vol" 0 0 0
usleep 65000
"#
    )
}

fn fetch(adb: &Adb, shot: &str, out: &Path) -> Result<()> {
    let id = SystemTime::now().duration_since(UNIX_EPOCH)?.as_nanos();
    let tmp = format!("/data/local/tmp/oneios-screenshot-{}-{id}", std::process::id());
    let result = (|| -> Result<()> {
        let script = format!(
            "{STAGE}/runtime/bin/oneios-tool image apfs-copy --apfs own --volume Data --newest {STAGE}/data/data.img {shot} {tmp}\n"
        );
        adb.root_ok(&script, "extracting only the new guest screenshot")?;
        let mut child = adb.exec_out(&adb.root_cmd(&format!("cat {tmp}")))?;
        let mut bytes = Vec::new();
        let read = child.stdout.take().context("no screenshot stream")?.take(MAX_BYTES + 1).read_to_end(&mut bytes);
        if read.is_err() || bytes.len() as u64 > MAX_BYTES {
            let _ = child.kill();
        }
        let status = child.wait()?;
        read?;
        if !status.success() || !bytes.starts_with(PNG) || bytes.len() as u64 > MAX_BYTES {
            bail!("The new file was not a complete PNG within the screenshot size limit.");
        }
        let mut f = std::fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(out)
            .with_context(|| format!("creating {}", out.display()))?;
        if let Err(err) = f.write_all(&bytes) {
            drop(f);
            let _ = std::fs::remove_file(out);
            return Err(err.into());
        }
        Ok(())
    })();
    let _ = adb.root(&format!("rm -f -- {tmp} {tmp}.part\n"));
    result
}

pub fn run(adb: &Adb, out: &Path) -> Result<()> {
    if out.extension().and_then(|s| s.to_str()) != Some("png") || std::fs::symlink_metadata(out).is_ok() {
        bail!("Choose a new .png output file.");
    }
    adb.need_root()?;
    if !adb.session_open()? {
        bail!("Start a native takeover session first.");
    }
    let before = snapshots(adb)?;
    adb.root_ok(&guest_chord_script(), "taking a normal iOS screenshot in takeover")?;
    // Allow the standard Photos save/checkpoint to finish; no device polling.
    std::thread::park_timeout(Duration::from_secs(12));
    let after = snapshots(adb)?;
    let new = select_new(&before, &after)?;
    fetch(adb, new, out)?;
    println!("Guest screenshot saved: {}", out.display());
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_new_names_in_numbered_stock_camera_folders() {
        assert!(apple_folder("100APPLE"));
        assert!(screenshot_name("IMG_0012.PNG"));
        for bad in ["../100APPLE", "012APPLE", "100APL", "é0APPLE"] {
            assert!(!apple_folder(bad));
        }
        for bad in ["IMG_1111.JPG", "IMG_0000.PNG;touch", "IMG_É11.PNG", "IMG_11111.PNG"] {
            assert!(!screenshot_name(bad));
        }
        let before = BTreeSet::from(["old".to_owned()]);
        assert!(select_new(&before, &before).is_err());
        assert_eq!(select_new(&before, &BTreeSet::from(["old".into(), "new".into()])).unwrap(), "new");
        assert!(select_new(&before, &BTreeSet::from(["old".into(), "new".into(), "other".into()])).is_err());
    }

    #[test]
    fn chord_guards_takeover_and_cannot_send_the_return_key_pair() {
        let script = guest_chord_script();
        assert!(script.contains("session: Android takeover"));
        assert!(script.contains("guest ready: first frame"));
        assert!(script.contains("trap release EXIT"));
        assert!(!script.contains("1 114"));
        assert!(script.contains("sendevent \"$vol\" 1 115 1"));
    }
}
