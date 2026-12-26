// SPDX-License-Identifier: MIT
//! Read-only eUICC discovery. Report counts, never identifiers or profile names.
use zeroize::Zeroizing;

#[derive(Debug, Default, PartialEq, Eq)]
pub struct ProfileCounts {
    pub enabled: u32,
    pub disabled: u32,
    pub unknown: u32,
}

fn tlv<'a>(input: &mut &'a [u8]) -> Option<(u32, &'a [u8])> {
    let (first, mut rest) = input.split_first()?;
    let mut tag = u32::from(*first);
    if first & 31 == 31 {
        let mut end = false;
        for _ in 0..2 {
            let (next, tail) = rest.split_first()?;
            rest = tail;
            tag = (tag << 8) | u32::from(*next);
            if next & 0x80 == 0 {
                end = true;
                break;
            }
        }
        if !end {
            return None;
        }
    }
    let (length, tail) = rest.split_first()?;
    rest = tail;
    let mut n = usize::from(*length);
    if length & 0x80 != 0 {
        let bytes = length & 0x7f;
        if !(1..=2).contains(&bytes) {
            return None;
        }
        n = 0;
        for _ in 0..bytes {
            let (b, tail) = rest.split_first()?;
            rest = tail;
            n = (n << 8) | usize::from(*b);
        }
    }
    let (value, tail) = rest.split_at_checked(n)?;
    *input = tail;
    Some((tag, value))
}

fn count_profiles(mut response: &[u8]) -> Option<ProfileCounts> {
    let (0xbf2d, mut body) = tlv(&mut response)? else { return None };
    let (0xa0, mut profiles) = tlv(&mut body)? else { return None };
    if !response.is_empty() || !body.is_empty() {
        return None;
    }
    let mut counts = ProfileCounts::default();
    while !profiles.is_empty() {
        let (0xe3, mut entry) = tlv(&mut profiles)? else { return None };
        let mut state = None;
        while !entry.is_empty() {
            let (tag, value) = tlv(&mut entry)?;
            if tag == 0x9f70 && state.replace(value).is_some() {
                return None;
            }
        }
        match state {
            Some([1]) => counts.enabled += 1,
            Some([0]) => counts.disabled += 1,
            _ => counts.unknown += 1,
        }
    }
    Some(counts)
}

unsafe extern "C" {
    fn oneios_euicc_profiles(slot: u8, out: *mut u8, cap: usize) -> i32;
}

/// Read from the explicitly selected modem slot, without a subscription switch.
pub fn probe_profiles(slot: u8) -> std::io::Result<ProfileCounts> {
    if !(1..=2).contains(&slot) {
        return Err(std::io::Error::from_raw_os_error(libc::EINVAL));
    }
    let mut out = Zeroizing::new([0u8; 8192]);
    // SAFETY: the array is uniquely borrowed, writable for its full length, and the
    // synchronous C transport does not retain it.
    let n = unsafe { oneios_euicc_profiles(slot, out.as_mut_ptr(), out.len()) };
    if n < 0 {
        return Err(std::io::Error::from_raw_os_error(-n));
    }
    out.get(..n as usize).and_then(count_profiles).ok_or_else(|| std::io::Error::from_raw_os_error(libc::EPROTO))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn counts_only_profile_state() {
        let data = [0xbf, 0x2d, 17, 0xa0, 15, 0xe3, 7, 0x5a, 1, 0xff, 0x9f, 0x70, 1, 1, 0xe3, 4, 0x9f, 0x70, 1, 0];
        assert_eq!(count_profiles(&data), Some(ProfileCounts { enabled: 1, disabled: 1, unknown: 0 }));
        assert_eq!(count_profiles(&[0xbf, 0x2d, 2, 0xa0, 0]), Some(ProfileCounts::default()));
    }

    #[test]
    fn rejects_errors_and_truncation_instead_of_reporting_zero() {
        for bad in [
            &[0xbf, 0x2d, 3, 0x81, 1, 2][..],
            &[0xbf, 0x2d, 2, 0xa0, 1],
            &[0xbf, 0x2d, 4, 0xa0, 2, 0xe3, 1],
            &[0xbf, 0x2d, 2, 0xa0, 0, 0xff],
        ] {
            assert!(count_profiles(bad).is_none());
        }
    }
}
