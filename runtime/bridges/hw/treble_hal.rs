// SPDX-License-Identifier: MIT
//! Project Treble full HAL readiness matrix and host HAL readiness verdict for booting iOS (`docs/treble.md`).
//!
//! Strictly read-only: inspects VINTF declarations alongside named `/dev`, `/vendor`, and `/system` paths under a
//! caller-provided `root: &Path` so every matrix check runs in fast host unit tests without a phone or QEMU.

use super::treble::{
    discover_drm_card, discover_wifi_iface, probe_gpu, read_vintf, DrmCardInfo, GpuAccel, HalFormat, HalTransport,
    VintfManifest,
};
use super::treble_input::InputInventory;
use std::path::{Path, PathBuf};

/// Public alias for the VINTF manifest inventory consumed by Treble HAL probes.
pub type VintfInventory = VintfManifest;

fn under_root(root: &Path, rel: &str) -> PathBuf {
    let rel = rel.trim_start_matches('/');
    if root.as_os_str().is_empty() {
        Path::new("/").join(rel)
    } else {
        root.join(rel)
    }
}

fn root_to_str(root: &Path) -> String {
    if root == Path::new("/") || root.as_os_str().is_empty() {
        String::new()
    } else {
        root.to_string_lossy().trim_end_matches('/').to_owned()
    }
}

fn combine_transports(vintf: &VintfInventory, packages: &[&str]) -> HalTransport {
    let mut has_aidl = false;
    let mut has_hidl = false;
    for pkg in packages {
        if vintf.has_aidl(pkg) {
            has_aidl = true;
        }
        if vintf.has_hidl(pkg) {
            has_hidl = true;
        }
    }
    match (has_aidl, has_hidl) {
        (true, true) => HalTransport::Both,
        (true, false) => HalTransport::Aidl,
        (false, true) => HalTransport::Hidl,
        (false, false) => HalTransport::None,
    }
}

/// Readiness state for one Treble subsystem.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SubsystemState {
    Ready,
    Degraded,
    Missing,
}

impl SubsystemState {
    pub fn name(self) -> &'static str {
        match self {
            SubsystemState::Ready => "ready",
            SubsystemState::Degraded => "degraded",
            SubsystemState::Missing => "missing",
        }
    }
}

/// Recommended display composition path for a Treble host.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DisplayModeRecommendation {
    SurfaceFlinger,
    DrmKms,
    Unavailable,
}

impl DisplayModeRecommendation {
    pub fn name(self) -> &'static str {
        match self {
            DisplayModeRecommendation::SurfaceFlinger => "surfaceflinger",
            DisplayModeRecommendation::DrmKms => "drm-kms",
            DisplayModeRecommendation::Unavailable => "unavailable",
        }
    }
}

/// Graphics & display HAL + kernel render/scanout readiness.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GraphicsReadiness {
    pub state: SubsystemState,
    pub composer: HalTransport,
    pub composer_versions: Vec<String>,
    pub allocator: HalTransport,
    pub mapper: HalTransport,
    pub vulkan_icds: Vec<String>,
    pub gpu_accel: GpuAccel,
    pub has_render_node: bool,
    pub drm_card: Option<DrmCardInfo>,
    pub display_mode: DisplayModeRecommendation,
}

/// Camera HAL readiness (AIDL primary + HIDL 2.4–2.7 fallback detection).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CameraReadiness {
    pub state: SubsystemState,
    pub transport: HalTransport,
    pub aidl_instances: Vec<String>,
    pub hidl_instances: Vec<(String, String)>,
    pub primary_instance: Option<String>,
    pub hidl_fallback_only: bool,
}

/// Audio & media codec readiness (Audio HAL, AAudio, Codec2, MediaNDK).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AudioMediaReadiness {
    pub state: SubsystemState,
    pub audio_hal: HalTransport,
    pub has_libaaudio: bool,
    pub codec2_hal: HalTransport,
    pub codec2_stores: Vec<String>,
    pub has_libmediandk: bool,
}

/// Connectivity readiness (Wi-Fi, Bluetooth AIDL/HIDL, RIL/Modem).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ConnectivityReadiness {
    pub state: SubsystemState,
    pub wifi_hal: HalTransport,
    pub supplicant_hal: HalTransport,
    pub hostapd_hal: HalTransport,
    pub wifi_iface: Option<String>,
    pub bluetooth_hal: HalTransport,
    pub bluetooth_hidl_versions: Vec<String>,
    pub radio_hal: HalTransport,
}

/// Sensors & haptics readiness (`ISensors`, `IVibrator`, and evdev FF nodes).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SensorsHapticsReadiness {
    pub state: SubsystemState,
    pub sensors_hal: HalTransport,
    pub vibrator_hal: HalTransport,
    pub evdev_ff_devices: Vec<String>,
}

/// Overall readiness verdict for a Project Treble Android host's vendor HALs backing an iOS session.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum TrebleVerdict {
    Ready,
    Degraded(Vec<String>),
    Missing(Vec<String>),
}

impl TrebleVerdict {
    pub fn name(&self) -> &'static str {
        match self {
            TrebleVerdict::Ready => "ready",
            TrebleVerdict::Degraded(_) => "degraded",
            TrebleVerdict::Missing(_) => "missing",
        }
    }

    pub fn is_ready(&self) -> bool {
        matches!(self, TrebleVerdict::Ready)
    }

    pub fn reasons(&self) -> &[String] {
        match self {
            TrebleVerdict::Ready => &[],
            TrebleVerdict::Degraded(r) | TrebleVerdict::Missing(r) => r,
        }
    }
}

/// Readiness evaluation of the host Android phone's Project Treble vendor HALs for booting iOS.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HostHalReadiness {
    pub has_binder: bool,
    pub has_hwbinder: bool,
    pub has_vndbinder: bool,
    pub has_vintf: bool,
    pub has_hidl_hals: bool,
    pub display_gpu_ready: bool,
    pub input_ready: bool,
    pub verdict: TrebleVerdict,
}

/// Full structured Project Treble HAL readiness matrix across all subsystems.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HalReadinessMatrix {
    pub graphics: GraphicsReadiness,
    pub camera: CameraReadiness,
    pub audio_media: AudioMediaReadiness,
    pub connectivity: ConnectivityReadiness,
    pub sensors_haptics: SensorsHapticsReadiness,
    pub host_hal: HostHalReadiness,
}

fn probe_graphics(root: &Path, vintf: &VintfInventory) -> GraphicsReadiness {
    let root_s = root_to_str(root);
    let gpu = probe_gpu(&root_s, vintf);
    let drm_card = discover_drm_card(&root_s);

    let composer =
        combine_transports(vintf, &["android.hardware.graphics.composer3", "android.hardware.graphics.composer"]);
    let mut composer_versions = Vec::new();
    for h in &vintf.hals {
        if h.name == "android.hardware.graphics.composer3" || h.name == "android.hardware.graphics.composer" {
            let tag = if h.version.is_empty() {
                h.format.name().to_owned()
            } else {
                format!("{}:{}", h.format.name(), h.version)
            };
            if !composer_versions.contains(&tag) {
                composer_versions.push(tag);
            }
        }
    }

    let allocator = vintf.transport("android.hardware.graphics.allocator");
    let mapper = vintf.transport("android.hardware.graphics.mapper");
    let has_render_node = gpu.kgsl || gpu.mali0 || gpu.powervr || !gpu.render_nodes.is_empty();

    let display_mode = if composer != HalTransport::None {
        DisplayModeRecommendation::SurfaceFlinger
    } else if drm_card.is_some() {
        DisplayModeRecommendation::DrmKms
    } else {
        DisplayModeRecommendation::Unavailable
    };

    let has_alloc_or_mapper = allocator != HalTransport::None || mapper != HalTransport::None;
    let state = if (composer != HalTransport::None && has_alloc_or_mapper && has_render_node)
        || (drm_card.is_some() && has_render_node)
    {
        SubsystemState::Ready
    } else if composer != HalTransport::None || drm_card.is_some() || has_render_node || !gpu.vulkan_icds.is_empty() {
        SubsystemState::Degraded
    } else {
        SubsystemState::Missing
    };

    GraphicsReadiness {
        state,
        composer,
        composer_versions,
        allocator,
        mapper,
        vulkan_icds: gpu.vulkan_icds,
        gpu_accel: gpu.accel,
        has_render_node,
        drm_card,
        display_mode,
    }
}

fn probe_camera(vintf: &VintfInventory) -> CameraReadiness {
    let transport = vintf.transport("android.hardware.camera.provider");
    let aidl_instances = vintf.camera_provider_aidl_instances();
    let hidl_instances = vintf.camera_provider_hidl_instances();
    let primary_instance = aidl_instances.first().cloned().or_else(|| hidl_instances.first().map(|(_, fq)| fq.clone()));
    let hidl_fallback_only = aidl_instances.is_empty() && !hidl_instances.is_empty();

    let state = if !aidl_instances.is_empty() {
        SubsystemState::Ready
    } else if !hidl_instances.is_empty() || transport != HalTransport::None {
        SubsystemState::Degraded
    } else {
        SubsystemState::Missing
    };

    CameraReadiness { state, transport, aidl_instances, hidl_instances, primary_instance, hidl_fallback_only }
}

fn any_lib_exists(root: &Path, candidates: &[&str]) -> bool {
    candidates.iter().any(|rel| under_root(root, rel).exists())
}

fn probe_audio_media(root: &Path, vintf: &VintfInventory) -> AudioMediaReadiness {
    let audio_hal = combine_transports(vintf, &["android.hardware.audio.core", "android.hardware.audio"]);
    let has_libaaudio = any_lib_exists(
        root,
        &["system/lib64/libaaudio.so", "apex/com.android.media/lib64/libaaudio.so", "system/lib/libaaudio.so"],
    );

    let codec2_hal = vintf.transport("android.hardware.media.c2");
    let mut codec2_stores = Vec::new();
    for inst in vintf.aidl_instances("android.hardware.media.c2") {
        let store = inst.rsplit_once('/').map_or(inst.as_str(), |(_, s)| s).to_owned();
        if !store.is_empty() && !codec2_stores.contains(&store) {
            codec2_stores.push(store);
        }
    }
    for (_, fq) in vintf.hidl_instances("android.hardware.media.c2") {
        let store = fq.rsplit_once('/').map_or(fq.as_str(), |(_, s)| s).to_owned();
        if !store.is_empty() && !codec2_stores.contains(&store) {
            codec2_stores.push(store);
        }
    }

    let has_libmediandk = any_lib_exists(
        root,
        &["system/lib64/libmediandk.so", "apex/com.android.media/lib64/libmediandk.so", "system/lib/libmediandk.so"],
    );

    let has_audio = audio_hal != HalTransport::None || has_libaaudio;
    let has_media = codec2_hal != HalTransport::None || has_libmediandk;
    let state = match (has_audio, has_media) {
        (true, true) => SubsystemState::Ready,
        (true, false) | (false, true) => SubsystemState::Degraded,
        (false, false) => SubsystemState::Missing,
    };

    AudioMediaReadiness { state, audio_hal, has_libaaudio, codec2_hal, codec2_stores, has_libmediandk }
}

fn probe_connectivity(root: &Path, vintf: &VintfInventory) -> ConnectivityReadiness {
    let wifi_hal = vintf.transport("android.hardware.wifi");
    let supplicant_hal = vintf.transport("android.hardware.wifi.supplicant");
    let hostapd_hal = vintf.transport("android.hardware.wifi.hostapd");
    let wifi_iface = discover_wifi_iface(&root_to_str(root));

    let bluetooth_hal = vintf.transport("android.hardware.bluetooth");
    let mut bluetooth_hidl_versions = Vec::new();
    for h in &vintf.hals {
        if h.format == HalFormat::Hidl
            && h.name == "android.hardware.bluetooth"
            && !h.version.is_empty()
            && !bluetooth_hidl_versions.contains(&h.version)
        {
            bluetooth_hidl_versions.push(h.version.clone());
        }
    }

    let radio_hal = combine_transports(
        vintf,
        &[
            "android.hardware.radio",
            "android.hardware.radio.network",
            "android.hardware.radio.data",
            "android.hardware.radio.modem",
            "android.hardware.radio.sim",
            "android.hardware.radio.voice",
        ],
    );

    let has_wifi = wifi_hal != HalTransport::None || supplicant_hal != HalTransport::None || wifi_iface.is_some();
    let has_bt = bluetooth_hal != HalTransport::None;
    let has_radio = radio_hal != HalTransport::None;

    let state = if has_wifi && has_bt {
        SubsystemState::Ready
    } else if has_wifi || has_bt || has_radio {
        SubsystemState::Degraded
    } else {
        SubsystemState::Missing
    };

    ConnectivityReadiness {
        state,
        wifi_hal,
        supplicant_hal,
        hostapd_hal,
        wifi_iface,
        bluetooth_hal,
        bluetooth_hidl_versions,
        radio_hal,
    }
}

fn probe_sensors_haptics(vintf: &VintfInventory, input: &InputInventory) -> SensorsHapticsReadiness {
    let sensors_hal = vintf.transport("android.hardware.sensors");
    let vibrator_hal = vintf.transport("android.hardware.vibrator");
    let evdev_ff_devices: Vec<String> = input.ff_devices().into_iter().map(|d| d.dev_path.clone()).collect();

    let has_sensors = sensors_hal != HalTransport::None;
    let has_haptics = vibrator_hal != HalTransport::None || !evdev_ff_devices.is_empty();
    let state = match (has_sensors, has_haptics) {
        (true, true) => SubsystemState::Ready,
        (true, false) | (false, true) => SubsystemState::Degraded,
        (false, false) => SubsystemState::Missing,
    };

    SensorsHapticsReadiness { state, sensors_hal, vibrator_hal, evdev_ff_devices }
}

fn evaluate_host_hal(
    root: &Path,
    vintf: &VintfInventory,
    graphics: &GraphicsReadiness,
    audio_media: &AudioMediaReadiness,
    input: &InputInventory,
) -> HostHalReadiness {
    let has_binder = under_root(root, "dev/binder").exists();
    let has_hwbinder = under_root(root, "dev/hwbinder").exists();
    let has_vndbinder = under_root(root, "dev/vndbinder").exists();
    let has_vintf_dir = under_root(root, "vendor/etc/vintf").exists() || under_root(root, "odm/etc/vintf").exists();
    let has_vintf = has_vintf_dir && !vintf.hals.is_empty();
    let has_hidl_hals = vintf.hals.iter().any(|h| h.format == HalFormat::Hidl);

    let display_gpu_ready =
        graphics.display_mode != DisplayModeRecommendation::Unavailable && graphics.state != SubsystemState::Missing;
    let has_touchscreen = !input.touchscreens().is_empty();
    let side_keys_safe = input.side_key_devices().iter().all(|d| d.never_grab);
    let input_ready = has_touchscreen && side_keys_safe;

    let mut missing_reasons = Vec::new();
    if !has_binder {
        missing_reasons.push("/dev/binder missing".to_owned());
    }
    if !has_vintf {
        if !has_vintf_dir {
            missing_reasons.push("/vendor/etc/vintf/ missing".to_owned());
        } else {
            missing_reasons.push("no VINTF HAL declarations parsed".to_owned());
        }
    }
    if !display_gpu_ready {
        missing_reasons.push("display/GPU path unavailable (no composer HAL or DRM panel)".to_owned());
    }

    let verdict = if !missing_reasons.is_empty() {
        TrebleVerdict::Missing(missing_reasons)
    } else {
        let mut degraded_reasons = Vec::new();
        if has_hidl_hals && !has_hwbinder {
            degraded_reasons.push("/dev/hwbinder missing while HIDL HALs are declared".to_owned());
        }
        if graphics.state == SubsystemState::Degraded {
            degraded_reasons
                .push("graphics/display partially ready (missing allocator/mapper or render node)".to_owned());
        }
        if !has_touchscreen {
            degraded_reasons.push("no touchscreen input device discovered".to_owned());
        }
        if audio_media.state == SubsystemState::Missing {
            degraded_reasons.push("audio and media codec stack missing".to_owned());
        }
        if degraded_reasons.is_empty() {
            TrebleVerdict::Ready
        } else {
            TrebleVerdict::Degraded(degraded_reasons)
        }
    };

    HostHalReadiness {
        has_binder,
        has_hwbinder,
        has_vndbinder,
        has_vintf,
        has_hidl_hals,
        display_gpu_ready,
        input_ready,
        verdict,
    }
}

impl HalReadinessMatrix {
    /// Builds the full Treble HAL readiness matrix and host HAL verdict under `root` (strictly read-only).
    pub fn probe_in(root: &Path, vintf: &VintfInventory, input: &InputInventory) -> HalReadinessMatrix {
        let graphics = probe_graphics(root, vintf);
        let camera = probe_camera(vintf);
        let audio_media = probe_audio_media(root, vintf);
        let connectivity = probe_connectivity(root, vintf);
        let sensors_haptics = probe_sensors_haptics(vintf, input);
        let host_hal = evaluate_host_hal(root, vintf, &graphics, &audio_media, input);
        HalReadinessMatrix { graphics, camera, audio_media, connectivity, sensors_haptics, host_hal }
    }

    /// Probes the live host `/` for VINTF, input, and all HAL readiness checks (strictly read-only).
    pub fn probe() -> HalReadinessMatrix {
        let vintf = read_vintf("");
        let input = InputInventory::probe();
        Self::probe_in(Path::new("/"), &vintf, &input)
    }

    /// Multi-line human-readable report for `bridgectl treble`.
    pub fn format_report(&self) -> String {
        let mut out = String::new();
        out += "hal readiness:\n";
        let comp_ver = if self.graphics.composer_versions.is_empty() {
            String::new()
        } else {
            format!("({})", self.graphics.composer_versions.join(","))
        };
        let icds =
            if self.graphics.vulkan_icds.is_empty() { "none".to_owned() } else { self.graphics.vulkan_icds.join(",") };
        out += &format!(
            "  graphics/display {:<8} mode={} composer={}{comp_ver} allocator={} mapper={} gpu={} vulkan=[{icds}]\n",
            self.graphics.state.name(),
            self.graphics.display_mode.name(),
            self.graphics.composer.name(),
            self.graphics.allocator.name(),
            self.graphics.mapper.name(),
            self.graphics.gpu_accel.name(),
        );
        out += &format!(
            "  camera           {:<8} transport={} aidl={} hidl={} primary={}\n",
            self.camera.state.name(),
            self.camera.transport.name(),
            self.camera.aidl_instances.len(),
            self.camera.hidl_instances.len(),
            self.camera.primary_instance.as_deref().unwrap_or("none"),
        );
        let c2 = if self.audio_media.codec2_stores.is_empty() {
            "none".to_owned()
        } else {
            self.audio_media.codec2_stores.join(",")
        };
        out += &format!(
            "  audio/media      {:<8} audio={} libaaudio={} codec2={}[{c2}] libmediandk={}\n",
            self.audio_media.state.name(),
            self.audio_media.audio_hal.name(),
            if self.audio_media.has_libaaudio { "yes" } else { "no" },
            self.audio_media.codec2_hal.name(),
            if self.audio_media.has_libmediandk { "yes" } else { "no" },
        );
        let bt_hidl = if self.connectivity.bluetooth_hidl_versions.is_empty() {
            String::new()
        } else {
            format!("(hidl {})", self.connectivity.bluetooth_hidl_versions.join(","))
        };
        out += &format!(
            "  connectivity     {:<8} wifi={} supplicant={} hostapd={} iface={} bt={}{bt_hidl} radio={}\n",
            self.connectivity.state.name(),
            self.connectivity.wifi_hal.name(),
            self.connectivity.supplicant_hal.name(),
            self.connectivity.hostapd_hal.name(),
            self.connectivity.wifi_iface.as_deref().unwrap_or("none"),
            self.connectivity.bluetooth_hal.name(),
            self.connectivity.radio_hal.name(),
        );
        let ff = if self.sensors_haptics.evdev_ff_devices.is_empty() {
            "none".to_owned()
        } else {
            self.sensors_haptics.evdev_ff_devices.join(",")
        };
        out += &format!(
            "  sensors/haptics  {:<8} sensors={} vibrator={} evdev_ff=[{ff}]\n",
            self.sensors_haptics.state.name(),
            self.sensors_haptics.sensors_hal.name(),
            self.sensors_haptics.vibrator_hal.name(),
        );
        let reasons = if self.host_hal.verdict.reasons().is_empty() {
            String::new()
        } else {
            format!(" ({})", self.host_hal.verdict.reasons().join("; "))
        };
        out += &format!(
            "treble host-hal: {} [binder={}, hwbinder={}, vintf={}, display/gpu={}, input={}]{reasons}\n",
            self.host_hal.verdict.name(),
            if self.host_hal.has_binder { "yes" } else { "no" },
            if self.host_hal.has_hwbinder { "yes" } else { "no" },
            if self.host_hal.has_vintf { "yes" } else { "no" },
            if self.host_hal.display_gpu_ready { "yes" } else { "no" },
            if self.host_hal.input_ready { "yes" } else { "no" },
        );
        out
    }
}
