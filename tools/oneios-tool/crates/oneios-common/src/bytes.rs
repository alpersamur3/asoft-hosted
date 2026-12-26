//! Checked little-endian / big-endian integer and C-string helpers shared across `oneios-tool` crates.

#[inline]
pub fn u16_le(data: &[u8], off: usize) -> Option<u16> {
    let b = data.get(off..off.checked_add(2)?)?;
    Some(u16::from_le_bytes([b[0], b[1]]))
}

#[inline]
pub fn u32_le(data: &[u8], off: usize) -> Option<u32> {
    let b = data.get(off..off.checked_add(4)?)?;
    Some(u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
}

#[inline]
pub fn u64_le(data: &[u8], off: usize) -> Option<u64> {
    let b = data.get(off..off.checked_add(8)?)?;
    Some(u64::from_le_bytes([b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]]))
}

#[inline]
pub fn u32_be(data: &[u8], off: usize) -> Option<u32> {
    let b = data.get(off..off.checked_add(4)?)?;
    Some(u32::from_be_bytes([b[0], b[1], b[2], b[3]]))
}

#[inline]
pub fn u64_be(data: &[u8], off: usize) -> Option<u64> {
    let b = data.get(off..off.checked_add(8)?)?;
    Some(u64::from_be_bytes([b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]]))
}

/// The bytes from `off` to the next NUL (or to the end of `data` when there is none).
#[inline]
pub fn cstr_at(data: &[u8], off: usize) -> &[u8] {
    let tail = data.get(off..).unwrap_or(&[]);
    let end = tail.iter().position(|&b| b == 0).unwrap_or(tail.len());
    &tail[..end]
}

#[inline]
pub fn put_u32_le(out: &mut Vec<u8>, v: u32) {
    out.extend_from_slice(&v.to_le_bytes());
}

#[inline]
pub fn put_u64_le(out: &mut Vec<u8>, v: u64) {
    out.extend_from_slice(&v.to_le_bytes());
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip_and_bounds() {
        let mut buf = Vec::new();
        put_u32_le(&mut buf, 0x1234_5678);
        put_u64_le(&mut buf, 0x0102_0304_0506_0708);
        assert_eq!(u16_le(&buf, 0), Some(0x5678));
        assert_eq!(u32_le(&buf, 0), Some(0x1234_5678));
        assert_eq!(u64_le(&buf, 4), Some(0x0102_0304_0506_0708));
        assert_eq!(u32_be(&buf, 0), Some(0x7856_3412));
        assert_eq!(u64_be(&buf, 4), Some(0x0807_0605_0403_0201));
        assert_eq!(u64_le(&buf, 8), None);
        assert_eq!(u32_le(&buf, usize::MAX), None);
        assert_eq!(cstr_at(b"abc\0def", 0), b"abc");
        assert_eq!(cstr_at(b"abc", 1), b"bc");
        assert_eq!(cstr_at(b"abc", 99), b"");
    }
}
