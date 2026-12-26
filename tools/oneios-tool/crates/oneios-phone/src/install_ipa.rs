//! Delegate an ordinary user-app install to the host's libimobiledevice tools.

use anyhow::{bail, Context, Result};
use std::ffi::OsStr;
use std::io::ErrorKind;
use std::path::Path;
use std::process::Command;

pub(super) fn run(ipa: &Path, udid: &str) -> Result<()> {
    install(OsStr::new("ideviceinstaller"), ipa, udid)
}

fn valid_udid(udid: &str) -> bool {
    let hex = |s: &str| s.bytes().all(|b| b.is_ascii_hexdigit());
    (udid.len() == 40 && hex(udid))
        || udid.split_once('-').is_some_and(|(a, b)| a.len() == 8 && b.len() == 16 && hex(a) && hex(b))
}

fn is_ipa(path: &Path) -> bool {
    path.extension().and_then(OsStr::to_str).is_some_and(|ext| ext.eq_ignore_ascii_case("ipa"))
}

fn install(program: &OsStr, ipa: &Path, udid: &str) -> Result<()> {
    if !valid_udid(udid) {
        bail!("--ios-udid must be an explicit iOS UDID (see idevice_id -l), not an ADB serial");
    }
    if !is_ipa(ipa) {
        bail!("expected an .ipa archive, got {}", ipa.display());
    }
    // An absolute path cannot be interpreted as an installer flag. Re-check after symlink resolution so
    // the target cannot switch this command into ideviceinstaller's carrier-bundle or .app mode.
    let ipa = ipa.canonicalize().with_context(|| format!("open IPA {}", ipa.display()))?;
    if !is_ipa(&ipa) || !ipa.is_file() {
        bail!("IPA must resolve to a regular .ipa file, got {}", ipa.display());
    }
    // The upstream installer handles pairing and provisioning. Inherit its output so users can see
    // progress and see the real guest error. Do not invoke adb, a shell, or a signer.
    let status = match Command::new(program).args(["--udid", udid, "install"]).arg(&ipa).status() {
        Ok(status) => status,
        Err(err) if err.kind() == ErrorKind::NotFound => {
            bail!("ideviceinstaller not found on PATH; install a version with the 'install' subcommand")
        }
        Err(err) => return Err(err).context("start ideviceinstaller"),
    };
    if !status.success() {
        bail!("ideviceinstaller failed ({status}); check the installer output and confirm the selected iOS target is paired");
    }
    Ok(())
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use std::fs;
    use std::os::unix::fs::{symlink, PermissionsExt};
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicUsize, Ordering};

    const UDID: &str = "00008030-001A2B3C4D5E6F78";

    struct Fixture(PathBuf);
    impl Fixture {
        fn new() -> Self {
            static NEXT: AtomicUsize = AtomicUsize::new(0);
            let n = NEXT.fetch_add(1, Ordering::Relaxed);
            let dir = std::env::temp_dir().join(format!("oneios-install-ipa-{}-{n}", std::process::id()));
            fs::create_dir(&dir).unwrap();
            Self(dir)
        }

        fn fake(&self, body: &str) -> PathBuf {
            let fake = self.0.join("fake-ideviceinstaller");
            fs::write(&fake, format!("#!/bin/sh\n{body}\n")).unwrap();
            fs::set_permissions(&fake, fs::Permissions::from_mode(0o700)).unwrap();
            fake
        }
    }

    impl Drop for Fixture {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    #[test]
    fn sends_exact_udid_and_path_to_the_installer() {
        let fixture = Fixture::new();
        let ipa = fixture.0.join("-my app; signed.ipa");
        fs::write(&ipa, b"synthetic test input").unwrap();
        let fake = fixture.fake(r#"printf '%s\n' "$@" > "${4}.args""#);
        install(fake.as_os_str(), &ipa, UDID).unwrap();
        let args = fs::read_to_string(fixture.0.join("-my app; signed.ipa.args")).unwrap();
        assert_eq!(args, format!("--udid\n{UDID}\ninstall\n{}\n", ipa.canonicalize().unwrap().display()));
    }

    #[test]
    fn refuses_non_ipa_inputs_and_invalid_targets_before_launching() {
        let fixture = Fixture::new();
        let dir = fixture.0.join("Directory.ipa");
        fs::create_dir(&dir).unwrap();
        let carrier = fixture.0.join("Carrier.ipcc");
        fs::write(&carrier, b"not an ipa").unwrap();
        let alias = fixture.0.join("Alias.ipa");
        symlink(carrier, &alias).unwrap();
        let fake = fixture.fake("exit 99");
        assert!(install(fake.as_os_str(), &dir, UDID).unwrap_err().to_string().contains("regular .ipa"));
        assert!(install(fake.as_os_str(), &alias, UDID).unwrap_err().to_string().contains("regular .ipa"));
        assert!(install(fake.as_os_str(), &dir, "").unwrap_err().to_string().contains("--ios-udid"));
        assert!(valid_udid("1234567890abcdef1234567890abcdef12345678"));
    }

    #[test]
    fn reports_missing_dependency_and_installer_failure() {
        let fixture = Fixture::new();
        let ipa = fixture.0.join("App.ipa");
        fs::write(&ipa, b"synthetic test input").unwrap();
        let missing = fixture.0.join("missing");
        assert!(install(missing.as_os_str(), &ipa, UDID).unwrap_err().to_string().contains("not found on PATH"));
        let fake = fixture.fake("exit 17");
        assert!(install(fake.as_os_str(), &ipa, UDID).unwrap_err().to_string().contains("17"));
    }
}
