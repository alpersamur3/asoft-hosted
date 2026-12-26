// SPDX-License-Identifier: MIT
//! The device-identity profile (docs/userland.md, "The device identity"): the values a session may give the guest the
//! way a Hackintosh's SMBIOS gives a Mac its serial and board, so ADI (adid, akd's Anisette provisioning) and
//! MobileGestalt find a serial number, a main logic board serial, a UDID of the iPhone's own format and an IMEI where
//! an iPhone has them. xnuhost's keys `identity-serial`, `identity-mlb`, `identity-imei`, `identity-ecid` and
//! `identity-udid-version` (config.rs) are checked here, and `oneios-tool phone identity` makes and checks the same
//! values: one rule for both sides.
//!
//! **Never an Apple device's identifier in the repo.** Nothing here names a real serial, MLB, IMEI or ECID: a serial
//! and an MLB are made at random on the owner's own machine ([`random_serial`], [`random_mlb`]), an IMEI is the
//! owner's phone's own (read on the phone) or the owner's, and the values live only in the phone's session config.
//! Whether Apple's servers accept a made-up serial is Apple's decision, not ours.

/// The characters of a made-up serial and MLB: digits and capitals without the vowels, so no word is spelled and no
/// O/0 or I/1 is confused.
pub const SERIAL_ALPHABET: &[u8] = b"0123456789BCDFGHJKLMNPQRSTVWXYZ";
/// The length of a made-up serial: the iPhone's since 2021 (a random 10-character serial).
pub const SERIAL_LEN: usize = 10;
/// The length of a made-up MLB (the iPhone's main logic board serial, `mlb-serial-number`).
pub const MLB_LEN: usize = 17;
/// The device tree's room for the root's serial-number and mlb-serial-number (32 bytes, NUL-padded: Apple's
/// `syscfg/SrNm/0x20`), so at most 31 characters and a NUL.
pub const FIELD_LEN: usize = 32;

fn upper_alnum(value: &str) -> bool {
    value.bytes().all(|b| b.is_ascii_uppercase() || b.is_ascii_digit())
}

/// identity-serial=: 8 to 20 capitals and digits (an iPhone's is 10 since 2021, 12 before, OneiOS's iOS 16 one 11).
/// The root's serial-number holds it as text (XNU's IOPlatformExpertDevice::configureDefaults reads it so on ARM).
pub fn serial_ok(value: &str) -> bool {
    (8..=20).contains(&value.len()) && upper_alnum(value)
}

/// identity-mlb=: 12 to 20 capitals and digits (an iPhone's main logic board serial is 17).
pub fn mlb_ok(value: &str) -> bool {
    (12..=20).contains(&value.len()) && upper_alnum(value)
}

/// The Luhn check digit of the first 14 digits of an IMEI (3GPP TS 23.003 B.2).
pub fn luhn_digit(digits: &[u8]) -> u8 {
    let mut sum = 0u32;
    for (i, d) in digits.iter().enumerate() {
        let mut v = u32::from(*d);
        // Counting from the left of the 14 digits, every second digit is doubled.
        if i % 2 == 1 {
            v *= 2;
            if v > 9 {
                v -= 9;
            }
        }
        sum += v;
    }
    ((10 - sum % 10) % 10) as u8
}

/// identity-imei=: 15 digits whose last is the Luhn check digit of the other 14.
pub fn imei_ok(value: &str) -> bool {
    let b = value.as_bytes();
    if b.len() != 15 || !b.iter().all(u8::is_ascii_digit) {
        return false;
    }
    let digits: Vec<u8> = b.iter().map(|c| c - b'0').collect();
    luhn_digit(&digits[..14]) == digits[14]
}

/// Apple region suffixes (the two letters before `/A` of a model number: the "Part Number" region in Settings >
/// General > About). A made-up model number picks one of these so About shows a real-looking region. Not exhaustive;
/// LL is the US, HN India, B UK/Ireland (one letter, handled by [`random_model`]), ZA Singapore, etc.
pub const MODEL_REGIONS: &[&str] =
    &["LL", "HN", "ZA", "ZP", "ZD", "CH", "TA", "KH", "J", "B", "X", "AE", "RU", "TU", "BR", "CN", "JP", "KS", "LZ"];

/// identity-model=: a model/part number for the root's `model-number` (MobileGestalt's ModelNumber, and the region of
/// its RegionInfo; the "Model Number" line of Settings > General > About). 6 to 15 of A-Z, 0-9 and `/`, starting with
/// `M` and ending `/A` (e.g. `MXYZ3HN/A`): the shape Apple prints there. None for anything else.
pub fn model_ok(value: &str) -> bool {
    (6..=15).contains(&value.len())
        && value.starts_with('M')
        && value.ends_with("/A")
        && value.bytes().all(|b| b.is_ascii_uppercase() || b.is_ascii_digit() || b == b'/')
        && value.bytes().filter(|b| *b == b'/').count() == 1
}

/// A made-up model number of the form `M` + four characters + a region + `/A` (e.g. `MX9K3HN/A`) from `random` (at
/// least 64 bytes). None when the bytes ran out. The region is one of [`MODEL_REGIONS`]; the four characters are from
/// [`SERIAL_ALPHABET`]. Never a real Apple SKU — it only has to look right in About.
pub fn random_model(random: &[u8]) -> Option<String> {
    let body = pick(random, 4);
    if body.len() != 4 || random.len() < 5 {
        return None;
    }
    let region = MODEL_REGIONS[usize::from(random[random.len() - 1]) % MODEL_REGIONS.len()];
    Some(format!("M{body}{region}/A"))
}

/// identity-ecid=: the unique chip ID (/chosen unique-chip-id, MobileGestalt's UniqueChipID) in hex, with or without
/// 0x, not 0. None for anything else.
pub fn parse_ecid(value: &str) -> Option<u64> {
    let hex = value.strip_prefix("0x").or_else(|| value.strip_prefix("0X")).unwrap_or(value);
    if hex.is_empty() || hex.len() > 16 || !hex.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    u64::from_str_radix(hex, 16).ok().filter(|v| *v != 0)
}

/// identity-udid-version=: /product udid-version. 2 is the iPhone 18,2's (24A446 DeviceTree.v54ap): MobileGestalt's
/// UniqueDeviceID is then the chip ID and the ECID (`CCCCCCCC-EEEEEEEEEEEEEEEE`). None for anything else.
pub fn parse_udid_version(value: &str) -> Option<u32> {
    (value == "2").then_some(2)
}

/// The UDID MobileGestalt makes for udid-version 2 (chip ID, a hyphen, the ECID in 16 hex digits), for
/// `phone identity show`.
pub fn udid_v2(chip: u32, ecid: u64) -> String {
    format!("{chip:08X}-{ecid:016X}")
}

fn pick(random: &[u8], len: usize) -> String {
    // A byte below 248 (8 x 31) is uniform over the alphabet; the caller gives more bytes than characters.
    let n = SERIAL_ALPHABET.len() as u8;
    let limit = 256 - 256 % u16::from(n);
    random
        .iter()
        .filter(|b| u16::from(**b) < limit)
        .take(len)
        .map(|b| SERIAL_ALPHABET[usize::from(*b % n)] as char)
        .collect()
}

/// A made-up serial of [`SERIAL_LEN`] characters from `random` (bytes from the OS's random source; at least 64).
/// None when the bytes ran out before the serial was whole (then ask for more bytes).
pub fn random_serial(random: &[u8]) -> Option<String> {
    let s = pick(random, SERIAL_LEN);
    (s.len() == SERIAL_LEN).then_some(s)
}

/// A made-up MLB of [`MLB_LEN`] characters from `random` (at least 64 bytes).
pub fn random_mlb(random: &[u8]) -> Option<String> {
    let s = pick(random, MLB_LEN);
    (s.len() == MLB_LEN).then_some(s)
}

/// A value for a log line or a report: its last four characters only (an IMEI is the owner's phone's).
pub fn masked(value: &str) -> String {
    let keep = value.len().min(4);
    format!("{}{}", "*".repeat(value.len() - keep), &value[value.len() - keep..])
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn serial_rules() {
        assert!(serial_ok("ONEIOS16A56"));
        assert!(serial_ok("BCDFGH2345"));
        assert!(serial_ok("C02ABCDEFGHJ"));
        assert!(!serial_ok("short"));
        assert!(!serial_ok("lowercase12"));
        assert!(!serial_ok("ABC-DEF-GHI"));
        assert!(!serial_ok(&"A".repeat(21)));
        assert!(mlb_ok("BCDFGHJKLMNPQRSTV"));
        assert!(!mlb_ok("BCDFGHJKLMN"));
    }

    #[test]
    fn imei_luhn() {
        // The 3GPP TS 23.003 example: 35-209900-176148-1.
        assert!(imei_ok("352099001761481"));
        assert!(!imei_ok("352099001761482"));
        assert!(!imei_ok("35209900176148"));
        assert!(!imei_ok("35209900176148a"));
        assert_eq!(luhn_digit(&[4, 9, 0, 1, 5, 4, 2, 0, 3, 2, 3, 7, 5, 1]), 8); // 490154203237518
        assert!(imei_ok("490154203237518"));
    }

    #[test]
    fn ecid_and_udid() {
        assert_eq!(parse_ecid("0x1a2b"), Some(0x1a2b));
        assert_eq!(parse_ecid("001A2B3C4D5E6F70"), Some(0x001a_2b3c_4d5e_6f70));
        assert_eq!(parse_ecid("0"), None);
        assert_eq!(parse_ecid("12345678901234567"), None);
        assert_eq!(parse_ecid("xyz"), None);
        assert_eq!(parse_udid_version("2"), Some(2));
        assert_eq!(parse_udid_version("1"), None);
        assert_eq!(udid_v2(0x8150, 0x1a2b), "00008150-0000000000001A2B");
    }

    #[test]
    fn model_rules() {
        assert!(model_ok("MXYZ3HN/A"));
        assert!(model_ok("MN9X2LL/A"));
        assert!(model_ok("MQ6L3B/A"));
        assert!(!model_ok("XYZ3HN/A")); // must start with M
        assert!(!model_ok("MXYZ3HN")); // must end /A
        assert!(!model_ok("MXYZ3hn/A")); // uppercase only
        assert!(!model_ok("M/A")); // too short
        assert!(!model_ok("MXYZ3/HN/A")); // one slash only
    }

    #[test]
    fn made_up_values() {
        let bytes: Vec<u8> = (0..=255u8).cycle().skip(7).take(64).collect();
        let s = random_serial(&bytes).unwrap();
        assert!(serial_ok(&s) && s.len() == SERIAL_LEN, "{s}");
        let m = random_mlb(&bytes).unwrap();
        assert!(mlb_ok(&m) && m.len() == MLB_LEN, "{m}");
        let model = random_model(&bytes).unwrap();
        assert!(model_ok(&model), "{model}");
        assert!(s.bytes().all(|b| SERIAL_ALPHABET.contains(&b)));
        // Bytes at or above 248 are skipped (uniform), so too few usable bytes give None.
        assert_eq!(random_serial(&[255; 64]), None);
        assert_eq!(masked("352099001761481"), "***********1481");
        assert_eq!(masked("AB"), "AB");
    }
}
