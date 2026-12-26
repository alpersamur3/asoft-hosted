//! Seal a source-built kernel's corecrypto POST HMAC after its final text changes.
//!
//! Rust implementation of UniXNU's `scripts/seal-source-crypto-kernel.py`: HMAC-SHA-256 with the one-byte zero
//! key over the first `__TEXT,__text` (or `__TEXT_EXEC,__text`) section. No runtime self-test or integrity check is
//! disabled. `static_if` test sites are first written in their boot state so XNU's later rewrite leaves the hashed
//! bytes unchanged. An already sealed kernel can be sealed again after hosted text fixups.

use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};

use anyhow::{anyhow, bail, Context, Result};
use hmac::{Hmac, Mac};
use oneios_common::json::{self, Value};
use sha2::{Digest, Sha256};

const MH_MAGIC_64: u32 = 0xfeed_facf;
const CPU_TYPE_ARM64: u32 = 0x0100_000c;
const MH_EXECUTE: u32 = 2;
const MH_FILESET: u32 = 12;
const LC_SYMTAB: u32 = 0x2;
const LC_SEGMENT_64: u32 = 0x19;
const LC_DYLD_CHAINED_FIXUPS: u32 = 0x8000_0034;
const LC_FILESET_ENTRY: u32 = 0x8000_0035;

fn bytes(data: &[u8], at: usize, count: usize) -> Result<&[u8]> {
    data.get(at..at.checked_add(count).ok_or_else(|| anyhow!("Mach-O offset overflow"))?)
        .ok_or_else(|| anyhow!("short Mach-O at {at:#x}, need {count} bytes"))
}

fn u32_at(data: &[u8], at: usize) -> Result<u32> {
    Ok(u32::from_le_bytes(bytes(data, at, 4)?.try_into().expect("four bytes")))
}

fn i32_at(data: &[u8], at: usize) -> Result<i32> {
    Ok(i32::from_le_bytes(bytes(data, at, 4)?.try_into().expect("four bytes")))
}

fn u64_at(data: &[u8], at: usize) -> Result<u64> {
    Ok(u64::from_le_bytes(bytes(data, at, 8)?.try_into().expect("eight bytes")))
}

fn put_u32(data: &mut [u8], at: usize, value: u32) -> Result<()> {
    let size = data.len();
    data.get_mut(at..at.checked_add(4).ok_or_else(|| anyhow!("Mach-O offset overflow"))?)
        .ok_or_else(|| anyhow!("short Mach-O write at {at:#x} of {size:#x}"))?
        .copy_from_slice(&value.to_le_bytes());
    Ok(())
}

fn cstr(data: &[u8], at: usize) -> Result<&[u8]> {
    let tail = data.get(at..).ok_or_else(|| anyhow!("string starts outside Mach-O"))?;
    let end = tail.iter().position(|byte| *byte == 0).ok_or_else(|| anyhow!("unterminated Mach-O string"))?;
    Ok(&tail[..end])
}

fn fixed_name(raw: &[u8]) -> Vec<u8> {
    raw.iter().copied().take_while(|byte| *byte != 0).collect()
}

fn hmac_zero(data: &[u8]) -> [u8; 32] {
    let mut mac = Hmac::<Sha256>::new_from_slice(&[0]).expect("HMAC accepts every key length");
    mac.update(data);
    mac.finalize().into_bytes().into()
}

fn architecture(name: &str) -> Result<u32> {
    match name {
        "arm64" => Ok(0),
        "arm64e" => Ok(2),
        _ => bail!("Unsupported kernel architecture {name}"),
    }
}

fn symbols(data: &[u8], symtab: Option<(u32, u32, u32, u32)>, names: &[&[u8]]) -> Result<HashMap<Vec<u8>, u64>> {
    let wanted: HashSet<&[u8]> = names.iter().copied().collect();
    let mut found = HashMap::new();
    let Some((symoff, nsyms, stroff, _)) = symtab else {
        return Ok(found);
    };
    for index in 0..nsyms as usize {
        let at = symoff as usize + index * 16;
        let strx = u32_at(data, at)? as usize;
        let kind = bytes(data, at + 4, 1)?[0];
        let value = u64_at(data, at + 8)?;
        let name = cstr(data, stroff as usize + strx)?;
        if wanted.contains(name) && kind & 0x0e == 0x0e {
            found.insert(name.to_vec(), value);
        }
    }
    Ok(found)
}

fn seal_data(data: &mut [u8], kernel_args: &str, arch: &str) -> Result<Value> {
    for argument in kernel_args.split_whitespace() {
        let name = argument.trim_start_matches('-').split('=').next().unwrap_or_default();
        if matches!(name, "validation_disables" | "serverperfmode" | "lcks") {
            bail!("{argument} flips static_if keys at boot that this seal does not model");
        }
    }
    let subtype = architecture(arch)?;
    let (mut magic, mut cpu, mut cpu_subtype, mut kind) =
        (u32_at(data, 0)?, u32_at(data, 4)?, u32_at(data, 8)?, u32_at(data, 12)?);
    let mut header = 0usize;
    if (magic, cpu, cpu_subtype & 0xff, kind) == (MH_MAGIC_64, CPU_TYPE_ARM64, subtype, MH_FILESET) {
        let mut offset = 32usize;
        for _ in 0..u32_at(data, 16)? {
            let command = u32_at(data, offset)?;
            let length = u32_at(data, offset + 4)? as usize;
            if length < 8 {
                bail!("invalid Mach-O load-command length {length}");
            }
            if command == LC_FILESET_ENTRY {
                let name = u32_at(data, offset + 24)? as usize;
                if cstr(data, offset + name)? == b"com.apple.kernel" {
                    header = u64_at(data, offset + 16)? as usize;
                }
            }
            offset = offset.checked_add(length).ok_or_else(|| anyhow!("Mach-O command overflow"))?;
        }
        if header == 0 {
            bail!("Kernel collection has no com.apple.kernel entry");
        }
        magic = u32_at(data, header)?;
        cpu = u32_at(data, header + 4)?;
        cpu_subtype = u32_at(data, header + 8)?;
        kind = u32_at(data, header + 12)?;
    }
    if (magic, cpu, cpu_subtype & 0xff, kind) != (MH_MAGIC_64, CPU_TYPE_ARM64, subtype, MH_EXECUTE) {
        bail!("Expected a source-built {arch} MH_EXECUTE kernel or a collection of one");
    }
    if !data
        .windows(b"_source_corecrypto14_bootstrap\0".len())
        .any(|window| window == b"_source_corecrypto14_bootstrap\0")
    {
        bail!("Input does not contain the explicit source-provider bootstrap");
    }

    let mut offset = header + 32;
    let mut code: Option<(usize, u64, u64)> = None;
    let mut integrity: Option<usize> = None;
    let mut segments = Vec::<(Vec<u8>, u64, u64)>::new();
    let mut sections = HashMap::<(Vec<u8>, Vec<u8>), (u64, u64, u32)>::new();
    let mut symtab = None;
    let mut chained = false;
    for _ in 0..u32_at(data, header + 16)? {
        let command = u32_at(data, offset)?;
        let length = u32_at(data, offset + 4)? as usize;
        if length < 8 {
            bail!("invalid Mach-O load-command length {length}");
        }
        match command {
            LC_DYLD_CHAINED_FIXUPS => chained = true,
            LC_SYMTAB => {
                symtab = Some((
                    u32_at(data, offset + 8)?,
                    u32_at(data, offset + 12)?,
                    u32_at(data, offset + 16)?,
                    u32_at(data, offset + 20)?,
                ));
            }
            LC_SEGMENT_64 => {
                let name = fixed_name(bytes(data, offset + 8, 16)?);
                let va = u64_at(data, offset + 24)?;
                let fileoff = u64_at(data, offset + 40)?;
                segments.push((name, va, fileoff));
                for index in 0..u32_at(data, offset + 64)? as usize {
                    let section = offset + 72 + index * 80;
                    let section_name = fixed_name(bytes(data, section, 16)?);
                    let segment_name = fixed_name(bytes(data, section + 16, 16)?);
                    let address = u64_at(data, section + 32)?;
                    let size = u64_at(data, section + 40)?;
                    // struct section_64: the file offset is at 48; reloff follows at 56 and nreloc at 60.
                    // Reading 56 took the relocation offset as the file position, so a real archive's __text
                    // and __fips_hmacs positions were wrong and the seal failed with "Runtime header-relative
                    // text mapping differs from the POST file-offset contract" (an S25 Ultra build, 2026-12-10).
                    let position = u32_at(data, section + 48)?;
                    sections.insert((segment_name.clone(), section_name.clone()), (address, size, position));
                    if section_name == b"__text"
                        && matches!(segment_name.as_slice(), b"__TEXT" | b"__TEXT_EXEC")
                        && code.is_none()
                    {
                        code = Some((position as usize, size, address));
                    }
                    if section_name == b"__fips_hmacs" {
                        if integrity.is_some() || size != 32 {
                            bail!("Expected exactly one 32-byte POST HMAC field");
                        }
                        integrity = Some(position as usize);
                    }
                }
            }
            _ => {}
        }
        offset = offset.checked_add(length).ok_or_else(|| anyhow!("Mach-O command overflow"))?;
    }
    let (code_offset, code_size, code_address) =
        code.ok_or_else(|| anyhow!("Missing real provider code or POST HMAC field"))?;
    let integrity = integrity.ok_or_else(|| anyhow!("Missing real provider code or POST HMAC field"))?;
    let base = segments
        .iter()
        .find(|(name, _, _)| name == b"__TEXT")
        .map(|(_, va, _)| *va)
        .ok_or_else(|| anyhow!("Missing __TEXT segment"))?;
    if code_address as i128 - base as i128 != code_offset as i128 - header as i128 {
        bail!("Runtime header-relative text mapping differs from the POST file-offset contract");
    }
    let code_end = code_offset.checked_add(code_size as usize).ok_or_else(|| anyhow!("POST code range overflow"))?;
    if code_offset <= integrity && integrity < code_end {
        bail!("HMAC field must be outside the hashed instructions");
    }
    bytes(data, code_offset, code_size as usize)?;
    bytes(data, integrity, 32)?;

    let flips: [&[u8]; 2] =
        [b"_static_if_test_key_true_to_false_jump_key", b"_static_if_test_key_false_to_true_jump_key"];
    let present = symbols(data, symtab, &[b"_static_if_tests_setup", flips[0], flips[1]])?;
    let mut patched = 0u64;
    if present.contains_key(b"_static_if_tests_setup".as_slice()) && header == 0 {
        let target_mask = if chained { 0x3fff_ffff } else { 0x07ff_ffff_ffff };
        let keys: HashSet<u64> = flips
            .iter()
            .filter_map(|name| present.get(*name))
            .map(|value| value.wrapping_sub(if chained { base } else { 0 }) & target_mask)
            .collect();
        if keys.len() != flips.len() {
            bail!("static_if test initializer present without its keys");
        }
        let (address, size, position) = sections
            .get(&(b"__DATA_CONST".to_vec(), b"__static_if".to_vec()))
            .or_else(|| sections.get(&(b"__BOOTDATA".to_vec(), b"__static_if".to_vec())))
            .copied()
            .ok_or_else(|| anyhow!("static_if test initializer present without the entry section"))?;
        for entry in (0..size).step_by(16) {
            let at = position as usize + entry as usize;
            let delta = i32_at(data, at)?;
            let target = i32_at(data, at + 4)?;
            let link = u64_at(data, at + 8)?;
            if !keys.contains(&(link & target_mask & !3)) {
                continue;
            }
            let point = address as i128 + entry as i128 + delta as i128;
            if point < code_address as i128 || point >= code_address as i128 + code_size as i128 {
                continue;
            }
            let site = code_offset as i128 + point - code_address as i128;
            let site = usize::try_from(site).map_err(|_| anyhow!("static_if site is outside the file"))?;
            let current = u32_at(data, site)?;
            let branch = 0x1400_0000 | ((target as u32 >> 2) & 0x03ff_ffff);
            let (expected, final_instruction) =
                if link & 1 != 0 { (branch, 0xd503_201f) } else { (0xd503_201f, branch) };
            if current == final_instruction {
                patched += 1;
                continue;
            }
            if current != expected {
                bail!("static_if site {point:#x} holds {current:#010x}, not the emitted instruction");
            }
            put_u32(data, site, final_instruction)?;
            patched += 1;
        }
    }

    let mac = hmac_zero(bytes(data, code_offset, code_size as usize)?);
    data[integrity..integrity + 32].copy_from_slice(&mac);
    let mut report = Value::dict();
    report.set("kernel_sha256", oneios_common::hex(&Sha256::digest(&*data)));
    report.set("code_file_offset", format!("{code_offset:#x}"));
    report.set("code_bytes", code_size);
    report.set("hmac_file_offset", format!("{integrity:#x}"));
    report.set("hmac_sha256", oneios_common::hex(&mac));
    report.set("static_if_sites_prepatched", patched);
    report.set("runtime_selftests_executed", false);
    Ok(report)
}

fn report_path(path: &Path) -> PathBuf {
    let mut name = path.as_os_str().to_owned();
    name.push(".crypto-hmac.json");
    PathBuf::from(name)
}

pub fn seal_file(path: &Path, kernel_args: &str, arch: &str) -> Result<Value> {
    let mut data = std::fs::read(path).with_context(|| path.display().to_string())?;
    let report = seal_data(&mut data, kernel_args, arch).with_context(|| path.display().to_string())?;
    std::fs::write(path, &data).with_context(|| path.display().to_string())?;
    let report_path = report_path(path);
    let text = json::dumps(&report, Some(2), false) + "\n";
    oneios_common::atomic_write(&report_path, text.as_bytes())?;
    println!("Source kernel POST integrity field populated; runtime selftests are still required");
    Ok(report)
}

pub fn main(path: &Path, kernel_args: &str) -> Result<i32> {
    let arch = std::env::var("UNIXNU_XNU_ARCH").unwrap_or_else(|_| "arm64".to_owned());
    seal_file(path, kernel_args, &arch)?;
    Ok(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn put(data: &mut [u8], at: usize, value: u32) {
        data[at..at + 4].copy_from_slice(&value.to_le_bytes());
    }

    fn put64(data: &mut [u8], at: usize, value: u64) {
        data[at..at + 8].copy_from_slice(&value.to_le_bytes());
    }

    fn name(data: &mut [u8], at: usize, value: &[u8]) {
        data[at..at + value.len()].copy_from_slice(value);
    }

    fn segment(
        data: &mut [u8],
        at: usize,
        segment_name: &[u8],
        va: u64,
        section_name: &[u8],
        address: u64,
        size: u64,
        position: u32,
    ) {
        put(data, at, LC_SEGMENT_64);
        put(data, at + 4, 152);
        name(data, at + 8, segment_name);
        put64(data, at + 24, va);
        put64(data, at + 32, size);
        put64(data, at + 40, 0);
        put64(data, at + 48, 640);
        put(data, at + 64, 1);
        let section = at + 72;
        name(data, section, section_name);
        name(data, section + 16, segment_name);
        put64(data, section + 32, address);
        put64(data, section + 40, size);
        put(data, section + 48, position); // section_64.offset (reloff is at 56)
        put(data, section + 56, 0xdead_beef); // reloff: a reader that takes 56 for the offset gets this
        put(data, section + 60, 1); // nreloc
    }

    fn fixture() -> Vec<u8> {
        let mut data = vec![0u8; 640];
        put(&mut data, 0, MH_MAGIC_64);
        put(&mut data, 4, CPU_TYPE_ARM64);
        put(&mut data, 8, 2);
        put(&mut data, 12, MH_EXECUTE);
        put(&mut data, 16, 2);
        put(&mut data, 20, 304);
        segment(&mut data, 32, b"__TEXT", 0x1000, b"__text", 0x1200, 64, 512);
        segment(&mut data, 184, b"__DATA_CONST", 0x2000, b"__fips_hmacs", 0x2000, 32, 576);
        for (index, byte) in (0x20..0x60).enumerate() {
            data[512 + index] = byte;
        }
        name(&mut data, 608, b"_source_corecrypto14_bootstrap\0");
        data
    }

    fn with_static_if() -> Vec<u8> {
        let mut data = fixture();
        data.resize(1024, 0);
        name(&mut data, 640, b"_source_corecrypto14_bootstrap\0");
        data[608..640].fill(0);
        put(&mut data, 16, 3);
        put(&mut data, 20, 408);
        // The data segment has __fips_hmacs followed by two __static_if entries.
        put(&mut data, 184 + 4, 232);
        put(&mut data, 184 + 64, 2);
        let section = 184 + 72 + 80;
        name(&mut data, section, b"__static_if");
        name(&mut data, section + 16, b"__DATA_CONST");
        put64(&mut data, section + 32, 0x3000);
        put64(&mut data, section + 40, 32);
        put(&mut data, section + 48, 608); // section_64.offset (reloff is at 56)
        put(&mut data, section + 56, 0xdead_beef); // reloff, as above
        put(&mut data, section + 60, 1); // nreloc

        // One branch becomes NOP; one NOP becomes a branch. Their links select the two test keys.
        put(&mut data, 608, (0x1204i32 - 0x3000) as u32);
        put(&mut data, 612, 0);
        put64(&mut data, 616, 0x4001);
        put(&mut data, 624, (0x1208i32 - 0x3010) as u32);
        put(&mut data, 628, 0);
        put64(&mut data, 632, 0x4004);
        put(&mut data, 516, 0x1400_0000);
        put(&mut data, 520, 0xd503_201f);

        let (symoff, stroff) = (704usize, 752usize);
        put(&mut data, 416, LC_SYMTAB);
        put(&mut data, 420, 24);
        put(&mut data, 424, symoff as u32);
        put(&mut data, 428, 3);
        put(&mut data, 432, stroff as u32);
        let symbols = [
            (b"_static_if_tests_setup".as_slice(), 0x1200),
            (b"_static_if_test_key_true_to_false_jump_key".as_slice(), 0x4000),
            (b"_static_if_test_key_false_to_true_jump_key".as_slice(), 0x4004),
        ];
        let mut strings = vec![0u8];
        for (index, (symbol, value)) in symbols.iter().enumerate() {
            put(&mut data, symoff + index * 16, strings.len() as u32);
            data[symoff + index * 16 + 4] = 0x0f;
            data[symoff + index * 16 + 5] = 1;
            put64(&mut data, symoff + index * 16 + 8, *value);
            strings.extend(*symbol);
            strings.push(0);
        }
        put(&mut data, 436, strings.len() as u32);
        data[stroff..stroff + strings.len()].copy_from_slice(&strings);
        data
    }

    fn temporary() -> PathBuf {
        std::env::temp_dir().join(format!("oneios-source-crypto-{}.macho", std::process::id()))
    }

    #[test]
    fn static_if_sites_are_patched_before_hashing() {
        let mut data = with_static_if();
        let report = seal_data(&mut data, "", "arm64e").unwrap();
        assert_eq!(report.get("static_if_sites_prepatched").and_then(Value::as_u64), Some(2));
        assert_eq!(u32_at(&data, 516).unwrap(), 0xd503_201f);
        assert_eq!(u32_at(&data, 520).unwrap(), 0x1400_0000);
        assert_eq!(&data[576..608], &hmac_zero(&data[512..576]));
        let sealed = data.clone();
        let second = seal_data(&mut data, "", "arm64e").unwrap();
        assert_eq!(data, sealed);
        assert_eq!(second, report);
    }

    #[test]
    fn fixture_seals_and_reseals_the_real_text_range() {
        let mut data = fixture();
        let report = seal_data(&mut data, "", "arm64e").unwrap();
        let expected = hmac_zero(&data[512..576]);
        assert_eq!(&data[576..608], &expected);
        assert_eq!(report.get("code_file_offset").and_then(Value::as_str), Some("0x200"));
        assert_eq!(report.get("code_bytes").and_then(Value::as_u64), Some(64));
        assert_eq!(report.get("hmac_file_offset").and_then(Value::as_str), Some("0x240"));
        assert_eq!(report.get("static_if_sites_prepatched").and_then(Value::as_u64), Some(0));
        assert_eq!(report.get("runtime_selftests_executed").and_then(Value::as_bool), Some(false));
        let sealed = data.clone();
        let second = seal_data(&mut data, "", "arm64e").unwrap();
        assert_eq!(data, sealed);
        assert_eq!(second, report);
    }

    #[test]
    fn file_seal_writes_the_python_compatible_report_name() {
        let path = temporary();
        let report_path = report_path(&path);
        let _ = std::fs::remove_file(&path);
        let _ = std::fs::remove_file(&report_path);
        std::fs::write(&path, fixture()).unwrap();
        let report = seal_file(&path, "", "arm64e").unwrap();
        assert!(
            report_path.ends_with("oneios-source-crypto-test.macho.crypto-hmac.json")
                || report_path.to_string_lossy().contains(".macho.crypto-hmac.json")
        );
        let written = std::fs::read_to_string(&report_path).unwrap();
        assert_eq!(written, json::dumps(&report, Some(2), false) + "\n");
        let _ = std::fs::remove_file(&path);
        let _ = std::fs::remove_file(&report_path);
    }

    #[test]
    fn unsupported_boot_rewrites_and_non_source_kernels_are_refused() {
        let mut data = fixture();
        assert!(seal_data(&mut data, "validation_disables=1", "arm64e")
            .unwrap_err()
            .to_string()
            .contains("flips static_if keys"));
        assert!(seal_data(&mut data, "", "arm64").unwrap_err().to_string().contains("source-built arm64"));
        data[608] = b'X';
        assert!(seal_data(&mut data, "", "arm64e").unwrap_err().to_string().contains("source-provider bootstrap"));
    }
}
