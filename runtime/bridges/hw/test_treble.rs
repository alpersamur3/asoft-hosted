// SPDX-License-Identifier: MIT
//! Host unit tests for Project Treble / GSI capability probing, VINTF manifest parsing, multi-SoC thermal/power/
//! backlight/GPU/DRM/Wi-Fi classifiers, `hw-backend=auto` resolution, and S24 Ultra default invariance.

use super::host_device::{host_choose, host_find, host_table, HostFacts};
use super::hw_backend::{Backend, Bridge, HwSettings};
use super::testdir::TempDir;
use super::treble::*;
use super::treble_hal::{HalReadinessMatrix, SubsystemState, TrebleVerdict};
use super::treble_input::{InputInventory, InputRole};
use std::fs;
use std::path::{Path, PathBuf};
use xh_core::evdev::codes::{
    ABS_MT_POSITION_X, ABS_MT_POSITION_Y, BTN_TOUCH, INPUT_PROP_DIRECT, KEY_POWER, KEY_VOLUMEDOWN, KEY_VOLUMEUP,
};

const QUALCOMM_VINTF: &str = r#"<?xml version="1.0" encoding="UTF-8"?>
<manifest version="8.0" type="device" target-level="8">
    <!-- Qualcomm Snapdragon AIDL + HIDL mixed manifest -->
    <hal format="aidl">
        <name>android.hardware.health</name>
        <version>3</version>
        <fqname>IHealth/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.thermal</name>
        <version>2</version>
        <fqname>IThermal/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.power</name>
        <version>5</version>
        <fqname>IPower/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.vibrator</name>
        <version>2</version>
        <fqname>IVibrator/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.camera.provider</name>
        <version>2</version>
        <fqname>ICameraProvider/internal/0</fqname>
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
    <hal format="aidl">
        <name>android.hardware.wifi.supplicant</name>
        <version>3</version>
        <fqname>ISupplicant/default</fqname>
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
        <name>android.hardware.media.c2</name>
        <version>1</version>
        <fqname>IComponentStore/default</fqname>
    </hal>
</manifest>
"#;

const PIXEL_TENSOR_VINTF: &str = r#"
<manifest version="9.0" type="device">
    <hal format="aidl">
        <name>android.hardware.camera.provider</name>
        <version>3</version>
        <interface>
            <name>ICameraProvider</name>
            <instance>internal/0</instance>
            <instance>external/0</instance>
        </interface>
    </hal>
    <hal format="aidl">
        <name>android.hardware.bluetooth</name>
        <version>1</version>
        <fqname>IBluetoothHci/default</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.sensors</name>
        <version>2</version>
        <fqname>ISensors/default</fqname>
    </hal>
</manifest>
"#;

const MEDIATEK_HIDL_FRAGMENT: &str = r#"
<manifest version="1.0" type="device">
    <hal format="hidl">
        <name>android.hardware.camera.provider</name>
        <transport>hwbinder</transport>
        <fqname>@2.7::ICameraProvider/internal/0</fqname>
        <fqname>@2.7::ICameraProvider/legacy/0</fqname>
    </hal>
    <hal format="aidl">
        <name>android.hardware.camera.provider</name>
        <version>1</version>
        <fqname>ICameraProvider/legacy/0</fqname>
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
</manifest>
"#;

#[test]
fn vintf_parsing_aidl_hidl_fragments_and_malformed() {
    let entries = parse_vintf_xml(QUALCOMM_VINTF);
    assert_eq!(entries.len(), 10);
    assert_eq!(entries[0].name, "android.hardware.health");
    assert_eq!(entries[0].format, HalFormat::Aidl);
    assert_eq!(entries[0].version, "3");
    assert_eq!(entries[0].instances, ["android.hardware.health.IHealth/default"]);
    assert_eq!(entries[5].name, "android.hardware.bluetooth");
    assert_eq!(entries[5].format, HalFormat::Hidl);
    assert_eq!(entries[5].instances, ["android.hardware.bluetooth@1.1::IBluetoothHci/default"]);

    // Malformed / truncated / commented-out XML never panics and skips invalid entries.
    let broken = "<!-- <hal format=\"aidl\"><name>commented.out</name></hal> -->\n\
                  <hal format=\"aidl\"><name></name></hal>\n\
                  <hal format='aidl'><name>android.hardware.power</name><fqname>IPower/default</fqname></hal>\n\
                  <hal format=\"aidl\"><name>unclosed";
    let parsed = parse_vintf_xml(broken);
    assert_eq!(parsed.len(), 1);
    assert_eq!(parsed[0].name, "android.hardware.power");
    assert_eq!(parsed[0].instances, ["android.hardware.power.IPower/default"]);

    // Multi-file merge from /vendor/etc/vintf/manifest.xml, manifest/*.xml, and /odm/etc/vintf/manifest/*.xml.
    let tmp = TempDir::new("vintf");
    let root = tmp.at("root");
    tmp.put("root/vendor/etc/vintf/manifest.xml", PIXEL_TENSOR_VINTF);
    tmp.put("root/vendor/etc/vintf/manifest/camera_mtk.xml", MEDIATEK_HIDL_FRAGMENT);
    tmp.put(
        "root/odm/etc/vintf/manifest/odm_power.xml",
        "<manifest><hal format=\"aidl\"><name>android.hardware.power</name><fqname>IPower/default</fqname></hal></manifest>",
    );
    let m = read_vintf(&root);
    assert_eq!(m.sources.len(), 3);
    assert_eq!(m.transport("android.hardware.bluetooth"), HalTransport::Aidl);
    assert_eq!(m.transport("android.hardware.thermal"), HalTransport::Hidl);
    assert_eq!(m.transport("android.hardware.camera.provider"), HalTransport::Both);
    assert_eq!(m.transport("android.hardware.power"), HalTransport::Aidl);
    assert_eq!(m.transport("android.hardware.nonexistent"), HalTransport::None);

    // Camera provider ordering: internal/0 first, then legacy/0, then external/0.
    assert_eq!(
        m.camera_provider_aidl_instances(),
        [
            "android.hardware.camera.provider.ICameraProvider/internal/0",
            "android.hardware.camera.provider.ICameraProvider/legacy/0",
            "android.hardware.camera.provider.ICameraProvider/external/0",
        ]
    );
    assert_eq!(m.camera_provider_hidl_instances().len(), 2);
}

#[test]
fn thermal_zone_classification_across_socs() {
    // Qualcomm Snapdragon (S24/S25/S26, incl. SM8850 cpu-hw-trip exclusion)
    assert_eq!(classify_thermal_zone("cpu-1-2-1"), Some(ThermalClass::Cpu));
    assert_eq!(classify_thermal_zone("cpuss-0"), Some(ThermalClass::Cpu));
    assert_eq!(classify_thermal_zone("gpuss-0"), Some(ThermalClass::Gpu));
    assert_eq!(classify_thermal_zone("ddr"), Some(ThermalClass::Ddr));
    assert_eq!(classify_thermal_zone("xo-therm"), Some(ThermalClass::Xo));
    assert_eq!(classify_thermal_zone("quiet-therm"), Some(ThermalClass::Skin));
    assert_eq!(classify_thermal_zone("cpu-hw-trip-0"), None);
    assert_eq!(classify_thermal_zone("cpu-hw-trip-1"), None);
    assert_eq!(classify_thermal_zone("bcl_lvl0"), None);
    assert_eq!(classify_thermal_zone("pm8550_lvl1"), None);

    // Google Pixel Tensor (GS101 / GS201 / Zuma / Laguna)
    assert_eq!(classify_thermal_zone("BIG"), Some(ThermalClass::Cpu));
    assert_eq!(classify_thermal_zone("MID"), Some(ThermalClass::Cpu));
    assert_eq!(classify_thermal_zone("LITTLE"), Some(ThermalClass::Cpu));
    assert_eq!(classify_thermal_zone("G3D"), Some(ThermalClass::Gpu));
    assert_eq!(classify_thermal_zone("virtual-skin-charge"), Some(ThermalClass::Skin));
    assert_eq!(classify_thermal_zone("neutral_therm"), Some(ThermalClass::Skin));
    assert_eq!(classify_thermal_zone("disp_therm"), Some(ThermalClass::Skin));

    // MediaTek Dimensity / Helio (Open Mapple MT6781 / Dimensity)
    assert_eq!(classify_thermal_zone("mtkts_cpu0"), Some(ThermalClass::Cpu));
    assert_eq!(classify_thermal_zone("mtkts_ap"), Some(ThermalClass::Cpu));
    assert_eq!(classify_thermal_zone("mtkts_gpu"), Some(ThermalClass::Gpu));
    assert_eq!(classify_thermal_zone("soc_max"), Some(ThermalClass::Soc));
    assert_eq!(classify_thermal_zone("mtkts_bts"), Some(ThermalClass::Skin));
    assert_eq!(classify_thermal_zone("mtktsbattery"), Some(ThermalClass::Battery));

    // Samsung Exynos (Xclipse / s5e*)
    assert_eq!(classify_thermal_zone("MIF"), Some(ThermalClass::Ddr));
    assert_eq!(classify_thermal_zone("xclipse-0"), Some(ThermalClass::Gpu));
    assert_eq!(classify_thermal_zone("sgpu"), Some(ThermalClass::Gpu));
    assert_eq!(classify_thermal_zone("exynos-therm"), Some(ThermalClass::Soc));

    // Generic AOSP / Linux / Xiaomi / OnePlus
    assert_eq!(classify_thermal_zone("shell_front"), Some(ThermalClass::Skin));
    assert_eq!(classify_thermal_zone("shell_back"), Some(ThermalClass::Skin));
    assert_eq!(classify_thermal_zone("mali-0"), Some(ThermalClass::Gpu));
    assert_eq!(classify_thermal_zone("battery"), Some(ThermalClass::Battery));
    assert_eq!(classify_thermal_zone("bms"), Some(ThermalClass::Battery));
    assert_eq!(classify_thermal_zone("aoss-0"), None);
    assert_eq!(classify_thermal_zone("gpu-virtual-trip"), None);
}

#[test]
fn power_supply_discovery_for_treble_devices() {
    let tmp = TempDir::new("psy");

    // MediaTek / generic Treble: fuel gauge named mtk-gauge (type=Battery), chargers named Mains + USB, OTG excluded.
    let mtk = PathBuf::from(tmp.at("mtk"));
    tmp.put("mtk/mtk-gauge/type", "Battery\n");
    tmp.put("mtk/mtk-gauge/capacity", "82\n");
    tmp.put("mtk/Mains/type", "Mains\n");
    tmp.put("mtk/Mains/online", "1\n");
    tmp.put("mtk/usb-pd/type", "USB_PD\n");
    tmp.put("mtk/usb-pd/online", "0\n");
    tmp.put("mtk/otg_vbus/type", "USB\n");
    tmp.put("mtk/otg_vbus/online", "1\n");
    tmp.put("mtk/dc/type", "Mains\n");
    tmp.put("mtk/dc/online", "1\n");
    let ps = discover_power_supplies(&mtk);
    assert_eq!(ps.battery.as_deref(), Some("mtk-gauge"));
    assert_eq!(ps.chargers, ["Mains", "usb-pd"]);

    // Pixel / custom gauge discovered via type=Battery when name is non-standard.
    let px = PathBuf::from(tmp.at("pixel"));
    tmp.put("pixel/maxfg/type", "Battery\n");
    tmp.put("pixel/maxfg/capacity", "54\n");
    tmp.put("pixel/tcpm-source-psy-i2c-max77759tcpc/type", "USB_PD\n");
    tmp.put("pixel/tcpm-source-psy-i2c-max77759tcpc/online", "1\n");
    tmp.put("pixel/wls/type", "Wireless\n");
    tmp.put("pixel/wls/online", "0\n");
    let ps = discover_power_supplies(&px);
    assert_eq!(ps.battery.as_deref(), Some("maxfg"));
    assert_eq!(ps.chargers, ["tcpm-source-psy-i2c-max77759tcpc", "wls"]);
}

#[test]
fn backlight_discovery_class_and_aosp_leds() {
    let tmp = TempDir::new("bl");

    // Standard backlight class wins over leds/lcd-backlight.
    let qcom = tmp.at("qcom");
    tmp.put("qcom/sys/class/backlight/panel0-backlight/max_brightness", "4095\n");
    tmp.put("qcom/sys/class/leds/lcd-backlight/max_brightness", "255\n");
    let bl = discover_backlight(&qcom).unwrap();
    assert_eq!(bl.source, BacklightSource::BacklightClass);
    assert_eq!(bl.max_brightness, 4095);
    assert!(bl.brightness_path.ends_with("panel0-backlight/brightness"));

    // MediaTek / GSI phone exposing only AOSP Lights HAL /sys/class/leds/lcd-backlight.
    let mtk = tmp.at("mtk");
    tmp.put("mtk/sys/class/backlight/panel/max_brightness", "0\n"); // disabled stub skipped
    tmp.put("mtk/sys/class/leds/lcd-backlight/max_brightness", "2047\n");
    let bl = discover_backlight(&mtk).unwrap();
    assert_eq!(bl.source, BacklightSource::LedsClass);
    assert_eq!(bl.max_brightness, 2047);
    assert!(bl.brightness_path.ends_with("leds/lcd-backlight/brightness"));

    // Vendor backlight class named mt6370_pmu_bled.
    let bled = tmp.at("bled");
    tmp.put("bled/sys/class/backlight/mt6370_pmu_bled/max_brightness", "2047\n");
    let bl = discover_backlight(&bled).unwrap();
    assert_eq!(bl.source, BacklightSource::BacklightClass);
    assert!(bl.brightness_path.ends_with("mt6370_pmu_bled/brightness"));
}

#[test]
fn gpu_drm_and_wifi_probing_across_vendors() {
    let tmp = TempDir::new("gpu");
    let empty_vintf = VintfManifest::default();

    // 1. Qualcomm Adreno KGSL + udmabuf + dma_heap
    let qcom = tmp.at("qcom");
    tmp.put("qcom/dev/kgsl-3d0", "");
    tmp.put("qcom/dev/udmabuf", "");
    tmp.put("qcom/sys/module/udmabuf/parameters/size_limit_mb", "512\n");
    tmp.put("qcom/dev/dma_heap/system", "");
    tmp.put("qcom/dev/dma_heap/qcom,system", "");
    tmp.put("qcom/vendor/lib64/hw/vulkan.adreno.so", "");
    let g = probe_gpu(&qcom, &empty_vintf);
    assert_eq!(g.accel, GpuAccel::KgslAdreno);
    assert!(g.accel.has_3d_backend());
    assert_eq!(g.accel.recommended_gpu_mode(), "auto");
    assert_eq!(g.udmabuf_size_limit_mb, Some(512));
    assert_eq!(g.dma_heaps, ["system", "qcom,system"]);
    assert_eq!(g.vulkan_icds, ["vulkan.adreno.so"]);
    assert!(g.summary_line().contains("3D via drm2kgsl + Turnip"));

    // 2. Samsung Exynos Xclipse (amdgpu / sgpu on renderD128)
    let exy = tmp.at("exynos");
    tmp.put("exynos/dev/dri/renderD128", "");
    tmp.put("exynos/sys/class/drm/renderD128/device/uevent", "DRIVER=sgpu\nOF_COMPATIBLE_0=samsung,sgpu\n");
    let g = probe_gpu(&exy, &empty_vintf);
    assert_eq!(g.accel, GpuAccel::DrmAmdgpu { render_node: "/dev/dri/renderD128".into(), driver: "sgpu".into() });
    assert!(g.accel.has_3d_backend());
    assert_eq!(g.accel.recommended_gpu_mode(), "auto");

    // 3. MediaTek proprietary Mali (/dev/mali0) -> clean 2D routing
    let mtk = tmp.at("mtk");
    tmp.put("mtk/dev/mali0", "");
    tmp.put("mtk/dev/dma_heap/mtk_mm", "");
    tmp.put("mtk/vendor/lib64/hw/vulkan.mali.so", "");
    let g = probe_gpu(&mtk, &empty_vintf);
    assert_eq!(g.accel, GpuAccel::MaliProp);
    assert!(!g.accel.has_3d_backend());
    assert_eq!(g.accel.recommended_gpu_mode(), "2d");
    assert!(g.summary_line().contains("2D only"));

    // 4. Mainline Mali Panfrost/Panthor on DRM render node (inspired by Open Mapple's mapple_gpu_mali)
    let pan = tmp.at("panfrost");
    tmp.put("panfrost/dev/dri/renderD128", "");
    tmp.put("panfrost/sys/class/drm/renderD128/device/uevent", "DRIVER=panfrost\n");
    let g = probe_gpu(&pan, &empty_vintf);
    assert_eq!(g.accel, GpuAccel::DrmMali { render_node: "/dev/dri/renderD128".into(), driver: "panfrost".into() });
    assert_eq!(g.accel.recommended_gpu_mode(), "2d");

    // 5. Google Pixel Tensor G5 PowerVR (/dev/pvrsrvkm) -> 2D
    let pvr = tmp.at("pvr");
    tmp.put("pvr/dev/pvrsrvkm", "");
    let g = probe_gpu(&pvr, &empty_vintf);
    assert_eq!(g.accel, GpuAccel::PowerVr { node: "/dev/pvrsrvkm".into() });
    assert_eq!(g.accel.recommended_gpu_mode(), "2d");

    // 6. Multi-card DRM KMS discovery: card0 has no connected panel, card1 has connected DSI-1.
    let drm = tmp.at("drm");
    tmp.put("drm/dev/dri/card0", "");
    tmp.put("drm/dev/dri/card1", "");
    tmp.put("drm/sys/class/drm/card0-DSI-1/status", "disconnected\n");
    tmp.put("drm/sys/class/drm/card1-DSI-1/status", "connected\n");
    tmp.put("drm/sys/class/drm/card1-DSI-1/modes", "1080x2400\n1080x2400\n");
    let card = discover_drm_card(&drm).unwrap();
    assert_eq!(
        card,
        DrmCardInfo { card_path: "/dev/dri/card1".into(), connector: "card1-DSI-1".into(), mode: "1080x2400".into() }
    );

    // 7. Wi-Fi STA interface discovery: skips missing wlan0 and picks swlan0 with phy80211.
    let wifi = tmp.at("wifi");
    fs::create_dir_all(format!("{wifi}/sys/class/net/swlan0/phy80211")).unwrap();
    fs::create_dir_all(format!("{wifi}/sys/class/net/p2p0/phy80211")).unwrap();
    assert_eq!(discover_wifi_iface(&wifi).as_deref(), Some("swlan0"));
    fs::create_dir_all(format!("{wifi}/sys/class/net/wlan0/phy80211")).unwrap();
    assert_eq!(discover_wifi_iface(&wifi).as_deref(), Some("wlan0"));
}

#[test]
fn auto_backend_resolution_preserves_s24_ultra_defaults() {
    let s24 = host_find("galaxy-s24-ultra").unwrap();
    let s24_facts = HostFacts {
        model: "SM-S928B".into(),
        device: "e3q".into(),
        platform: "pineapple".into(),
        soc_model: "SM8650".into(),
        soc_manufacturer: "QTI".into(),
        props: true,
        ..HostFacts::default()
    };
    assert_eq!(resolve_auto_backend(&s24_facts, Some(s24)), Backend::Samsung);

    // Unknown Samsung device stays Samsung.
    let other_sam = HostFacts {
        model: "SM-S999B".into(),
        device: "z9q".into(),
        soc_manufacturer: "QTI".into(),
        props: true,
        ..HostFacts::default()
    };
    assert_eq!(resolve_auto_backend(&other_sam, None), Backend::Samsung);

    // Non-Samsung Treble phones (Pixel, OnePlus, MediaTek, GSI) resolve hw-backend=auto -> Treble.
    for (model, device, soc, maker) in [
        ("Pixel 9 Pro", "caiman", "Tensor G4", "Google"),
        ("CPH2581", "OP5929L1", "SM8650", "QTI"),
        ("RMX3151", "spaced", "MT6781", "MediaTek"),
        ("TrebleDroid GSI", "gsi_arm64", "unknown", "Generic"),
    ] {
        let f = HostFacts {
            model: model.into(),
            device: device.into(),
            soc_model: soc.into(),
            soc_manufacturer: maker.into(),
            props: true,
            ..HostFacts::default()
        };
        assert_eq!(resolve_auto_backend(&f, None), Backend::Treble, "{model}");
    }

    // HwSettings: default (Unset) is NEVER touched by resolve_auto and stays Samsung everywhere.
    let mut default_hw = HwSettings::default();
    assert!(!default_hw.has_auto());
    assert!(!default_hw.resolve_auto(Backend::Treble));
    for b in Bridge::ALL {
        assert_eq!(default_hw.choose(b, Backend::Unset), (Backend::Samsung, "the default".to_owned()));
    }

    // Explicit hw-backend=auto resolves while respecting per-bridge overrides.
    let mut auto_hw = HwSettings::default();
    auto_hw.setting("hw-backend", "auto").unwrap();
    auto_hw.setting("hw-backend-backlight", "samsung").unwrap();
    assert!(auto_hw.has_auto());
    assert!(auto_hw.resolve_auto(Backend::Treble));
    assert!(!auto_hw.has_auto());
    assert_eq!(auto_hw.backend(Bridge::Thermal, Backend::Unset), Backend::Treble);
    assert_eq!(auto_hw.backend(Bridge::Backlight, Backend::Unset), Backend::Samsung);
}

#[test]
fn full_treble_profile_report_on_synthetic_pixel() {
    let tmp = TempDir::new("profile");
    let root = tmp.at("px");
    tmp.put(
        "px.props",
        "[ro.product.model]: [Pixel 9 Pro]\n[ro.product.device]: [caiman]\n[ro.board.platform]: [zumapro]\n\
         [ro.soc.model]: [Tensor G4]\n[ro.soc.manufacturer]: [Google]\n",
    );
    tmp.put("px/vendor/etc/vintf/manifest.xml", PIXEL_TENSOR_VINTF);
    tmp.put("px/sys/class/thermal/thermal_zone0/type", "BIG\n");
    tmp.put("px/sys/class/thermal/thermal_zone1/type", "G3D\n");
    tmp.put("px/sys/class/thermal/thermal_zone2/type", "virtual-skin\n");
    tmp.put("px/sys/class/power_supply/battery/capacity", "75\n");
    tmp.put("px/sys/class/power_supply/usb/type", "USB_PD\n");
    tmp.put("px/sys/class/power_supply/usb/online", "1\n");
    tmp.put("px/sys/class/leds/lcd-backlight/max_brightness", "4095\n");
    tmp.put("px/dev/mali0", "");
    tmp.put("px/dev/udmabuf", "");
    tmp.put("px/dev/dma_heap/system", "");
    fs::create_dir_all(format!("{root}/sys/class/net/wlan0/phy80211")).unwrap();

    let (entry, facts, _) = host_choose("auto", &tmp.at("px.props"), &root).unwrap();
    assert!(entry.is_none());
    let profile = TrebleProfile::probe(&root, &facts, entry);
    assert_eq!(profile.recommended_backend, Backend::Treble);
    assert_eq!(profile.gpu.accel, GpuAccel::MaliProp);
    assert_eq!(profile.thermal.cpu, 1);
    assert_eq!(profile.thermal.gpu, 1);
    assert_eq!(profile.thermal.skin, 1);
    assert_eq!(profile.wifi_iface.as_deref(), Some("wlan0"));
    let report = profile.format_report();
    assert!(report.contains("treble: recommended hw-backend=treble (gpu=2d)"), "{report}");
    assert!(report.contains("hal bluetooth        aidl"), "{report}");
    assert!(report.contains("leds/lcd-backlight/brightness"), "{report}");
    assert!(report.contains("mali-proprietary"), "{report}");
    assert!(report.contains("cpu isa: unknown (/proc/cpuinfo has no arm64 Features)"), "{report}");
}

/// Formats a list of set bit positions as Linux's `input_print_bitmap()` writes them (64-bit MSB word first).
fn encode_bitmap_64(bits: &[usize]) -> String {
    let Some(&max_bit) = bits.iter().max() else {
        return "0".to_owned();
    };
    let nwords = max_bit / 64 + 1;
    let mut words = vec![0u64; nwords];
    for &b in bits {
        words[b / 64] |= 1u64 << (b % 64);
    }
    words
        .iter()
        .rev()
        .enumerate()
        .map(|(i, w)| if i == 0 { format!("{w:x}") } else { format!("{w:016x}") })
        .collect::<Vec<_>>()
        .join(" ")
}

const LAUREL_SPROUT_HIDL_VINTF: &str = r#"<?xml version="1.0" encoding="UTF-8"?>
<manifest version="1.0" type="device" target-level="4">
    <!-- Xiaomi Mi A3 (laurel_sprout, SM6125 / trinket, 4.14 kernel, LineageOS 24 legacy HIDL vendor) -->
    <hal format="hidl">
        <name>android.hardware.graphics.composer</name>
        <transport>hwbinder</transport>
        <version>2.1</version>
        <interface>
            <name>IComposer</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.graphics.allocator</name>
        <transport>hwbinder</transport>
        <version>2.0</version>
        <interface>
            <name>IAllocator</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.graphics.mapper</name>
        <transport arch="32+64">passthrough</transport>
        <version>2.0</version>
        <interface>
            <name>IMapper</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.camera.provider</name>
        <transport>hwbinder</transport>
        <version>2.4</version>
        <interface>
            <name>ICameraProvider</name>
            <instance>legacy/0</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.bluetooth</name>
        <transport>hwbinder</transport>
        <version>1.0</version>
        <interface>
            <name>IBluetoothHci</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.thermal</name>
        <transport>hwbinder</transport>
        <version>1.0</version>
        <interface>
            <name>IThermal</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.vibrator</name>
        <transport>hwbinder</transport>
        <version>1.0</version>
        <interface>
            <name>IVibrator</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.health</name>
        <transport>hwbinder</transport>
        <version>2.0</version>
        <interface>
            <name>IHealth</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.audio</name>
        <transport>hwbinder</transport>
        <version>4.0</version>
        <interface>
            <name>IDevicesFactory</name>
            <instance>default</instance>
        </interface>
    </hal>
    <hal format="hidl">
        <name>android.hardware.wifi.supplicant</name>
        <transport>hwbinder</transport>
        <version>1.2</version>
        <interface>
            <name>ISupplicant</name>
            <instance>default</instance>
        </interface>
    </hal>
</manifest>
"#;

#[test]
fn cpu_isa_probe_distinguishes_armv80_armv83_and_x86() {
    let tmp = TempDir::new("cpuisa");

    // 1. Xiaomi Mi A3 (Kryo 260, ARMv8.0 only: no paca/pacg, no atomics, no lrcpc)
    let a3 = tmp.at("a3");
    tmp.put(
        "a3/proc/cpuinfo",
        "processor\t: 0\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid\n\
         CPU implementer\t: 0x51\nCPU part\t: 0x805\n",
    );
    let isa = probe_cpu_isa(&a3);
    assert!(isa.readable && !isa.pac && !isa.lse && !isa.rcpc);
    assert!(
        isa.summary_line().contains("armv8.0 (pac=no, lse=no, rcpc=no)")
            && isa.summary_line().contains("no hardware PAC; needs arm64 iOS"),
        "{}",
        isa.summary_line()
    );

    // 2. Galaxy S24 Ultra (SM8650, ARMv8.3+ with PAC/LSE/RCpc)
    let s24 = tmp.at("s24");
    tmp.put(
        "s24/proc/cpuinfo",
        "processor\t: 0\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics lrcpc paca pacg\n",
    );
    let isa = probe_cpu_isa(&s24);
    assert!(isa.readable && isa.pac && isa.lse && isa.rcpc);
    assert_eq!(isa.summary_line(), "armv8.3+ (pac=yes, lse=yes, rcpc=yes) -> arm64e iOS 27 capable");

    // 3. x86_64 host PC (/proc/cpuinfo uses "flags", not "Features")
    let pc = tmp.at("pc");
    tmp.put("pc/proc/cpuinfo", "processor\t: 0\nvendor_id\t: GenuineIntel\nflags\t\t: fpu vme de pse\n");
    let isa = probe_cpu_isa(&pc);
    assert!(!isa.readable && !isa.pac && !isa.lse && !isa.rcpc);
    assert_eq!(isa.summary_line(), "unknown (/proc/cpuinfo has no arm64 Features)");
}

#[test]
fn synthetic_xiaomi_mi_a3_laurel_sprout_treble_integration() {
    let tmp = TempDir::new("laurel-sprout");
    let root = tmp.at("a3");

    // LineageOS 24 / 4.14 vendor props: ro.soc.model omitted (empty), matched by ro.product.device=laurel_sprout.
    let props = tmp.put(
        "laurel_sprout.props",
        "[ro.product.model]: []\n[ro.product.device]: [laurel_sprout]\n[ro.board.platform]: [trinket]\n\
         [ro.soc.model]: []\n[ro.soc.manufacturer]: []\n",
    );

    // ARMv8.0 Kryo 260 /proc/cpuinfo (no PAC, no LSE, no RCpc)
    tmp.put(
        "a3/proc/cpuinfo",
        "processor\t: 0\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid\n\
         CPU implementer\t: 0x51\nCPU architecture: 8\nCPU part\t: 0x805\n\
         processor\t: 4\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid\n\
         CPU implementer\t: 0x51\nCPU architecture: 8\nCPU part\t: 0x804\n",
    );

    // 4.14 kernel: /dev/kgsl-3d0 present (Adreno 610 v1), /dev/udmabuf absent, /dev/binder + /dev/hwbinder present.
    tmp.put("a3/dev/kgsl-3d0", "");
    tmp.put("a3/dev/binder", "");
    tmp.put("a3/dev/hwbinder", "");
    tmp.put("a3/vendor/lib64/hw/vulkan.adreno.so", "");
    tmp.put("a3/system/lib64/libaaudio.so", "");
    tmp.put("a3/system/lib64/libmediandk.so", "");

    // Legacy HIDL VINTF manifest
    tmp.put("a3/vendor/etc/vintf/manifest.xml", LAUREL_SPROUT_HIDL_VINTF);

    // AMOLED DCS backlight (Samsung s6e8fco / GVO r692a9, max_brightness = 2047)
    tmp.put("a3/sys/class/backlight/panel0-backlight/max_brightness", "2047\n");

    // PMI632 smb5 battery + USB charger + thermal zones + WCN3990 wlan0
    tmp.put("a3/sys/class/power_supply/battery/type", "Battery\n");
    tmp.put("a3/sys/class/power_supply/battery/capacity", "78\n");
    tmp.put("a3/sys/class/power_supply/usb/type", "USB_PD\n");
    tmp.put("a3/sys/class/power_supply/usb/online", "1\n");
    tmp.put("a3/sys/class/thermal/thermal_zone0/type", "cpu-0-0-usr\n");
    tmp.put("a3/sys/class/thermal/thermal_zone1/type", "gpuss-0-usr\n");
    tmp.put("a3/sys/class/thermal/thermal_zone2/type", "xo-therm-adc\n");
    tmp.put("a3/sys/class/thermal/thermal_zone3/type", "quiet-therm-adc\n");
    fs::create_dir_all(format!("{root}/sys/class/net/wlan0/phy80211")).unwrap();

    // Input devices: PM6125 PON (KEY_POWER), GPIO side keys (KEY_VOLUMEUP/DOWN), and Goodix GT9883 touchscreen.
    tmp.put("a3/sys/class/input/event0/device/name", "qpnp_pon\n");
    tmp.put("a3/sys/class/input/event0/device/capabilities/ev", "3\n");
    tmp.put(
        "a3/sys/class/input/event0/device/capabilities/key",
        format!("{}\n", encode_bitmap_64(&[usize::from(KEY_POWER)])),
    );

    tmp.put("a3/sys/class/input/event1/device/name", "gpio-keys\n");
    tmp.put("a3/sys/class/input/event1/device/capabilities/ev", "3\n");
    tmp.put(
        "a3/sys/class/input/event1/device/capabilities/key",
        format!("{}\n", encode_bitmap_64(&[usize::from(KEY_VOLUMEUP), usize::from(KEY_VOLUMEDOWN)])),
    );

    tmp.put("a3/sys/class/input/event2/device/name", "goodix_ts\n");
    tmp.put(
        "a3/sys/class/input/event2/device/properties",
        format!("{}\n", encode_bitmap_64(&[usize::from(INPUT_PROP_DIRECT)])),
    );
    tmp.put("a3/sys/class/input/event2/device/capabilities/ev", "b\n");
    tmp.put(
        "a3/sys/class/input/event2/device/capabilities/abs",
        format!("{}\n", encode_bitmap_64(&[usize::from(ABS_MT_POSITION_X), usize::from(ABS_MT_POSITION_Y)])),
    );
    tmp.put(
        "a3/sys/class/input/event2/device/capabilities/key",
        format!("{}\n", encode_bitmap_64(&[usize::from(BTN_TOUCH)])),
    );

    // 1. Host device match + resolve_auto_backend -> Treble (even with empty ro.soc.model)
    let (entry, facts, why) = host_choose("auto", &props, &root).unwrap();
    let dev = entry.expect("laurel_sprout must match xiaomi-mi-a3");
    assert_eq!(dev.name, "xiaomi-mi-a3");
    assert_eq!(why, "matched by ro.product.device=laurel_sprout");
    assert_eq!(resolve_auto_backend(&facts, Some(dev)), Backend::Treble);

    // 2. Full TrebleProfile probe & report
    let profile = TrebleProfile::probe(&root, &facts, Some(dev));
    assert_eq!(profile.recommended_backend, Backend::Treble);
    assert!(profile.cpu_isa.readable && !profile.cpu_isa.pac && !profile.cpu_isa.lse && !profile.cpu_isa.rcpc);
    assert!(profile.gpu.kgsl && !profile.gpu.udmabuf);
    assert_eq!(profile.gpu.accel, GpuAccel::KgslAdreno);
    assert!(
        profile
            .gpu
            .summary_line()
            .contains("no /dev/udmabuf (4.14 kernel?): falls back to 2D until udmabuf is available"),
        "{}",
        profile.gpu.summary_line()
    );
    let bl = profile.backlight.as_ref().expect("panel0-backlight");
    assert_eq!(bl.max_brightness, 2047);
    assert!(bl.brightness_path.ends_with("panel0-backlight/brightness"));
    assert_eq!(profile.vintf.transport("android.hardware.graphics.composer"), HalTransport::Hidl);
    assert_eq!(profile.vintf.transport("android.hardware.camera.provider"), HalTransport::Hidl);
    assert_eq!(profile.vintf.transport("android.hardware.bluetooth"), HalTransport::Hidl);
    assert_eq!(profile.wifi_iface.as_deref(), Some("wlan0"));

    let report = profile.format_report();
    assert!(report.contains("treble: recommended hw-backend=treble (gpu=auto)"), "{report}");
    assert!(report.contains("cpu isa: armv8.0 (pac=no, lse=no, rcpc=no) -> no hardware PAC"), "{report}");
    assert!(report.contains("no /dev/udmabuf (4.14 kernel?): falls back to 2D until udmabuf is available"), "{report}");
    assert!(report.contains("max_brightness=2047"), "{report}");

    // 3. Input inventory: Goodix touchscreen + never_grab side keys (way-back safety)
    let input = InputInventory::probe_in(Path::new(&root));
    assert_eq!(input.touchscreens().len(), 1);
    assert_eq!(input.touchscreens()[0].name, "goodix_ts");
    assert!(!input.touchscreens()[0].never_grab);
    assert_eq!(input.side_key_devices().len(), 2);
    assert!(input.side_key_devices().iter().all(|d| d.role == InputRole::SideKeys && d.never_grab));

    // 4. HAL readiness matrix on 4.14 HIDL vendor: Ready with hwbinder + HIDL composer/allocator + Goodix touch
    let matrix = HalReadinessMatrix::probe_in(Path::new(&root), &profile.vintf, &input);
    assert_eq!(matrix.graphics.state, SubsystemState::Ready);
    assert_eq!(matrix.camera.state, SubsystemState::Degraded); // HIDL-only camera provider
    assert!(matrix.camera.hidl_fallback_only);
    assert!(matrix.host_hal.has_hidl_hals && matrix.host_hal.has_hwbinder && matrix.host_hal.input_ready);
    assert_eq!(matrix.host_hal.verdict, TrebleVerdict::Ready);

    // 5. Galaxy S24 Ultra default invariance unchanged
    assert_eq!(host_table()[0].name, "galaxy-s24-ultra");
    let s24 = host_find("galaxy-s24-ultra").unwrap();
    let s24_facts = HostFacts {
        model: "SM-S928B".into(),
        device: "e3q".into(),
        platform: "pineapple".into(),
        soc_model: "SM8650".into(),
        soc_manufacturer: "QTI".into(),
        props: true,
        ..HostFacts::default()
    };
    assert_eq!(resolve_auto_backend(&s24_facts, Some(s24)), Backend::Samsung);
    assert!(s24.config.contains(&"pen=auto"));
    assert!(s24.config.contains(&"encoder=auto"));
    assert!(s24.config.contains(&"session-mode=takeover"));
    assert!(s24.config.contains(&"thermal-cap-uclamp-max=640"));
    assert!(s24.config.contains(&"thermal-cap-dwell-ms=30000"));
    assert_eq!(s24.env, ["ONEIOS_CPU_FAST_FIRST=1", "ONEIOS_CPU_PIN_CORE_CTL=1"]);
}

#[test]
fn dt2w_touchscreen_with_power_key_is_touchscreen_and_never_grab() {
    use super::treble_input::{classify_capabilities, SysfsBitmask};
    // Real Mi A3 fts_ts capabilities: INPUT_PROP_DIRECT (2), EV_ABS/EV_KEY (b), MT X/Y, BTN_TOUCH + KEY_POWER (DT2W).
    let ev = SysfsBitmask::parse("b");
    let props = SysfsBitmask::parse("2");
    let abs = SysfsBitmask::parse("26d800000000000");
    let key = SysfsBitmask::parse("44000c0400 0 0 40008800 1016c000000000 4d04081060000");
    let (role, never_grab, side_keys) = classify_capabilities(&ev, &abs, &key, &props);
    assert_eq!(role, InputRole::Touchscreen);
    assert!(never_grab, "DT2W touchscreen carrying KEY_POWER must remain never_grab");
    assert_eq!(side_keys, vec!["KEY_POWER"]);
}
