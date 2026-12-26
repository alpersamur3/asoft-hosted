//! `oneios-tool phone identity`: the device-identity profile of the session config, like a Hackintosh's SMBIOS
//! (docs/userland.md "The device identity"). xnuhost puts the values in the guest's device tree (the root's
//! serial-number and mlb-serial-number, /baseband device-imei, /product udid-version, /chosen unique-chip-id), where
//! ADI (adid, akd's Anisette provisioning) and MobileGestalt read an iPhone's.
//!
//! - `show`: the profile in STAGE/config/xnuhost.conf, the Data store's unique chip ID and the UDID it gives, and
//!   whether the phone's own IMEI can be read (values masked to their last four characters unless `--reveal`).
//! - `generate`: a made-up serial and MLB from this machine's random source (never a list of real ones) and
//!   identity-udid-version=2, written to the session config.
//! - `imei --from-phone` (or `imei VALUE`): the S24 Ultra's own IMEI, read as root from Android's phone service
//!   (`service call iphonesubinfo`, getDeviceId), Luhn-checked, written to the session config.
//! - `clear`: every identity-* key removed (the tree as before).
//!
//! The values stay on the phone (the session config) and in the owner's terminal; none is sent anywhere.

use crate::adb::{Adb, STAGE};
use crate::phone;
use anyhow::{anyhow, bail, Context, Result};
use oneios_switches::identity;
use std::io::Read;

/// The session config's identity keys, in the order `show` prints them.
pub const KEYS: [&str; 6] =
    ["identity-serial", "identity-mlb", "identity-imei", "identity-model", "identity-ecid", "identity-udid-version"];

/// The chip ID xnuhost gives /chosen chip-id (session/board.rs).
const CHIP: u32 = 0x8150;

/// The identity-* lines of a session config's text (the last of a key wins, as in xnuhost's parser).
pub fn profile(conf: &str) -> Vec<(&'static str, String)> {
    let mut out: Vec<(&'static str, String)> = Vec::new();
    for line in conf.lines() {
        let Some((k, v)) = line.trim().split_once('=') else { continue };
        if let Some(key) = KEYS.iter().find(|n| **n == k.trim()) {
            out.retain(|(n, _)| n != key);
            out.push((key, v.trim().to_owned()));
        }
    }
    out.sort_by_key(|(k, _)| KEYS.iter().position(|n| n == k));
    out
}

/// The string a `service call` Parcel carries after its status word: the words' UTF-16 characters (low half first),
/// as many as the length word says. None for an exception, a null string or a reply that is not a Parcel dump.
pub fn parcel_string(reply: &str) -> Option<String> {
    let mut words: Vec<u32> = Vec::new();
    for line in reply.lines() {
        // "0x00000010: w w w w 'text'" lines, or the one-line "Result: Parcel(w w   'text')" of a short reply
        let line = line.trim();
        let rest = if let Some((_, r)) = line.split_once("Parcel(") {
            r
        } else if line.starts_with("0x") {
            line.split_once(": ").map_or("", |(_, r)| r)
        } else {
            continue;
        };
        let hex = rest.split('\'').next().unwrap_or("");
        for w in hex.split_whitespace() {
            if w.len() != 8 {
                return None;
            }
            words.push(u32::from_str_radix(w, 16).ok()?);
        }
    }
    let (&status, rest) = words.split_first()?;
    let (&len, chars) = rest.split_first()?;
    if status != 0 || len == u32::MAX || len as usize > chars.len() * 2 {
        return None;
    }
    let units: Vec<u16> =
        chars.iter().flat_map(|w| [(*w & 0xffff) as u16, (*w >> 16) as u16]).take(len as usize).collect();
    String::from_utf16(&units).ok()
}

/// The phone's own IMEI (its default slot), read as root: Android's phone service, getDeviceId (iphonesubinfo
/// transaction 1 on Android 14-17; 2 is tried too). Only a 15-digit value with a valid Luhn digit is taken.
pub fn phone_imei(adb: &Adb) -> Result<String> {
    for code in [1, 2] {
        let r = adb.root(&format!("service call iphonesubinfo {code} s16 com.android.shell\n"))?;
        if let Some(s) = parcel_string(&r.out) {
            if identity::imei_ok(&s) {
                return Ok(s);
            }
        }
    }
    bail!("the phone service gave no IMEI with a valid check digit (service call iphonesubinfo 1 and 2): give it as `phone identity imei VALUE`")
}

fn shown(value: &str, reveal: bool) -> String {
    if reveal {
        value.to_owned()
    } else {
        identity::masked(value)
    }
}

/// The Data store's unique chip ID (STAGE/data/unique-chip-id, 8 bytes little-endian, made by xnuhost once).
fn kept_ecid(adb: &Adb) -> Result<Option<u64>> {
    let r = adb.root(&format!("f={STAGE}/data/unique-chip-id; [ -f $f ] || exit 42; xxd -p $f\n"))?;
    if r.status == 42 {
        return Ok(None);
    }
    let hex: String = r.out.split_whitespace().collect();
    if !r.ok() || hex.len() != 16 {
        bail!("reading {STAGE}/data/unique-chip-id: {}", r.err.trim());
    }
    let bytes: Vec<u8> = (0..8).map(|i| u8::from_str_radix(&hex[i * 2..i * 2 + 2], 16)).collect::<Result<_, _>>()?;
    Ok(Some(u64::from_le_bytes(bytes.try_into().expect("8 bytes"))))
}

/// `phone identity show [--reveal]`
pub fn show(adb: &Adb, reveal: bool) -> Result<()> {
    adb.need_root()?;
    let conf = phone::read_user_conf(adb)?.unwrap_or_default();
    let set = profile(&conf);
    println!("# the device-identity profile in {STAGE}/{} (xnuhost's identity-* keys)", phone::USER_CONF);
    for key in KEYS {
        match set.iter().find(|(k, _)| *k == key) {
            Some((_, v)) if key == "identity-serial" || key == "identity-mlb" || key == "identity-imei" => {
                println!("{key}={}", shown(v, reveal))
            }
            Some((_, v)) => println!("{key}={v}"),
            None => println!("{key}: unset"),
        }
    }
    let given = set.iter().find(|(k, _)| *k == "identity-ecid").and_then(|(_, v)| identity::parse_ecid(v));
    let kept = kept_ecid(adb)?;
    match (given, kept) {
        (Some(e), _) => println!("ecid: identity-ecid {}", shown(&format!("{e:016X}"), reveal)),
        (None, Some(e)) => println!(
            "ecid: kept with the Data store ({STAGE}/data/unique-chip-id) {}",
            shown(&format!("{e:016X}"), reveal)
        ),
        (None, None) => println!("ecid: none yet (xnuhost makes one at the first boot with a Data store)"),
    }
    if let Some(e) = given.or(kept) {
        let udid = identity::udid_v2(CHIP, e);
        let v2 = set.iter().any(|(k, v)| *k == "identity-udid-version" && v == "2");
        println!(
            "udid: {} {}",
            shown(&udid, reveal),
            if v2 {
                "(udid-version 2: MobileGestalt's UniqueDeviceID)"
            } else {
                "(what udid-version 2 would give; unset now)"
            }
        );
    }
    match phone_imei(adb) {
        Ok(imei) => println!("phone IMEI: {} (`phone identity imei --from-phone` copies it)", shown(&imei, reveal)),
        Err(e) => println!("phone IMEI: not read ({e:#})"),
    }
    Ok(())
}

fn random_bytes(n: usize) -> Result<Vec<u8>> {
    let mut b = vec![0u8; n];
    std::fs::File::open("/dev/urandom").and_then(|mut f| f.read_exact(&mut b)).context("reading /dev/urandom")?;
    Ok(b)
}

/// `phone identity generate [--force] [--no-udid]`: a made-up serial and MLB, and identity-udid-version=2.
pub fn generate(adb: &Adb, force: bool, udid: bool) -> Result<()> {
    adb.need_root()?;
    let conf = phone::read_user_conf(adb)?.unwrap_or_default();
    let set = profile(&conf);
    if !force && set.iter().any(|(k, _)| *k == "identity-serial" || *k == "identity-mlb") {
        bail!("the session config has a serial or MLB already (`phone identity show`): --force makes new ones (iOS then sees another device)");
    }
    let serial = identity::random_serial(&random_bytes(64)?).ok_or_else(|| anyhow!("too few random bytes"))?;
    let mlb = identity::random_mlb(&random_bytes(64)?).ok_or_else(|| anyhow!("too few random bytes"))?;
    let model = identity::random_model(&random_bytes(64)?).ok_or_else(|| anyhow!("too few random bytes"))?;
    let mut changes = vec![
        ("identity-serial".to_owned(), Some(serial.clone())),
        ("identity-mlb".to_owned(), Some(mlb.clone())),
        ("identity-model".to_owned(), Some(model.clone())),
    ];
    if udid {
        changes.push(("identity-udid-version".to_owned(), Some("2".to_owned())));
    }
    phone::conf_edit(adb, &changes)?;
    println!(
        "identity: serial {serial}, mlb {mlb}, model {model}{} (made up here at random; at the next switch xnuhost logs `identity: profile ...`)",
        if udid { ", udid-version 2" } else { "" }
    );
    Ok(())
}

/// `phone identity imei --from-phone | VALUE`
pub fn imei(adb: &Adb, value: Option<&str>, from_phone: bool) -> Result<()> {
    adb.need_root()?;
    let imei = match (value, from_phone) {
        (Some(v), false) => v.to_owned(),
        (None, true) => phone_imei(adb)?,
        _ => bail!("phone identity imei --from-phone, or phone identity imei VALUE"),
    };
    if !identity::imei_ok(&imei) {
        bail!("{} is not an IMEI: 15 digits whose last is the Luhn check digit", identity::masked(&imei));
    }
    phone::conf_edit(adb, &[("identity-imei".to_owned(), Some(imei.clone()))])?;
    println!(
        "identity: imei {} written to the session config (/baseband device-imei at the next switch)",
        identity::masked(&imei)
    );
    Ok(())
}

/// `phone identity clear`: every identity-* key out of the session config.
pub fn clear(adb: &Adb) -> Result<()> {
    adb.need_root()?;
    let conf = phone::read_user_conf(adb)?.unwrap_or_default();
    let present: Vec<_> = profile(&conf).into_iter().map(|(k, _)| (k.to_owned(), None)).collect();
    if present.is_empty() {
        println!("identity: no identity-* key in the session config");
        return Ok(());
    }
    phone::conf_edit(adb, &present)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn profile_lines() {
        let conf = "scale=3\n# identity-serial=NOPE\nidentity-imei=352099001761481\nidentity-serial=AAAA\n identity-serial = BCDFGH2345\n";
        let p = profile(conf);
        assert_eq!(
            p,
            vec![("identity-serial", "BCDFGH2345".to_owned()), ("identity-imei", "352099001761481".to_owned())]
        );
    }

    #[test]
    fn parcel() {
        // getDeviceId's reply for "352099001761481" (the 3GPP example IMEI), as `service call` prints it
        let reply = "Result: Parcel(\n\
            0x00000000: 00000000 0000000f 00350033 00300032 '........3.5.2.0.'\n\
            0x00000010: 00390039 00300030 00370031 00310036 '9.9.0.0.1.7.6.1.'\n\
            0x00000020: 00380034 00000031                   '4.8.1...        ')\n";
        assert_eq!(parcel_string(reply).as_deref(), Some("352099001761481"));
        // an exception (fffffffe...) or a null string is no IMEI
        assert_eq!(parcel_string("Result: Parcel(\n0x00000000: fffffffe 0000001f 00610050 '....P.a.'\n"), None);
        assert_eq!(parcel_string("Result: Parcel(00000000 ffffffff   '........')\n"), None);
        assert_eq!(parcel_string("service: not found"), None);
    }
}
