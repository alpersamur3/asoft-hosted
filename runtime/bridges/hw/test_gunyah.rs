// SPDX-License-Identifier: MIT
//! Host unit tests for the read-only Gunyah / hypervisor readiness probe (`hw/gunyah.rs`).

use super::gunyah::{
    parse_buddyinfo, parse_kernel_version, parse_proc_modules, probe, GunyahDriverFamily, GunyahVerdict,
    HypervisorKind, ProbeOptions, LOCKED_FIRMWARE_MSG,
};
use super::testdir::TempDir;
use std::fs;
use std::os::unix::fs::PermissionsExt;

fn make_executable(path: &str) {
    let mut perms = fs::metadata(path).expect("file exists").permissions();
    perms.set_mode(0o755);
    fs::set_permissions(path, perms).expect("chmod 755");
}

fn seed_ready_root(tmp: &TempDir, root_name: &str, kernel_version: &str, modules: &str, buddyinfo: &str) -> String {
    let root = tmp.at(root_name);
    tmp.put(&format!("{root_name}/dev/gunyah"), b"");
    tmp.put(&format!("{root_name}/dev/gunyah_share"), b"");
    tmp.put(&format!("{root_name}/dev/gh_unmovable"), b"");
    tmp.put(&format!("{root_name}/dev/udmabuf"), b"");
    tmp.put(&format!("{root_name}/sys/module/udmabuf/parameters/size_limit_mb"), "4096\n");
    tmp.put(&format!("{root_name}/sys/module/udmabuf/parameters/list_limit"), "65536\n");
    tmp.put(&format!("{root_name}/proc/version"), kernel_version);
    tmp.put(&format!("{root_name}/proc/modules"), modules);
    tmp.put(&format!("{root_name}/proc/buddyinfo"), buddyinfo);
    tmp.put(
        &format!("{root_name}/proc/meminfo"),
        "MemTotal:       12582912 kB\nMemAvailable:    8388608 kB\nHugePages_Free:        0\nHugepagesize:       2048 kB\n",
    );
    let crosvm = tmp.put(&format!("{root_name}/data/local/tmp/crosvm_out/crosvm"), b"#!/bin/sh\n");
    make_executable(&crosvm);
    root
}

/// Minimal strict RFC 8259 JSON validator (zero external crates) so tests verify `format_json()` output.
struct JsonValidator<'a> {
    bytes: &'a [u8],
    pos: usize,
}

impl<'a> JsonValidator<'a> {
    fn validate(text: &'a str) -> Result<(), String> {
        let mut v = JsonValidator { bytes: text.as_bytes(), pos: 0 };
        v.skip_ws();
        v.parse_value()?;
        v.skip_ws();
        if v.pos != v.bytes.len() {
            return Err(format!("trailing bytes at {}", v.pos));
        }
        Ok(())
    }

    fn peek(&self) -> Option<u8> {
        self.bytes.get(self.pos).copied()
    }

    fn skip_ws(&mut self) {
        while matches!(self.peek(), Some(b' ' | b'\t' | b'\n' | b'\r')) {
            self.pos += 1;
        }
    }

    fn parse_value(&mut self) -> Result<(), String> {
        self.skip_ws();
        match self.peek() {
            Some(b'{') => self.parse_object(),
            Some(b'[') => self.parse_array(),
            Some(b'"') => self.parse_string(),
            Some(b't') => self.expect_lit(b"true"),
            Some(b'f') => self.expect_lit(b"false"),
            Some(b'n') => self.expect_lit(b"null"),
            Some(b'-' | b'0'..=b'9') => self.parse_number(),
            other => Err(format!("unexpected byte {other:?} at {}", self.pos)),
        }
    }

    fn expect_lit(&mut self, lit: &[u8]) -> Result<(), String> {
        if self.bytes.get(self.pos..self.pos + lit.len()) == Some(lit) {
            self.pos += lit.len();
            Ok(())
        } else {
            Err(format!("expected {:?} at {}", std::str::from_utf8(lit), self.pos))
        }
    }

    fn parse_string(&mut self) -> Result<(), String> {
        if self.peek() != Some(b'"') {
            return Err(format!("expected '\"' at {}", self.pos));
        }
        self.pos += 1;
        while let Some(b) = self.peek() {
            self.pos += 1;
            if b == b'"' {
                return Ok(());
            }
            if b == b'\\' {
                let esc = self.peek().ok_or_else(|| "unterminated escape".to_owned())?;
                self.pos += 1;
                match esc {
                    b'"' | b'\\' | b'/' | b'b' | b'f' | b'n' | b'r' | b't' => {}
                    b'u' => {
                        for _ in 0..4 {
                            let h = self.peek().ok_or_else(|| "short \\u escape".to_owned())?;
                            if !h.is_ascii_hexdigit() {
                                return Err(format!("bad hex in \\u at {}", self.pos));
                            }
                            self.pos += 1;
                        }
                    }
                    _ => return Err(format!("bad escape \\{} at {}", esc as char, self.pos)),
                }
            } else if b < 0x20 {
                return Err(format!("unescaped control char at {}", self.pos));
            }
        }
        Err("unterminated string".to_owned())
    }

    fn parse_number(&mut self) -> Result<(), String> {
        if self.peek() == Some(b'-') {
            self.pos += 1;
        }
        let start = self.pos;
        while matches!(self.peek(), Some(b'0'..=b'9')) {
            self.pos += 1;
        }
        if self.pos == start {
            return Err(format!("expected digit at {}", self.pos));
        }
        Ok(())
    }

    fn parse_array(&mut self) -> Result<(), String> {
        self.pos += 1; // '['
        self.skip_ws();
        if self.peek() == Some(b']') {
            self.pos += 1;
            return Ok(());
        }
        loop {
            self.parse_value()?;
            self.skip_ws();
            match self.peek() {
                Some(b',') => self.pos += 1,
                Some(b']') => {
                    self.pos += 1;
                    return Ok(());
                }
                _ => return Err(format!("expected ',' or ']' at {}", self.pos)),
            }
        }
    }

    fn parse_object(&mut self) -> Result<(), String> {
        self.pos += 1; // '{'
        self.skip_ws();
        if self.peek() == Some(b'}') {
            self.pos += 1;
            return Ok(());
        }
        loop {
            self.skip_ws();
            self.parse_string()?;
            self.skip_ws();
            if self.peek() != Some(b':') {
                return Err(format!("expected ':' at {}", self.pos));
            }
            self.pos += 1;
            self.parse_value()?;
            self.skip_ws();
            match self.peek() {
                Some(b',') => self.pos += 1,
                Some(b'}') => {
                    self.pos += 1;
                    return Ok(());
                }
                _ => return Err(format!("expected ',' or '}}' at {}", self.pos)),
            }
        }
    }
}

#[test]
fn locked_s24_ultra_is_blocked() {
    let tmp = TempDir::new("gunyah-s24u-locked");
    let props = tmp.put(
        "s24u.props",
        "[ro.product.model]: [SM-S928B]\n\
         [ro.product.device]: [e3q]\n\
         [ro.board.platform]: [pineapple]\n\
         [ro.soc.model]: [SM8650]\n\
         [ro.boot.flash.locked]: [1]\n\
         [ro.boot.verifiedbootstate]: [green]\n",
    );
    let root = seed_ready_root(
        &tmp,
        "root",
        "Linux version 6.1.115-android14-11-g123456 (build-user@host) #1 SMP PREEMPT\n",
        "gh_rm_drv 16384 0 - Live 0x0\n\
         gunyah_host_share 16384 0 - Live 0x0\n\
         gunyah_kvcalloc 16384 0 - Live 0x0\n\
         udmabuf 16384 0 - Live 0x0\n",
        "Node 0, zone   Normal   10 10 10 10 10 10 10 10 10 1500 500\n",
    );
    let res = probe(&ProbeOptions { host_props: props, host_root: root, ..ProbeOptions::default() }).unwrap();
    assert_eq!(res.verdict, GunyahVerdict::BlockedLockedFirmware);
    assert_eq!(res.selected_hypervisor, HypervisorKind::Gunyah);
    assert!(res.locked_bootloader);
    assert!(res.samsung_sm8650);
    assert_eq!(res.reason, LOCKED_FIRMWARE_MSG);
    assert!(res.reason.contains("VM_AUTH_IMAGE error 6"));
    assert!(res.reason.contains("use xnuhost"));
    assert_eq!(res.kernel.driver_family, GunyahDriverFamily::DownstreamGh);

    let json = res.format_json();
    JsonValidator::validate(&json).expect("valid JSON");
    assert!(json.contains("\"verdict\": \"blocked_locked_firmware\""));
    assert!(json.contains("\"selected_hypervisor\": \"gunyah\""));
    assert!(json.contains("\"ready\": false"));
}

#[test]
fn samsung_sm8650_without_host_share_is_blocked() {
    let tmp = TempDir::new("gunyah-s24u-noshare");
    let props = tmp.put(
        "s24u.props",
        "[ro.product.model]: [SM-S928B]\n\
         [ro.product.device]: [e3q]\n\
         [ro.board.platform]: [pineapple]\n\
         [ro.soc.model]: [SM8650]\n\
         [ro.boot.flash.locked]: [0]\n\
         [ro.boot.verifiedbootstate]: [orange]\n",
    );
    let root = seed_ready_root(
        &tmp,
        "root",
        "Linux version 6.1.115-android14-11 #1 SMP\n",
        "gh_rm_drv 16384 0 - Live 0x0\nudmabuf 16384 0 - Live 0x0\n",
        "Node 0, zone   Normal   10 10 10 10 10 10 10 10 10 1500 500\n",
    );
    let res = probe(&ProbeOptions { host_props: props, host_root: root, ..ProbeOptions::default() }).unwrap();
    assert_eq!(res.verdict, GunyahVerdict::BlockedLockedFirmware);
    assert!(!res.locked_bootloader);
    assert!(res.samsung_sm8650);
}

#[test]
fn unlocked_s25_ultra_gki_6_6_is_ready() {
    let tmp = TempDir::new("gunyah-s25u-ready");
    let props = tmp.put(
        "s25u.props",
        "[ro.product.model]: [SM-S938B]\n\
         [ro.product.device]: [pa3q]\n\
         [ro.board.platform]: [sun]\n\
         [ro.soc.model]: [SM8750]\n\
         [ro.boot.flash.locked]: [0]\n\
         [ro.boot.verifiedbootstate]: [orange]\n",
    );
    let root = seed_ready_root(
        &tmp,
        "root",
        "Linux version 6.6.66-android15-8-gabcdef (build@host) #1 SMP PREEMPT\n",
        "gunyah_loader 24576 0 - Live 0x0\n\
         gunyah_host_share 16384 0 - Live 0x0\n\
         gh_unmovable 16384 0 - Live 0x0\n\
         udmabuf 16384 0 - Live 0x0\n\
         msm_kgsl 524288 12 - Live 0x0\n",
        "Node 0, zone      DMA    1  2  3  4  5  6  7  8  9  500  200\n\
         Node 0, zone   Normal   10 20 30 40 50 60 70 80 90 1000  400\n",
    );
    let res = probe(&ProbeOptions { host_props: props, host_root: root, ..ProbeOptions::default() }).unwrap();
    assert_eq!(res.verdict, GunyahVerdict::Ready);
    assert_eq!(res.selected_hypervisor, HypervisorKind::Gunyah);
    assert_eq!(res.host_name.as_deref(), Some("galaxy-s25-ultra"));
    assert!(!res.locked_bootloader);
    assert!(!res.samsung_sm8650);
    assert_eq!(res.kernel.major, Some(6));
    assert_eq!(res.kernel.minor, Some(6));
    assert_eq!(res.kernel.driver_family, GunyahDriverFamily::UpstreamGunyah);
    assert!(res.devices.gunyah.present && res.devices.gunyah.readable && res.devices.gunyah.writable);
    assert_eq!(res.udmabuf.size_limit_mb, Some(4096));
    assert_eq!(res.udmabuf.list_limit, Some(65536));
    assert!(res.modules.gunyah_loader && res.modules.gunyah_host_share && res.modules.udmabuf && res.modules.msm_kgsl);
    assert!(res.missing_modules.is_empty());
    // order9 = 500 + 1000 = 1500; order10 = 200 + 400 = 600 => 1500 + 600*2 = 2700 2 MiB pages = 5400 MiB
    assert_eq!(res.memory.order9_blocks, 1500);
    assert_eq!(res.memory.order10_blocks, 600);
    assert_eq!(res.memory.buddy_2m_pages, 2700);
    assert_eq!(res.memory.total_2m_mib, 5400);
    assert!(res.crosvm.executable && res.crosvm.path.is_some());

    let report = res.format_report();
    assert!(report.contains("gunyah: verdict=ready"));
    assert!(report.contains("selected_hypervisor=gunyah"));
    assert!(report.contains("total_2m=5400 MiB"));

    let json = res.format_json();
    JsonValidator::validate(&json).expect("valid JSON");
    assert!(json.contains("\"verdict\": \"ready\""));
    assert!(json.contains("\"selected_hypervisor\": \"gunyah\""));
    assert!(json.contains("\"ready\": true"));
    assert!(json.contains("\"total_2m_mib\": 5400"));
}

#[test]
fn gki_6_1_missing_gunyah_kvcalloc_needs_modules() {
    let tmp = TempDir::new("gunyah-gki61-missing");
    let props = tmp.put(
        "dev.props",
        "[ro.product.model]: [Generic-QCOM]\n\
         [ro.soc.model]: [SM8550]\n\
         [ro.boot.flash.locked]: [0]\n\
         [ro.boot.verifiedbootstate]: [orange]\n",
    );
    let root = seed_ready_root(
        &tmp,
        "root",
        "Linux version 6.1.99-android14-11 #1 SMP\n",
        "gh_rm_drv 16384 0 - Live 0x0\n\
         gunyah_host_share 16384 0 - Live 0x0\n\
         udmabuf 16384 0 - Live 0x0\n",
        "Node 0, zone   Normal   0 0 0 0 0 0 0 0 0 1500 200\n",
    );
    let res = probe(&ProbeOptions { host_props: props, host_root: root, ..ProbeOptions::default() }).unwrap();
    assert_eq!(res.verdict, GunyahVerdict::NeedsModules);
    assert_eq!(res.kernel.driver_family, GunyahDriverFamily::DownstreamGh);
    assert_eq!(res.missing_modules, vec!["gunyah_kvcalloc"]);
    assert!(res.reason.contains("gunyah_kvcalloc"));
}

#[test]
fn low_hugepages_and_missing_crosvm_verdicts() {
    let tmp = TempDir::new("gunyah-low-hp");
    let props = tmp.put(
        "s25u.props",
        "[ro.product.model]: [SM-S938B]\n\
         [ro.soc.model]: [SM8750]\n\
         [ro.boot.flash.locked]: [0]\n\
         [ro.boot.verifiedbootstate]: [orange]\n",
    );
    let root = seed_ready_root(
        &tmp,
        "root-low",
        "Linux version 6.6.66-android15-8 #1 SMP\n",
        "gunyah_loader 16384 0 - Live 0x0\n\
         gunyah_host_share 16384 0 - Live 0x0\n\
         udmabuf 16384 0 - Live 0x0\n",
        // 100 order-9 (200 MiB) + 50 order-10 (200 MiB) = 400 MiB < 2048 MiB
        "Node 0, zone   Normal   10 10 10 10 10 10 10 10 10 100 50\n",
    );
    let res =
        probe(&ProbeOptions { host_props: props.clone(), host_root: root.clone(), ..ProbeOptions::default() }).unwrap();
    assert_eq!(res.verdict, GunyahVerdict::LowHugepages);
    assert_eq!(res.memory.total_2m_mib, 400);

    // Removing crosvm shifts verdict to NeedsCrosvm (checked before LowHugepages).
    fs::remove_file(format!("{root}/data/local/tmp/crosvm_out/crosvm")).unwrap();
    let res = probe(&ProbeOptions { host_props: props, host_root: root, ..ProbeOptions::default() }).unwrap();
    assert_eq!(res.verdict, GunyahVerdict::NeedsCrosvm);
    JsonValidator::validate(&res.format_json()).expect("valid JSON");
}

#[test]
fn parsers_handle_edge_cases() {
    let k12 = parse_kernel_version("Linux version 6.12.14-android16-0 #1 SMP");
    assert_eq!((k12.major, k12.minor, k12.patch), (Some(6), Some(12), Some(14)));
    assert_eq!(k12.driver_family, GunyahDriverFamily::UpstreamGunyah);

    let kbad = parse_kernel_version("not a kernel version");
    assert_eq!(kbad.driver_family, GunyahDriverFamily::Unknown);

    let mods = parse_proc_modules("gunyah_loader 1 0\ngunyah_kvcalloc 2 0\n");
    assert!(mods.gunyah_loader && mods.gunyah_kvcalloc && !mods.gunyah_host_share);

    let (o9, o10, pages) =
        parse_buddyinfo("Node 0, zone DMA 0 0 0 0 0 0 0 0 0 4 3\nNode 0, zone Normal 0 0 0 0 0 0 0 0 0 6 2 1\n");
    // order9: 4+6=10, order10: 3+2=5 (10x2M), order11: 1 (4x2M) => total 24x2M
    assert_eq!((o9, o10, pages), (10, 5, 24));
}

#[test]
fn generic_unlocked_phone_kvm_ready_without_gunyah_or_hugepages() {
    let tmp = TempDir::new("kvm-generic-ready");
    let props = tmp.put(
        "pixel.props",
        "[ro.product.model]: [Pixel 9 Pro]\n\
         [ro.product.device]: [caiman]\n\
         [ro.board.platform]: [zuma]\n\
         [ro.soc.model]: [Tensor G4]\n\
         [ro.boot.flash.locked]: [0]\n\
         [ro.boot.verifiedbootstate]: [orange]\n",
    );
    let root = tmp.at("root");
    // Only /dev/kvm R/W + crosvm; NO /dev/gunyah, NO Gunyah modules, 0 hugepages.
    tmp.put("root/dev/kvm", b"");
    tmp.put("root/proc/version", "Linux version 6.6.30-android15-4 #1 SMP PREEMPT\n");
    tmp.put("root/proc/modules", "mali_kbase 524288 2 - Live 0x0\n");
    tmp.put("root/proc/buddyinfo", "Node 0, zone   Normal   100 50 20 10 5 2 1 0 0 0 0\n");
    tmp.put(
        "root/proc/meminfo",
        "MemTotal:       12582912 kB\nMemAvailable:    8388608 kB\nHugePages_Free:        0\nHugepagesize:       2048 kB\n",
    );
    let crosvm = tmp.put("root/apex/com.android.virt/bin/crosvm", b"#!/bin/sh\n");
    make_executable(&crosvm);

    let res =
        probe(&ProbeOptions { host_props: props.clone(), host_root: root.clone(), ..ProbeOptions::default() }).unwrap();
    assert_eq!(res.selected_hypervisor, HypervisorKind::Kvm);
    assert_eq!(res.verdict, GunyahVerdict::Ready);
    assert!(!res.devices.gunyah.present);
    assert!(res.devices.kvm.present && res.devices.kvm.readable && res.devices.kvm.writable);
    assert!(res.missing_modules.is_empty());
    assert_eq!(res.memory.total_2m_mib, 0);
    assert!(res.reason.contains("KVM"), "reason: {}", res.reason);
    assert!(res.reason.contains("Project Treble"), "reason: {}", res.reason);

    let report = res.format_report();
    assert!(report.contains("gunyah: verdict=ready selected_hypervisor=kvm"));

    let json = res.format_json();
    JsonValidator::validate(&json).expect("valid JSON");
    assert!(json.contains("\"verdict\": \"ready\""));
    assert!(json.contains("\"selected_hypervisor\": \"kvm\""));
    assert!(json.contains("\"ready\": true"));

    // Missing crosvm on KVM shifts verdict to NeedsCrosvm while preserving selected_hypervisor == Kvm.
    fs::remove_file(&crosvm).unwrap();
    let res = probe(&ProbeOptions { host_props: props, host_root: root, ..ProbeOptions::default() }).unwrap();
    assert_eq!(res.selected_hypervisor, HypervisorKind::Kvm);
    assert_eq!(res.verdict, GunyahVerdict::NeedsCrosvm);
    JsonValidator::validate(&res.format_json()).expect("valid JSON");
}

#[test]
fn neither_kvm_nor_gunyah_is_unavailable_none() {
    let tmp = TempDir::new("no-hv");
    let root = tmp.at("root");
    tmp.put("root/proc/version", "Linux version 6.6.30-android15-4 #1 SMP\n");
    let res = probe(&ProbeOptions { host_root: root, ..ProbeOptions::default() }).unwrap();
    assert_eq!(res.selected_hypervisor, HypervisorKind::None);
    assert_eq!(res.verdict, GunyahVerdict::Unavailable);
    assert!(res.reason.contains("use xnuhost"));
    let json = res.format_json();
    JsonValidator::validate(&json).expect("valid JSON");
    assert!(json.contains("\"selected_hypervisor\": \"none\""));
}
