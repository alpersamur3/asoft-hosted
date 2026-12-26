// SPDX-License-Identifier: MIT
//! Comprehensive host unit tests for Project Treble subsystem discovery:
//! - Power management, heterogeneous cpufreq clusters, GPU devfreq, cooling devices, and VINTF Power/Thermal/ADPF HALs
//! - Generic evdev capability bitmask parsing (32-bit & 64-bit) and `never_grab` side-key protection
//! - Full HAL readiness matrix across AIDL-only (Android 14–16), HIDL-only (legacy Treble/GSI), DRM-only, and
//!   missing-vendor scenarios (host HAL verdict for booting iOS)
//! - Galaxy S24 Ultra default invariance and zero `/sys/power` touches

use super::host_device::{host_find, HostFacts};
use super::hw_backend::{Backend, Bridge, HwSettings};
use super::testdir::TempDir;
use super::treble::{read_vintf, resolve_auto_backend, GpuAccel, HalTransport, VintfManifest};
use super::treble_hal::{DisplayModeRecommendation, HalReadinessMatrix, SubsystemState, TrebleVerdict};
use super::treble_input::{classify_capabilities, InputInventory, InputRole, SysfsBitmask};
use super::treble_power::{classify_cooling_type, parse_cpu_list, CoolingKind, CpuClusterRole, PowerProfile};
use std::fs;
use std::path::Path;
use xh_core::evdev::codes::{
    ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_PRESSURE, ABS_X, ABS_Y, BTN_STYLUS, BTN_TOOL_PEN, BTN_TOUCH, EV_FF,
    INPUT_PROP_DIRECT, KEY_POWER, KEY_VOLUMEDOWN, KEY_VOLUMEUP,
};

/// Formats a list of set bit positions as Linux's `input_print_bitmap()` writes them (MSB word first, LSB word last).
fn encode_linux_bitmap(bits: &[usize], word_bits: usize, zero_pad_tail: bool) -> String {
    let Some(&max_bit) = bits.iter().max() else {
        return "0".to_owned();
    };
    let nwords = max_bit / word_bits + 1;
    let mut words = vec![0u64; nwords];
    for &b in bits {
        words[b / word_bits] |= 1u64 << (b % word_bits);
    }
    let width = word_bits / 4;
    let mut parts = Vec::with_capacity(nwords);
    for (idx, &w) in words.iter().rev().enumerate() {
        if idx == 0 || !zero_pad_tail {
            parts.push(format!("{w:x}"));
        } else {
            parts.push(format!("{w:0width$x}"));
        }
    }
    parts.join(" ")
}

const AIDL_ANDROID_15_VINTF: &str = r#"<?xml version="1.0" encoding="UTF-8"?>
<manifest version="9.0" type="device" target-level="202404">
    <hal format="aidl">
        <name>android.hardware.power</name>
        <version>5</version>
        <fqname>IPower/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.power.stats</name>
        <version>2</version>
        <fqname>IPowerStats/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.thermal</name>
        <version>2</version>
        <fqname>IThermal/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.graphics.composer3</name>
        <version>3</version>
        <fqname>IComposer/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.graphics.allocator</name>
        <version>2</version>
        <fqname>IAllocator/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.graphics.mapper</name>
        <version>5</version>
        <fqname>IMapper/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.camera.provider</name>
        <version>3</version>
        <fqname>ICameraProvider/internal/0</fqname>
        <fqname>ICameraProvider/external/0</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.audio.core</name>
        <version>2</version>
        <fqname>IModule/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.media.c2</name>
        <version>1</version>
        <fqname>IComponentStore/default</fqname>
        <fqname>IComponentStore/software</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.wifi</name>
        <version>2</version>
        <fqname>IWifi/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.wifi.supplicant</name>
        <version>3</version>
        <fqname>ISupplicant/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.wifi.hostapd</name>
        <version>2</version>
        <fqname>IHostapd/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.bluetooth</name>
        <version>1</version>
        <fqname>IBluetoothHci/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.radio.network</name>
        <version>3</version>
        <fqname>IRadioNetwork/slot1</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.sensors</name>
        <version>2</version>
        <fqname>ISensors/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.vibrator</name>
        <version>2</version>
        <fqname>IVibrator/default</fqname>
    </hal>
</manifest>
"#;

const LEGACY_HIDL_TREBLE_VINTF: &str = r#"<?xml version="1.0" encoding="UTF-8"?>
<manifest version="1.0" type="device" target-level="5">
    <hal format="hidl">
        <name>android.hardware.power</name>
        <transport>hwbinder</transport>
        <version>1.3</version>
        <interface>
            <name>IPower</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.thermal</name>
        <transport>hwbinder</transport>
        <version>2.0</version>
        <interface>
            <name>IThermal</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.graphics.composer</name>
        <transport>hwbinder</transport>
        <version>2.4</version>
        <interface>
            <name>IComposer</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.graphics.allocator</name>
        <transport>hwbinder</transport>
        <version>4.0</version>
        <interface>
            <name>IAllocator</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.camera.provider</name>
        <transport>hwbinder</transport>
        <version>2.6</version>
        <fqname>@2.6::ICameraProvider/legacy/0</fqname>
    </hal>
    <hal format="hidl">
        <name>android.hardware.audio</name>
        <transport>hwbinder</transport>
        <version>7.0</version>
        <interface>
            <name>IDevicesFactory</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.media.c2</name>
        <transport>hwbinder</transport>
        <version>1.2</version>
        <interface>
            <name>IComponentStore</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.bluetooth</name>
        <transport>hwbinder</transport>
        <version>1.1</version>
        <interface>
            <name>IBluetoothHci</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.wifi.supplicant</name>
        <transport>hwbinder</transport>
        <version>1.4</version>
        <interface>
            <name>ISupplicant</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.sensors</name>
        <transport>hwbinder</transport>
        <version>2.1</version>
        <interface>
            <name>ISensors</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.vibrator</name>
        <transport>hwbinder</transport>
        <version>1.3</version>
        <interface>
            <name>IVibrator</name>
            <instance>default</instance>
        </interface>
    </hal>
</manifest>
"#;

struct PolicySpec<'a> {
    idx: u32,
    cpus: &'a str,
    min_khz: u64,
    max_khz: u64,
    gov: &'a str,
    avail: &'a str,
}

fn put_policy(tmp: &TempDir, prefix: &str, spec: PolicySpec<'_>) {
    let base = format!("{prefix}/sys/devices/system/cpu/cpufreq/policy{}", spec.idx);
    tmp.put(&format!("{base}/related_cpus"), format!("{}\n", spec.cpus));
    tmp.put(&format!("{base}/cpuinfo_min_freq"), format!("{}\n", spec.min_khz));
    tmp.put(&format!("{base}/cpuinfo_max_freq"), format!("{}\n", spec.max_khz));
    tmp.put(&format!("{base}/scaling_governor"), format!("{}\n", spec.gov));
    tmp.put(&format!("{base}/scaling_available_governors"), format!("{}\n", spec.avail));
}

#[test]
fn power_profile_qualcomm_four_cluster_kgsl_and_adpf() {
    let tmp = TempDir::new("pwr-qcom");
    let root = tmp.at("qcom");
    tmp.put("qcom/vendor/etc/vintf/manifest.xml", AIDL_ANDROID_15_VINTF);

    // Qualcomm SM8650-like 4-tier topology (2 little + 2 mid + 3 big + 1 prime).
    put_policy(
        &tmp,
        "qcom",
        PolicySpec {
            idx: 0,
            cpus: "0 1",
            min_khz: 300_000,
            max_khz: 2_265_600,
            gov: "walt",
            avail: "walt performance powersave",
        },
    );
    put_policy(
        &tmp,
        "qcom",
        PolicySpec {
            idx: 2,
            cpus: "2 3 4",
            min_khz: 499_200,
            max_khz: 3_148_800,
            gov: "walt",
            avail: "walt performance",
        },
    );
    put_policy(
        &tmp,
        "qcom",
        PolicySpec {
            idx: 5,
            cpus: "5 6",
            min_khz: 499_200,
            max_khz: 2_956_800,
            gov: "walt",
            avail: "walt performance",
        },
    );
    put_policy(
        &tmp,
        "qcom",
        PolicySpec { idx: 7, cpus: "7", min_khz: 691_200, max_khz: 3_398_400, gov: "walt", avail: "walt performance" },
    );

    // KGSL GPU devfreq node + a non-GPU devfreq node that must be ignored.
    tmp.put("qcom/sys/class/kgsl/kgsl-3d0/devfreq/min_freq", "220000000\n");
    tmp.put("qcom/sys/class/kgsl/kgsl-3d0/devfreq/max_freq", "1000000000\n");
    tmp.put("qcom/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq", "510000000\n");
    tmp.put("qcom/sys/class/kgsl/kgsl-3d0/devfreq/governor", "msm-adreno-tz\n");
    tmp.put("qcom/sys/class/devfreq/soc:qcom,cpu-llcc-ddr-bw/cur_freq", "1000\n");

    // Cooling devices.
    tmp.put("qcom/sys/class/thermal/cooling_device0/type", "cpu-cluster0\n");
    tmp.put("qcom/sys/class/thermal/cooling_device0/cur_state", "0\n");
    tmp.put("qcom/sys/class/thermal/cooling_device0/max_state", "12\n");
    tmp.put("qcom/sys/class/thermal/cooling_device1/type", "kgsl-pwrlevel\n");
    tmp.put("qcom/sys/class/thermal/cooling_device1/cur_state", "1\n");
    tmp.put("qcom/sys/class/thermal/cooling_device1/max_state", "8\n");
    tmp.put("qcom/sys/class/thermal/cooling_device2/type", "battery-charger\n");
    tmp.put("qcom/sys/class/thermal/cooling_device2/cur_state", "0\n");
    tmp.put("qcom/sys/class/thermal/cooling_device2/max_state", "5\n");

    let vintf = read_vintf(&root);
    let profile = PowerProfile::probe_in(Path::new(&root), &vintf);

    assert_eq!(profile.cpu_policies.len(), 4);
    assert_eq!(profile.cpu_policies[0].role, CpuClusterRole::Little);
    assert_eq!(profile.cpu_policies[1].role, CpuClusterRole::Big);
    assert_eq!(profile.cpu_policies[2].role, CpuClusterRole::Mid);
    assert_eq!(profile.cpu_policies[3].role, CpuClusterRole::Prime);
    assert_eq!(profile.cpu_policies[1].related_cpus, [2, 3, 4]);
    assert_eq!(profile.cpu_policies[0].available_governors, ["walt", "performance", "powersave"]);

    assert_eq!(profile.gpu_devfreq.len(), 1);
    assert_eq!(profile.gpu_devfreq[0].name, "kgsl-3d0");
    assert_eq!(profile.gpu_devfreq[0].max_freq_hz, Some(1_000_000_000));
    assert_eq!(profile.gpu_devfreq[0].governor.as_deref(), Some("msm-adreno-tz"));

    assert_eq!(profile.cooling_devices.len(), 3);
    assert_eq!(profile.cooling_devices[0].category, CoolingKind::Cpu);
    assert_eq!(profile.cooling_devices[1].category, CoolingKind::Gpu);
    assert_eq!(profile.cooling_devices[2].category, CoolingKind::Battery);
    assert_eq!(classify_cooling_type("lcd-backlight-cdev"), CoolingKind::Display);
    assert_eq!(classify_cooling_type("pwm-fan"), CoolingKind::Fan);

    assert_eq!(profile.hals.power_hal, HalTransport::Aidl);
    assert_eq!(profile.hals.power_aidl_version, Some(5));
    assert_eq!(profile.hals.power_stats_hal, HalTransport::Aidl);
    assert_eq!(profile.hals.thermal_hal, HalTransport::Aidl);
    assert!(profile.hals.adpf_hint_session);

    // Strictly read-only: `/sys/power` is never created or written.
    assert!(!Path::new(&root).join("sys/power").exists());

    let report = profile.format_report();
    assert!(report.contains("adpf=yes"), "{report}");
    assert!(report.contains("msm-adreno-tz"), "{report}");
    assert!(report.contains("prime"), "{report}");
}

#[test]
fn power_profile_tensor_and_mediatek_clusters_and_devfreq() {
    let tmp = TempDir::new("pwr-socs");

    // 1. Google Tensor G4 (3 tiers: 4 little + 3 mid + 1 prime) + Mali devfreq.
    let px = tmp.at("pixel");
    put_policy(
        &tmp,
        "pixel",
        PolicySpec {
            idx: 0,
            cpus: "0-3",
            min_khz: 400_000,
            max_khz: 1_950_000,
            gov: "sched_pixel",
            avail: "sched_pixel performance",
        },
    );
    put_policy(
        &tmp,
        "pixel",
        PolicySpec {
            idx: 4,
            cpus: "4-6",
            min_khz: 500_000,
            max_khz: 2_600_000,
            gov: "sched_pixel",
            avail: "sched_pixel performance",
        },
    );
    put_policy(
        &tmp,
        "pixel",
        PolicySpec {
            idx: 7,
            cpus: "7",
            min_khz: 700_000,
            max_khz: 3_100_000,
            gov: "sched_pixel",
            avail: "sched_pixel performance",
        },
    );
    tmp.put("pixel/sys/class/devfreq/1c500000.mali/min_freq", "150000000\n");
    tmp.put("pixel/sys/class/devfreq/1c500000.mali/max_freq", "940000000\n");
    tmp.put("pixel/sys/class/devfreq/1c500000.mali/cur_freq", "400000000\n");
    tmp.put("pixel/sys/class/devfreq/1c500000.mali/governor", "simple_ondemand\n");

    let px_p = PowerProfile::probe_in(Path::new(&px), &VintfManifest::default());
    assert_eq!(
        px_p.cpu_policies.iter().map(|p| p.role).collect::<Vec<_>>(),
        [CpuClusterRole::Little, CpuClusterRole::Mid, CpuClusterRole::Prime]
    );
    assert_eq!(px_p.gpu_devfreq.len(), 1);
    assert_eq!(px_p.gpu_devfreq[0].name, "1c500000.mali");
    assert_eq!(px_p.gpu_devfreq[0].max_freq_hz, Some(940_000_000));

    // 2. MediaTek 2-cluster (4 little + 4 big) + HIDL thermal 2.0 (no ADPF).
    let mtk = tmp.at("mtk");
    tmp.put("mtk/vendor/etc/vintf/manifest.xml", LEGACY_HIDL_TREBLE_VINTF);
    put_policy(
        &tmp,
        "mtk",
        PolicySpec {
            idx: 0,
            cpus: "0-3",
            min_khz: 500_000,
            max_khz: 2_000_000,
            gov: "schedutil",
            avail: "schedutil performance",
        },
    );
    put_policy(
        &tmp,
        "mtk",
        PolicySpec {
            idx: 4,
            cpus: "4-7",
            min_khz: 700_000,
            max_khz: 2_600_000,
            gov: "schedutil",
            avail: "schedutil performance",
        },
    );
    tmp.put("mtk/sys/class/devfreq/13000000.mali/cur_freq", "600000000\n");
    let mtk_vintf = read_vintf(&mtk);
    let mtk_p = PowerProfile::probe_in(Path::new(&mtk), &mtk_vintf);
    assert_eq!(
        mtk_p.cpu_policies.iter().map(|p| p.role).collect::<Vec<_>>(),
        [CpuClusterRole::Little, CpuClusterRole::Big]
    );
    assert_eq!(mtk_p.hals.power_hal, HalTransport::Hidl);
    assert_eq!(mtk_p.hals.thermal_hal, HalTransport::Hidl);
    assert_eq!(mtk_p.hals.thermal_hidl_versions, ["2.0"]);
    assert!(!mtk_p.hals.adpf_hint_session);

    // 3. 3-tier with multi-core top cluster (4+2+2) -> Little / Mid / Big.
    let tri = tmp.at("tri");
    put_policy(
        &tmp,
        "tri",
        PolicySpec { idx: 0, cpus: "0-3", min_khz: 300_000, max_khz: 1_800_000, gov: "schedutil", avail: "schedutil" },
    );
    put_policy(
        &tmp,
        "tri",
        PolicySpec { idx: 4, cpus: "4-5", min_khz: 500_000, max_khz: 2_400_000, gov: "schedutil", avail: "schedutil" },
    );
    put_policy(
        &tmp,
        "tri",
        PolicySpec { idx: 6, cpus: "6-7", min_khz: 700_000, max_khz: 3_000_000, gov: "schedutil", avail: "schedutil" },
    );
    let tri_p = PowerProfile::probe_in(Path::new(&tri), &VintfManifest::default());
    assert_eq!(
        tri_p.cpu_policies.iter().map(|p| p.role).collect::<Vec<_>>(),
        [CpuClusterRole::Little, CpuClusterRole::Mid, CpuClusterRole::Big]
    );

    // 4. CPU list parser edge cases.
    assert_eq!(parse_cpu_list("0-1, 4 5-6"), [0, 1, 4, 5, 6]);
    assert_eq!(parse_cpu_list("bad 2-2"), [2]);
}

#[test]
fn sysfs_bitmask_64bit_and_32bit_parsing() {
    // 64-bit BTN_TOUCH (0x14a = 330 = 5 * 64 + 10) -> "400 0 0 0 0 0"
    let touch_64_str = encode_linux_bitmap(&[usize::from(BTN_TOUCH)], 64, false);
    assert_eq!(touch_64_str, "400 0 0 0 0 0");
    let touch_64 = SysfsBitmask::parse_64(&touch_64_str);
    assert!(touch_64.test(usize::from(BTN_TOUCH)));
    assert!(!touch_64.test(usize::from(KEY_POWER)));

    // 32-bit BTN_TOUCH (330 = 10 * 32 + 10) -> 11 words
    let touch_32_str = encode_linux_bitmap(&[usize::from(BTN_TOUCH)], 32, false);
    assert_eq!(touch_32_str.split_whitespace().count(), 11);
    let touch_32 = SysfsBitmask::parse_32(&touch_32_str);
    assert!(touch_32.test(usize::from(BTN_TOUCH)));
    assert!(!touch_32.test(usize::from(BTN_TOOL_PEN)));

    // 32-bit zero-padded multi-word mask auto-detected by SysfsBitmask::parse().
    let side_32_padded = encode_linux_bitmap(
        &[usize::from(KEY_VOLUMEDOWN), usize::from(KEY_VOLUMEUP), usize::from(KEY_POWER)],
        32,
        true,
    );
    let parsed_32 = SysfsBitmask::parse(&side_32_padded);
    assert_eq!(parsed_32.word_bits(), 32);
    assert!(parsed_32.test(usize::from(KEY_VOLUMEDOWN)));
    assert!(parsed_32.test(usize::from(KEY_VOLUMEUP)));
    assert!(parsed_32.test(usize::from(KEY_POWER)));

    // 64-bit multi-word mask with >8 hex digits auto-detected as 64-bit.
    let side_64 = encode_linux_bitmap(
        &[usize::from(KEY_VOLUMEDOWN), usize::from(KEY_VOLUMEUP), usize::from(KEY_POWER)],
        64,
        false,
    );
    let parsed_64 = SysfsBitmask::parse(&side_64);
    assert_eq!(parsed_64.word_bits(), 64);
    assert!(parsed_64.test(usize::from(KEY_VOLUMEDOWN)));
    assert!(parsed_64.test(usize::from(KEY_VOLUMEUP)));
    assert!(parsed_64.test(usize::from(KEY_POWER)));

    // Malformed hex string never panics and yields an empty bitmask.
    let bad = SysfsBitmask::parse("not_hex_at_all");
    assert!(bad.is_empty());
    assert!(!bad.test(0));
}

struct InputDevSpec<'a> {
    idx: u32,
    name: &'a str,
    word_bits: usize,
    zero_pad_tail: bool,
    ev: &'a [usize],
    abs: &'a [usize],
    key: &'a [usize],
    props: &'a [usize],
}

fn write_input_dev(tmp: &TempDir, prefix: &str, spec: InputDevSpec<'_>) {
    let base = format!("{prefix}/sys/class/input/event{}/device", spec.idx);
    tmp.put(&format!("{base}/name"), format!("{}\n", spec.name));
    tmp.put(
        &format!("{base}/capabilities/ev"),
        format!("{}\n", encode_linux_bitmap(spec.ev, spec.word_bits, spec.zero_pad_tail)),
    );
    tmp.put(
        &format!("{base}/capabilities/abs"),
        format!("{}\n", encode_linux_bitmap(spec.abs, spec.word_bits, spec.zero_pad_tail)),
    );
    tmp.put(
        &format!("{base}/capabilities/key"),
        format!("{}\n", encode_linux_bitmap(spec.key, spec.word_bits, spec.zero_pad_tail)),
    );
    tmp.put(
        &format!("{base}/properties"),
        format!("{}\n", encode_linux_bitmap(spec.props, spec.word_bits, spec.zero_pad_tail)),
    );
}

#[test]
fn input_classifier_64bit_and_32bit_and_side_keys_never_grab() {
    let tmp = TempDir::new("inp");

    // 1. 64-bit generic Treble device tree (non-Samsung names: goodix_ts, wacom_usi, gpio-keys, pmic_pon, kbd, pad, ff).
    let root64 = tmp.at("dev64");
    write_input_dev(
        &tmp,
        "dev64",
        InputDevSpec {
            idx: 0,
            name: "pm8941_pwrkey",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1],
            abs: &[],
            key: &[usize::from(KEY_POWER)],
            props: &[],
        },
    );
    write_input_dev(
        &tmp,
        "dev64",
        InputDevSpec {
            idx: 1,
            name: "gpio-keys",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1],
            abs: &[],
            key: &[usize::from(KEY_VOLUMEDOWN), usize::from(KEY_VOLUMEUP)],
            props: &[],
        },
    );
    write_input_dev(
        &tmp,
        "dev64",
        InputDevSpec {
            idx: 2,
            name: "goodix_ts",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1, 3],
            abs: &[usize::from(ABS_MT_POSITION_X), usize::from(ABS_MT_POSITION_Y)],
            key: &[usize::from(BTN_TOUCH)],
            props: &[usize::from(INPUT_PROP_DIRECT)],
        },
    );
    write_input_dev(
        &tmp,
        "dev64",
        InputDevSpec {
            idx: 3,
            name: "usi_stylus_digitizer",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1, 3],
            abs: &[usize::from(ABS_X), usize::from(ABS_Y), usize::from(ABS_PRESSURE)],
            key: &[usize::from(BTN_TOUCH), usize::from(BTN_TOOL_PEN), usize::from(BTN_STYLUS)],
            props: &[usize::from(INPUT_PROP_DIRECT)],
        },
    );
    write_input_dev(
        &tmp,
        "dev64",
        InputDevSpec {
            idx: 4,
            name: "generic_usb_keyboard",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1],
            abs: &[],
            key: &[28, 30, 44, 57], // KEY_ENTER, KEY_A, KEY_Z, KEY_SPACE
            props: &[],
        },
    );
    write_input_dev(
        &tmp,
        "dev64",
        InputDevSpec {
            idx: 5,
            name: "bt_gamepad",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1, 3],
            abs: &[0, 1],
            key: &[0x130, 0x131],
            props: &[],
        },
    );
    write_input_dev(
        &tmp,
        "dev64",
        InputDevSpec {
            idx: 6,
            name: "qcom_haptics",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[usize::from(EV_FF)],
            abs: &[],
            key: &[],
            props: &[],
        },
    );
    // Hybrid DT2W panel (e.g. real Mi A3 FocalTech fts_ts): advertises touchscreen bits PLUS KEY_POWER for
    // double-tap-to-wake -> classified as Touchscreen so Treble sees the panel, while never_grab=true stays set!
    write_input_dev(
        &tmp,
        "dev64",
        InputDevSpec {
            idx: 7,
            name: "hybrid_panel_with_power",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1, 3],
            abs: &[usize::from(ABS_MT_POSITION_X), usize::from(ABS_MT_POSITION_Y)],
            key: &[usize::from(BTN_TOUCH), usize::from(KEY_POWER)],
            props: &[usize::from(INPUT_PROP_DIRECT)],
        },
    );

    let inv64 = InputInventory::probe_in(Path::new(&root64));
    assert_eq!(inv64.devices.len(), 8);
    assert_eq!(inv64.devices[0].role, InputRole::SideKeys);
    assert!(inv64.devices[0].never_grab);
    assert_eq!(inv64.devices[1].role, InputRole::SideKeys);
    assert!(inv64.devices[1].never_grab);
    assert_eq!(inv64.devices[2].role, InputRole::Touchscreen);
    assert!(!inv64.devices[2].never_grab);
    assert!(inv64.devices[2].has_multitouch);
    assert_eq!(inv64.devices[3].role, InputRole::Stylus);
    assert!(!inv64.devices[3].never_grab);
    assert!(inv64.devices[3].has_pressure);
    assert_eq!(inv64.devices[4].role, InputRole::Keyboard);
    assert_eq!(inv64.devices[5].role, InputRole::Gamepad);
    assert_eq!(inv64.devices[6].role, InputRole::Other);
    assert!(inv64.devices[6].has_ff);
    assert_eq!(inv64.devices[7].role, InputRole::Touchscreen);
    assert!(inv64.devices[7].never_grab);
    assert_eq!(inv64.touchscreens().len(), 2);
    assert_eq!(inv64.styluses().len(), 1);
    assert_eq!(inv64.side_key_devices().len(), 3);
    assert!(inv64.side_key_devices().iter().all(|d| d.never_grab));

    let report = inv64.format_report();
    assert!(report.contains("never_grab"), "{report}");
    assert!(report.contains("KEY_POWER"), "{report}");
    assert!(report.contains("KEY_VOLUMEUP"), "{report}");

    // 2. 32-bit kernel bitmasks (auto-detected from 2-word `abs` for touchscreen and zero-padded `key` for side keys).
    let root32 = tmp.at("dev32");
    write_input_dev(
        &tmp,
        "dev32",
        InputDevSpec {
            idx: 0,
            name: "mtk_kpd",
            word_bits: 32,
            zero_pad_tail: true,
            ev: &[1],
            abs: &[],
            key: &[usize::from(KEY_VOLUMEDOWN), usize::from(KEY_VOLUMEUP), usize::from(KEY_POWER)],
            props: &[],
        },
    );
    write_input_dev(
        &tmp,
        "dev32",
        InputDevSpec {
            idx: 1,
            name: "fts_ts_32",
            word_bits: 32,
            zero_pad_tail: false,
            ev: &[1, 3],
            abs: &[usize::from(ABS_MT_POSITION_X), usize::from(ABS_MT_POSITION_Y)],
            key: &[usize::from(BTN_TOUCH)],
            props: &[usize::from(INPUT_PROP_DIRECT)],
        },
    );
    let inv32 = InputInventory::probe_in(Path::new(&root32));
    assert_eq!(inv32.devices.len(), 2);
    assert_eq!(inv32.devices[0].role, InputRole::SideKeys);
    assert!(inv32.devices[0].never_grab);
    assert_eq!(inv32.devices[0].word_bits, 32);
    assert_eq!(inv32.devices[1].role, InputRole::Touchscreen);
    assert!(!inv32.devices[1].never_grab);
    assert_eq!(inv32.devices[1].word_bits, 32);

    // 3. Direct classify_capabilities check: single-axis touchscreen without MT works too.
    let (role, never_grab, _) = classify_capabilities(
        &SysfsBitmask::parse_64("b"),
        &SysfsBitmask::parse_64(&encode_linux_bitmap(&[usize::from(ABS_X), usize::from(ABS_Y)], 64, false)),
        &SysfsBitmask::parse_64(&encode_linux_bitmap(&[usize::from(BTN_TOUCH)], 64, false)),
        &SysfsBitmask::parse_64(&encode_linux_bitmap(&[usize::from(INPUT_PROP_DIRECT)], 64, false)),
    );
    assert_eq!(role, InputRole::Touchscreen);
    assert!(!never_grab);
}

#[test]
fn hal_readiness_matrix_aidl_only_hidl_only_drm_and_missing_vendor() {
    let tmp = TempDir::new("hal");

    // 1. AIDL-only Android 15 device (no /dev/hwbinder needed -> Ready!).
    let aidl = tmp.at("aidl15");
    tmp.put("aidl15/dev/binder", "");
    tmp.put("aidl15/dev/kgsl-3d0", "");
    tmp.put("aidl15/dev/udmabuf", "");
    tmp.put("aidl15/vendor/lib64/hw/vulkan.adreno.so", "");
    tmp.put("aidl15/vendor/etc/vintf/manifest.xml", AIDL_ANDROID_15_VINTF);
    tmp.put("aidl15/system/lib64/libaaudio.so", "");
    tmp.put("aidl15/system/lib64/libmediandk.so", "");
    fs::create_dir_all(format!("{aidl}/sys/class/net/wlan0/phy80211")).unwrap();
    write_input_dev(
        &tmp,
        "aidl15",
        InputDevSpec {
            idx: 0,
            name: "ts",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1, 3],
            abs: &[usize::from(ABS_MT_POSITION_X), usize::from(ABS_MT_POSITION_Y)],
            key: &[usize::from(BTN_TOUCH)],
            props: &[usize::from(INPUT_PROP_DIRECT)],
        },
    );
    write_input_dev(
        &tmp,
        "aidl15",
        InputDevSpec {
            idx: 1,
            name: "keys",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1],
            abs: &[],
            key: &[usize::from(KEY_POWER)],
            props: &[],
        },
    );

    let vintf_a = read_vintf(&aidl);
    let inp_a = InputInventory::probe_in(Path::new(&aidl));
    let m_a = HalReadinessMatrix::probe_in(Path::new(&aidl), &vintf_a, &inp_a);
    assert_eq!(m_a.graphics.state, SubsystemState::Ready);
    assert_eq!(m_a.graphics.display_mode, DisplayModeRecommendation::SurfaceFlinger);
    assert_eq!(m_a.graphics.composer, HalTransport::Aidl);
    assert_eq!(m_a.graphics.allocator, HalTransport::Aidl);
    assert_eq!(m_a.graphics.mapper, HalTransport::Aidl);
    assert_eq!(m_a.graphics.gpu_accel, GpuAccel::KgslAdreno);
    assert_eq!(m_a.camera.state, SubsystemState::Ready);
    assert!(!m_a.camera.hidl_fallback_only);
    assert_eq!(
        m_a.camera.primary_instance.as_deref(),
        Some("android.hardware.camera.provider.ICameraProvider/internal/0")
    );
    assert_eq!(m_a.audio_media.state, SubsystemState::Ready);
    assert!(m_a.audio_media.has_libaaudio && m_a.audio_media.has_libmediandk);
    assert_eq!(m_a.audio_media.codec2_stores, ["default", "software"]);
    assert_eq!(m_a.connectivity.state, SubsystemState::Ready);
    assert_eq!(m_a.connectivity.radio_hal, HalTransport::Aidl);
    assert_eq!(m_a.sensors_haptics.state, SubsystemState::Ready);
    assert_eq!(m_a.host_hal.verdict, TrebleVerdict::Ready);
    assert!(m_a.host_hal.verdict.is_ready());

    // 2. Legacy HIDL-only Treble/GSI: first WITHOUT /dev/hwbinder (Degraded), then WITH /dev/hwbinder (Ready).
    let hidl = tmp.at("hidl");
    tmp.put("hidl/dev/binder", "");
    tmp.put("hidl/dev/mali0", "");
    tmp.put("hidl/vendor/etc/vintf/manifest.xml", LEGACY_HIDL_TREBLE_VINTF);
    write_input_dev(
        &tmp,
        "hidl",
        InputDevSpec {
            idx: 0,
            name: "touch",
            word_bits: 64,
            zero_pad_tail: false,
            ev: &[1, 3],
            abs: &[usize::from(ABS_MT_POSITION_X), usize::from(ABS_MT_POSITION_Y)],
            key: &[usize::from(BTN_TOUCH)],
            props: &[usize::from(INPUT_PROP_DIRECT)],
        },
    );
    let vintf_h = read_vintf(&hidl);
    let inp_h = InputInventory::probe_in(Path::new(&hidl));
    let m_h_no_hw = HalReadinessMatrix::probe_in(Path::new(&hidl), &vintf_h, &inp_h);
    assert_eq!(m_h_no_hw.camera.state, SubsystemState::Degraded);
    assert!(m_h_no_hw.camera.hidl_fallback_only);
    assert_eq!(m_h_no_hw.connectivity.bluetooth_hal, HalTransport::Hidl);
    assert_eq!(m_h_no_hw.connectivity.bluetooth_hidl_versions, ["1.1"]);
    assert!(matches!(m_h_no_hw.host_hal.verdict, TrebleVerdict::Degraded(_)));
    assert!(
        m_h_no_hw.host_hal.verdict.reasons().iter().any(|r| r.contains("/dev/hwbinder")),
        "{:?}",
        m_h_no_hw.host_hal.verdict
    );

    tmp.put("hidl/dev/hwbinder", "");
    let m_h_ok = HalReadinessMatrix::probe_in(Path::new(&hidl), &vintf_h, &inp_h);
    assert_eq!(m_h_ok.host_hal.verdict, TrebleVerdict::Ready);

    // 3. DRM/KMS mode recommendation when composer HAL is absent but DRM panel + render node exist.
    let drm = tmp.at("drm");
    tmp.put("drm/dev/dri/card0", "");
    tmp.put("drm/dev/dri/renderD128", "");
    tmp.put("drm/sys/class/drm/renderD128/device/uevent", "DRIVER=panfrost\n");
    tmp.put("drm/sys/class/drm/card0-DSI-1/status", "connected\n");
    tmp.put("drm/sys/class/drm/card0-DSI-1/modes", "1080x2400\n");
    let m_drm = HalReadinessMatrix::probe_in(Path::new(&drm), &VintfManifest::default(), &InputInventory::default());
    assert_eq!(m_drm.graphics.display_mode, DisplayModeRecommendation::DrmKms);
    assert_eq!(m_drm.graphics.state, SubsystemState::Ready);

    // 4. Missing-vendor scenario (empty root) -> Missing with explicit reasons.
    let empty = tmp.at("empty");
    fs::create_dir_all(&empty).unwrap();
    let m_empty =
        HalReadinessMatrix::probe_in(Path::new(&empty), &VintfManifest::default(), &InputInventory::default());
    assert_eq!(m_empty.graphics.state, SubsystemState::Missing);
    assert_eq!(m_empty.camera.state, SubsystemState::Missing);
    assert_eq!(m_empty.audio_media.state, SubsystemState::Missing);
    assert_eq!(m_empty.connectivity.state, SubsystemState::Missing);
    assert_eq!(m_empty.sensors_haptics.state, SubsystemState::Missing);
    assert!(matches!(m_empty.host_hal.verdict, TrebleVerdict::Missing(_)));
    let reasons = m_empty.host_hal.verdict.reasons();
    assert!(reasons.iter().any(|r| r.contains("/dev/binder")), "{reasons:?}");
    assert!(reasons.iter().any(|r| r.contains("/vendor/etc/vintf/")), "{reasons:?}");
    assert!(reasons.iter().any(|r| r.contains("display/GPU")), "{reasons:?}");
    let report = m_empty.format_report();
    assert!(report.contains("treble host-hal: missing"), "{report}");
}

#[test]
fn s24_ultra_defaults_remain_invariant() {
    let s24 = host_find("galaxy-s24-ultra").expect("S24 Ultra host table entry must remain present");
    let facts = HostFacts {
        model: "SM-S928B".into(),
        device: "e3q".into(),
        platform: "pineapple".into(),
        soc_model: "SM8650".into(),
        soc_manufacturer: "QTI".into(),
        props: true,
        ..HostFacts::default()
    };
    assert_eq!(resolve_auto_backend(&facts, Some(s24)), Backend::Samsung);

    let default_settings = HwSettings::default();
    assert_eq!(default_settings.fallback, None);
    for bridge in Bridge::ALL {
        assert_eq!(default_settings.choose(bridge, Backend::Unset), (Backend::Samsung, "the default".to_owned()));
    }
}
