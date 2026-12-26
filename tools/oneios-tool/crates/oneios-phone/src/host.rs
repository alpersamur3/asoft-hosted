//! The host phone in `oneios-tool phone status`: the same properties and files xnuhost reads at its start
//! (runtime/bridges/hw/host_device.rs), read through `adb shell`, matched against the same table, in the
//! same order (a model prefix, a codename, the SoC, soc0's machine, the platform, the device tree's compatible list).
//!
//! The table is the bridges' (runtime/bridges/hw/host_device.rs, the source of truth): [`TABLE`] mirrors it, and the
//! test `table_matches_the_bridges` reads that file and fails when the two differ, so a phone added there must be
//! added here in the same commit.

use crate::adb::Adb;
use anyhow::Result;

pub struct HostDevice {
    pub name: &'static str,
    pub label: &'static str,
    pub models: &'static [&'static str],
    pub devices: &'static [&'static str],
    pub socs: &'static [&'static str],
    pub platforms: &'static [&'static str],
    /// xnuhost settings KEY=VALUE, under the command line and the image set
    pub config: &'static [&'static str],
    /// environment defaults NAME=VALUE for the bridges (a variable already set wins)
    pub env: &'static [&'static str],
    /// session-mode=takeover (the opt-in Android takeover) is allowed on this phone (host_device.rs's `takeover: true`)
    pub takeover: bool,
}

pub const TABLE: &[HostDevice] = &[
    HostDevice {
        name: "galaxy-s24-ultra",
        label: "Galaxy S24 Ultra (SM-S928, SM8650)",
        models: &["SM-S928"],
        devices: &["e3q"],
        socs: &["SM8650"],
        platforms: &["pineapple"],
        config: &[
            "pen=auto",
            "encoder=auto",
            "session-mode=takeover",
            "display-ack=send",
            "gpu-level=hold",
            "gpu-anim-hold-ms=1200",
            "cpu-ui-hold-ms=250",
            "sensors-hz=20",
            "ram-session-reserve=2048M",
            "thermal-cap-uclamp-max=640",
            "thermal-cap-dwell-ms=30000",
            "boot-args-add=oneios-cpufreq-classes=0x3c8 oneios-malloc-reclaim=backboardd,SpringBoard oneios-icons-generation=8 oneios-disable-jobs-add=com.apple.PerfPowerServices,com.apple.mediaanalysisd,com.apple.mediaanalysisd.service,com.apple.intelligenceflowd,com.apple.intelligenceplatformd oneios-airfair-deadline=1 oneios-gpu-role=1 oneios-screenrec=1 oneios-prewarm=1 oneios-prewarm-archive=1 oneios-prox=1 oneios-baro=1 oneios-fault-around=8",
        ],
        env: &["ONEIOS_CPU_FAST_FIRST=1", "ONEIOS_CPU_PIN_CORE_CTL=1"],
        takeover: true,
    },
    HostDevice {
        name: "galaxy-s25-ultra",
        label: "Galaxy S25 Ultra (SM-S938, SM8750)",
        models: &["SM-S938"],
        devices: &["pa3q"],
        socs: &["SM8750"],
        platforms: &["sun"],
        config: &[
            "panel-fallback=1440x3120@120",
            "width=1179",
            "height=2556",
            "scale=3",
            "artwork-subtype=2556",
            "corner-radius=19",
            "hz=60",
            "boot-args-add=oneios-hid-buttons-builtin=1 oneios-button-haptics=1 oneios-malloc-reclaim=backboardd,SpringBoard oneios-icons-generation=8 oneios-disable-jobs-add=com.apple.mediaanalysisd,com.apple.mediaanalysisd.service,com.apple.intelligenceflowd,com.apple.intelligenceplatformd,com.apple.PerfPowerServices,com.apple.biomed,com.apple.modelcatalogd oneios-airfair-deadline=1 oneios-gpu-role=1 oneios-screenrec=1 oneios-prewarm=1 oneios-prewarm-archive=1 oneios-prox=1 oneios-baro=1 oneios-fault-around=8",
            "pen=auto",
            "encoder=auto",
            "session-mode=takeover",
            "display-ack=send",
            "gpu-level=deadline",
            "cpu-ui-hold-ms=250",
            "sensors-hz=20",
            "ram-session-reserve=2048M",
            "thermal-cap-uclamp-max=320",
            "thermal-cap-dwell-ms=120000",
        "clocks-top=oneui",
        ],
        env: &[
            "ONEIOS_THERMAL_SOC_TRIPS=1",
            "ONEIOS_THERMAL_SOC_SAMPLES=3",
            "ONEIOS_THERMAL_SKIN=39,42,44,46,47",
            "ONEIOS_CPU_FAST_FIRST=1",
            "ONEIOS_CPU_PIN_CORE_CTL=1",
            "ONEIOS_CPU_ALL_P=1",
        ],
        takeover: true,
    },
    HostDevice {
        name: "galaxy-s25",
        label: "Galaxy S25 (SM-S931, SM8750)",
        models: &["SM-S931"],
        devices: &["pa1q"],
        socs: &["SM8750"],
        platforms: &["sun"],
        config: &[
            "panel-fallback=1080x2340@120",
            "corner-radius=34",
            "boot-args-add=oneios-hid-buttons-builtin=1 oneios-button-haptics=1 oneios-malloc-reclaim=backboardd,SpringBoard oneios-icons-generation=8 oneios-disable-jobs-add=com.apple.PerfPowerServices,com.apple.mediaanalysisd,com.apple.mediaanalysisd.service,com.apple.intelligenceflowd,com.apple.intelligenceplatformd oneios-airfair-deadline=1 oneios-gpu-role=1 oneios-screenrec=1 oneios-prewarm=1 oneios-prewarm-archive=1 oneios-prox=1 oneios-baro=1",
            "hw-backend-thermal=treble",
            "hw-backend-fallback=1",
            "encoder=auto",
            "session-mode=takeover",
            "display-ack=send",
            "clocks-top=oneui",
            "gpu-level=deadline",
            "gpu-anim-hold-ms=400",
            "cpu-ui-hold-ms=100",
            "sensors-hz=20",
            "ram-session-reserve=2048M",
            "thermal-cap-uclamp-max=320",
            "thermal-cap-dwell-ms=60000",
        ],
        env: &[
            "ONEIOS_THERMAL_SOC_TRIPS=1",
            "ONEIOS_THERMAL_SOC_SAMPLES=3",
            "ONEIOS_THERMAL_SKIN=39,42,44,46,47",
            "ONEIOS_CPU_FAST_FIRST=1",
            "ONEIOS_CPU_PIN_CORE_CTL=1",
        ],
        takeover: true,
    },
    HostDevice {
        name: "galaxy-s25-plus",
        label: "Galaxy S25+ (SM-S936, SM8750)",
        models: &["SM-S936"],
        devices: &["pa2q"],
        socs: &["SM8750"],
        platforms: &["sun"],
        config: &[
            "panel-fallback=1440x3120@120",
            "boot-args-add=oneios-hid-buttons-builtin=1 oneios-button-haptics=1 oneios-malloc-reclaim=backboardd,SpringBoard oneios-icons-generation=8 oneios-disable-jobs-add=com.apple.PerfPowerServices,com.apple.mediaanalysisd,com.apple.mediaanalysisd.service,com.apple.intelligenceflowd,com.apple.intelligenceplatformd oneios-airfair-deadline=1 oneios-gpu-role=1 oneios-screenrec=1 oneios-prewarm=1 oneios-prewarm-archive=1 oneios-prox=1 oneios-baro=1",
            "hw-backend-haptics=treble",
            "hw-backend-fallback=1",
            "encoder=auto",
            "session-mode=takeover",
            "display-ack=send",
            "gpu-level=hold",
            "gpu-anim-hold-ms=1200",
            "cpu-ui-hold-ms=250",
            "sensors-hz=20",
            "ram-session-reserve=2048M",
            "thermal-cap-uclamp-max=448",
            "thermal-cap-dwell-ms=120000",
        ],
        env: &[
            "ONEIOS_THERMAL_SOC_TRIPS=1",
            "ONEIOS_THERMAL_SOC_SAMPLES=3",
            "ONEIOS_CPU_FAST_FIRST=1",
            "ONEIOS_CPU_PIN_CORE_CTL=1",
        ],
        takeover: true,
    },
    HostDevice {
        name: "galaxy-s26-ultra",
        label: "Galaxy S26 Ultra (SM-S948, SM8850)",
        models: &["SM-S948"],
        devices: &["m3q"],
        socs: &["SM8850"],
        platforms: &["canoe"],
        config: &[
            "encoder=auto",
            "session-mode=takeover",
            "display-ack=send",
            "gpu-level=deadline",
            "s26-gpu-refresh-budget=1",
            "s26-gpu-blob-prep=1",
            "gpu-anim-hold-ms=1200",
            "cpu-ui-hold-ms=250",
            "sensors-hz=20",
            "ram-session-reserve=2048M",
            "thermal-cap-uclamp-max=448",
            "thermal-cap-dwell-ms=120000",
            "hz=60",
            "clocks-top=oneui",
            "boot-args-add=oneios-malloc-reclaim=backboardd,SpringBoard oneios-icons-generation=8 oneios-disable-jobs-add=com.apple.PerfPowerServices,com.apple.mediaanalysisd,com.apple.mediaanalysisd.service,com.apple.intelligenceflowd,com.apple.intelligenceplatformd oneios-airfair-deadline=1 oneios-gpu-role=1 oneios-screenrec=1 oneios-prewarm=1 oneios-prewarm-archive=1 oneios-prox=1 oneios-baro=1",
        ],
        env: &[
            "ONEIOS_BRIGHT_MAX=2300",
            "ONEIOS_AUDIO_PROBE_PREFILL=1",
            "ONEIOS_CPU_FAST_FIRST=1",
            "ONEIOS_CPU_PIN_CORE_CTL=1",
        ],
        takeover: true,
    },
    HostDevice {
        name: "galaxy-s26",
        label: "Galaxy S26 (SM-S942 / SM-S941 / SC-51G, SM8850)",
        models: &["SM-S942", "SM-S941", "SC-51G", "SCG36"],
        devices: &["m1q"],
        socs: &["SM8850"],
        platforms: &["canoe"],
        config: &[
            "panel-fallback=1080x2340@120",
            "width=1179",
            "height=2556",
            "scale=3",
            "hz=120",
            "artwork-subtype=2556",
            "corner-radius=39",
            "encoder=auto",
            "session-mode=takeover",
            "display-ack=send",
            "cpu-pin=1",
            "brightness-hold-off=1",
            "memory-class=auto",
            "ram-session-reserve=2048M",
            "task-trim-idle=20",
            "hw-backend-haptics=treble",
            "wifi-cell-if-no-wifi=1",
            "cell-iradio=1",
            "gpu-level=deadline",
            "gpu-anim-hold-ms=400",
            "cpu-ui-hold-ms=100",
            "sensors-hz=20",
            "thermal-cap-uclamp-max=320",
            "thermal-cap-dwell-ms=60000",
            "boot-args-add=oneios-malloc-reclaim=backboardd,SpringBoard oneios-icons-generation=8 oneios-disable-jobs-add=com.apple.PerfPowerServices,com.apple.mediaanalysisd,com.apple.mediaanalysisd.service,com.apple.intelligenceflowd,com.apple.intelligenceplatformd,com.apple.biomed,com.apple.modelcatalogd,com.apple.analyticsd,com.apple.photoanalysisd,com.apple.suggestd,com.apple.siriknowledged,com.apple.spotlightknowledged,com.apple.spotlightknowledged.updater,com.apple.tipsd,com.apple.triald,com.apple.tailspind,com.apple.followupd,com.apple.gamed,com.apple.parsec-fbf oneios-airfair-deadline=1 oneios-gpu-role=1 oneios-screenrec=1 oneios-prewarm=1 oneios-prewarm-archive=1 oneios-prox=1 oneios-baro=1 oneios-fault-around=8",
        ],
        env: &[
            "ONEIOS_BRIGHT_MAX=2300",
            "ONEIOS_THERMAL_SOC_TRIPS=1",
            "ONEIOS_THERMAL_SOC_SAMPLES=3",
            "ONEIOS_CPU_FAST_FIRST=1",
            "ONEIOS_CPU_PIN_CORE_CTL=1",
        ],
        takeover: true,
    },
    HostDevice {
        name: "galaxy-s26-exynos",
        label: "Galaxy S26 (SM-S942 / SM-S941, s5e9965)",
        models: &["SM-S942", "SM-S941"],
        devices: &["m1s"],
        socs: &["s5e9965"],
        platforms: &["s5e9965", "erd9965"],
        config: &["gpu=2d", "panel-fallback=1080x2340@120", "hw-backend-haptics=treble", "hw-backend-fallback=1"],
        env: &["ONEIOS_CPU_FAST_FIRST=1"],
        takeover: false,
    },
    HostDevice {
        name: "galaxy-a56",
        label: "Galaxy A56 (SM-A566, Exynos 1580)",
        models: &["SM-A566"],
        devices: &["a56x"],
        socs: &["s5e8855"],
        platforms: &["s5e8855"],
        config: &[
            "gpu=auto",
            "panel-fallback=1080x2340@120",
            "width=720",
            "height=1560",
            "scale=2",
            "hz=60",
            "return-graceful-ms=4000",
            "astc=0",
            "hw-backend-haptics=treble",
            "hw-backend-fallback=1",
        ],
        env: &[],
        takeover: false,
    },
    HostDevice {
        name: "galaxy-a55",
        label: "Galaxy A55 (SM-A556, Exynos 1480)",
        models: &["SM-A556"],
        devices: &["a55x"],
        socs: &["s5e8845"],
        platforms: &["s5e8845"],
        config: &[
            "gpu=2d",
            "panel-fallback=1080x2340@120",
            "width=720",
            "height=1560",
            "scale=2",
            "hz=60",
            "return-graceful-ms=4000",
            "astc=0",
            "ios16-serial=ONEIOS16A55",
            "ram-heap=1",
        ],
        env: &[],
        takeover: false,
    },
    HostDevice {
        name: "xiaomi-mi-a3",
        label: "Xiaomi Mi A3 (laurel_sprout, SM6125)",
        models: &["Mi A3"],
        devices: &["laurel_sprout"],
        socs: &["SM6125", "Trinket"],
        platforms: &["trinket"],
        config: &[
            "gpu=auto",
            "panel-fallback=720x1560@60",
            "width=720",
            "height=1560",
            "scale=2",
            "hz=60",
            "return-graceful-ms=4000",
            "astc=0",
            "hw-backend=treble",
            "hw-backend-fallback=1",
            "ram-gpu-reserve=1024M",
            "ram-tasks=200",
            "ram-tasks-awake=100",
            "ram-task-cost=2M",
            "ram-session-reserve=512M",
            "sensors-hz=25",
        ],
        env: &["ONEIOS_BRIGHT_MAX=2047"],
        takeover: false,
    },
    HostDevice {
        name: "galaxy-flip6",
        label: "Galaxy Z Flip6 (SM-F741, SM8650)",
        models: &["SM-F741"],
        devices: &["b6q"],
        socs: &["SM8650"],
        platforms: &["pineapple"],
        config: &[
            "panel-fallback=1080x2640@120",
            "hw-backend-fallback=1",
            "sensors-hz=20",
            "ram-session-reserve=2048M",
        ],
        env: &["ONEIOS_CPU_FAST_FIRST=1", "ONEIOS_CPU_PIN_CORE_CTL=1"],
        takeover: false,
    },
    HostDevice {
        name: "galaxy-s23",
        label: "Galaxy S23 (SM-S911, SM8550)",
        models: &["SM-S911"],
        devices: &["dm1q"],
        socs: &["SM8550"],
        platforms: &["kalama"],
        config: &[
            "panel-fallback=1080x2340@120",
            "hw-backend-haptics=treble",
            "hw-backend-fallback=1",
            "session-mode=takeover",
            "display-ack=send",
            "gpu-level=hold",
            "gpu-anim-hold-ms=1200",
            "cpu-ui-hold-ms=250",
            "sensors-hz=20",
            "thermal-cap-uclamp-max=448",
            "thermal-cap-dwell-ms=120000",
            "boot-args-add=oneios-cpufreq-classes=0x3c8 oneios-malloc-reclaim=backboardd,SpringBoard oneios-icons-generation=8 oneios-disable-jobs-add=com.apple.PerfPowerServices,com.apple.mediaanalysisd,com.apple.mediaanalysisd.service,com.apple.intelligenceflowd,com.apple.intelligenceplatformd oneios-airfair-deadline=1 oneios-gpu-role=1 oneios-screenrec=1 oneios-prewarm=1 oneios-prewarm-archive=1 oneios-prox=1 oneios-baro=1",
        ],
        env: &["ONEIOS_CPU_FAST_FIRST=1", "ONEIOS_CPU_PIN_CORE_CTL=1"],
        takeover: true,
    },
    HostDevice {
        name: "galaxy-s22-plus",
        label: "Galaxy S22+ (SM-S906, SM8450)",
        models: &["SM-S906"],
        devices: &["g0q"],
        socs: &["SM8450"],
        platforms: &["taro"],
        config: &[
            "panel-fallback=1080x2340@120",
            "corner-radius=34",
            "gpu=auto",
            "session-mode=hosted",
        ],
        env: &[],
        takeover: false,
    },
];

/// What was read (an empty string: not there).
#[derive(Default, Debug, Clone)]
pub struct Facts {
    pub model: String,
    pub device: String,
    pub platform: String,
    pub soc_model: String,
    pub soc_manufacturer: String,
    pub machine: String,
    pub soc_id: String,
    pub compatible: String,
}

const PROPS: [&str; 5] =
    ["ro.product.model", "ro.product.device", "ro.board.platform", "ro.soc.model", "ro.soc.manufacturer"];

/// One `adb shell` call, as the shell user (getprop and these files need no root): KEY=VALUE lines.
pub const READ_SCRIPT: &str =
    "for k in ro.product.model ro.product.device ro.board.platform ro.soc.model ro.soc.manufacturer; do \
echo \"$k=$(getprop $k)\"; done; echo \"soc0.machine=$(cat /sys/devices/soc0/machine 2>/dev/null)\"; \
echo \"soc0.soc_id=$(cat /sys/devices/soc0/soc_id 2>/dev/null)\"; \
echo \"dt=$(cat /proc/device-tree/compatible 2>/dev/null | tr '\\0' ',')\"";

/// The facts from [`READ_SCRIPT`]'s output.
pub fn parse(out: &str) -> Facts {
    let mut f = Facts::default();
    for line in out.lines() {
        let Some((key, value)) = line.split_once('=') else {
            continue;
        };
        let value = value.trim().trim_end_matches(',').to_string();
        match key.trim() {
            "ro.product.model" => f.model = value,
            "ro.product.device" => f.device = value,
            "ro.board.platform" => f.platform = value,
            "ro.soc.model" => f.soc_model = value,
            "ro.soc.manufacturer" => f.soc_manufacturer = value,
            "soc0.machine" => f.machine = value,
            "soc0.soc_id" => f.soc_id = value,
            "dt" => f.compatible = value,
            _ => {}
        }
    }
    f
}

pub fn read(adb: &Adb) -> Result<Facts> {
    Ok(parse(&adb.shell(READ_SCRIPT)?.out))
}

/// A compatible entry "vendor,NAME" whose NAME is `name`, any case (host_device.rs's compatible_has).
fn compatible_has(list: &str, name: &str) -> bool {
    let parts: Vec<&str> = list.split(',').collect();
    parts.chunks(2).any(|pair| pair.len() == 2 && pair[1].eq_ignore_ascii_case(name))
}

/// The entry the facts match, in host_device.rs's order, and the fact that matched it.
pub fn matched(f: &Facts) -> Option<(&'static HostDevice, String)> {
    let any_case = |list: &[&str], value: &str| !value.is_empty() && list.iter().any(|s| s.eq_ignore_ascii_case(value));
    // Do not apply this unverified port to other SM8450 phones or the Exynos S22+.
    if let Some(e) = TABLE.iter().find(|e| {
        e.name == "galaxy-s22-plus"
            && e.models.iter().any(|m| f.model.starts_with(m))
            && any_case(e.devices, &f.device)
            && any_case(e.socs, &f.soc_model)
    }) {
        return Some((e, format!("ro.product.model={}", f.model)));
    }
    let candidates = || TABLE.iter().filter(|e| e.name != "galaxy-s22-plus");
    if !f.model.is_empty() {
        let model_matches = |e: &&HostDevice| e.models.iter().any(|m| f.model.starts_with(m));
        let hw_agrees = |e: &&HostDevice| {
            any_case(e.devices, &f.device)
                || (!f.soc_model.is_empty() && e.socs.iter().any(|s| s.eq_ignore_ascii_case(&f.soc_model)))
                || (!f.machine.is_empty() && e.socs.iter().any(|s| s.eq_ignore_ascii_case(&f.machine)))
                || any_case(e.platforms, &f.platform)
                || (!f.compatible.is_empty()
                    && e.socs.iter().chain(e.platforms).any(|n| compatible_has(&f.compatible, n)))
        };
        if let Some(e) = candidates().filter(model_matches).find(hw_agrees).or_else(|| candidates().find(model_matches))
        {
            return Some((e, format!("ro.product.model={}", f.model)));
        }
    }
    if !f.device.is_empty() {
        if let Some(e) = candidates().find(|e| e.devices.iter().any(|d| d.eq_ignore_ascii_case(&f.device))) {
            return Some((e, format!("ro.product.device={}", f.device)));
        }
    }
    for e in candidates() {
        for s in e.socs {
            if !f.soc_model.is_empty() && s.eq_ignore_ascii_case(&f.soc_model) {
                return Some((e, format!("ro.soc.model={} (the SoC's entry)", f.soc_model)));
            }
            if !f.machine.is_empty() && s.eq_ignore_ascii_case(&f.machine) {
                return Some((e, format!("soc0.machine={} (the SoC's entry)", f.machine)));
            }
        }
    }
    if !f.platform.is_empty() {
        if let Some(e) = candidates().find(|e| e.platforms.iter().any(|p| p.eq_ignore_ascii_case(&f.platform))) {
            return Some((e, format!("ro.board.platform={} (the SoC's entry)", f.platform)));
        }
    }
    if !f.compatible.is_empty() {
        if let Some(e) =
            candidates().find(|e| e.socs.iter().chain(e.platforms).any(|n| compatible_has(&f.compatible, n)))
        {
            return Some((e, format!("the device tree's compatible {} (the SoC's entry)", f.compatible)));
        }
    }
    None
}

/// "ro.product.model=SM-S928B ro.product.device=e3q ..." (host_device.rs's host_describe).
pub fn describe(f: &Facts) -> String {
    let values = [&f.model, &f.device, &f.platform, &f.soc_model, &f.soc_manufacturer];
    let mut out: Vec<String> = PROPS
        .iter()
        .zip(values)
        .map(|(k, v)| format!("{k}={}", if v.is_empty() { "(none)" } else { v.as_str() }))
        .collect();
    for (k, v) in [("soc0.machine", &f.machine), ("soc0.soc_id", &f.soc_id), ("dt", &f.compatible)] {
        if !v.is_empty() {
            out.push(format!("{k}={v}"));
        }
    }
    out.join(" ")
}

/// The status line: "host: NAME (LABEL), matched by ...; defaults: ..." or "host: unknown phone (...)".
pub fn line(f: &Facts) -> String {
    match matched(f) {
        Some((e, why)) => {
            let defaults: Vec<&str> = e.config.iter().chain(e.env).copied().collect();
            let defaults = if defaults.is_empty() { "none (today's)".to_string() } else { defaults.join(", ") };
            format!("host: {} ({}), matched by {why}; defaults: {defaults}", e.name, e.label)
        }
        None => format!("host: unknown phone ({}): xnuhost keeps today's defaults, hw-backend-haptics=treble, hw-backend-fallback=1 (host-device=NAME forces one)", describe(f)),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn facts(model: &str, device: &str, platform: &str, soc: &str) -> Facts {
        Facts {
            model: model.into(),
            device: device.into(),
            platform: platform.into(),
            soc_model: soc.into(),
            ..Default::default()
        }
    }

    #[test]
    fn each_phone_and_unknown() {
        let name = |f: &Facts| matched(f).map(|(e, _)| e.name).unwrap_or("unknown");
        assert_eq!(name(&facts("SM-S928B", "e3q", "pineapple", "SM8650")), "galaxy-s24-ultra");
        // Every S24 Ultra model number, by its own model (host_device.c's record): US, Canada, Korea, China.
        for model in ["SM-S928U", "SM-S928U1", "SM-S928W", "SM-S928N", "SM-S9280"] {
            let (e, why) = matched(&facts(model, "e3q", "pineapple", "SM8650")).expect(model);
            assert_eq!((e.name, why), ("galaxy-s24-ultra", format!("ro.product.model={model}")));
        }
        assert_eq!(name(&facts("SM-S938B", "pa3q", "sun", "SM8750")), "galaxy-s25-ultra");
        assert_eq!(name(&facts("SM-S931B", "pa1q", "sun", "SM8750")), "galaxy-s25");
        // The S25+ (Clysmic590/OneIOS-s25plus): by its model, its codename alone, and never the S25 Ultra's SoC entry.
        assert_eq!(name(&facts("SM-S936B", "pa2q", "sun", "SM8750")), "galaxy-s25-plus");
        assert_eq!(name(&facts("SM-S936U1", "pa2q", "sun", "SM8750")), "galaxy-s25-plus");
        assert_eq!(name(&facts("", "pa2q", "", "")), "galaxy-s25-plus");
        assert_eq!(name(&facts("SM-S936B", "", "", "SM8750")), "galaxy-s25-plus");
        assert_eq!(name(&facts("SM-S948B", "", "", "SM8850")), "galaxy-s26-ultra");
        // The S26 Ultra by its codename and platform alone (port-sm8850-s26: m3q, canoe [F]), as a ROM that renames it.
        assert_eq!(name(&facts("Galaxy S26 Ultra", "m3q", "", "")), "galaxy-s26-ultra");
        assert_eq!(name(&facts("", "", "canoe", "")), "galaxy-s26-ultra");
        assert_eq!(name(&facts("SC-51G", "m1q", "canoe", "SM8850")), "galaxy-s26");
        assert_eq!(name(&facts("SM-S942U", "m1q", "canoe", "SM8850")), "galaxy-s26");
        assert_eq!(name(&facts("SM-S942B", "m1s", "s5e9965", "s5e9965")), "galaxy-s26-exynos");
        assert_eq!(name(&facts("", "m1s", "", "")), "galaxy-s26-exynos");
        assert_eq!(name(&facts("SM-A566E", "a56x", "s5e8855", "s5e8855")), "galaxy-a56");
        assert_eq!(name(&facts("SM-A556B", "a55x", "s5e8845", "s5e8845")), "galaxy-a55");
        assert_eq!(name(&facts("SM-A556E", "a55x", "s5e8845", "s5e8845")), "galaxy-a55");
        assert_eq!(name(&facts("", "a55x", "", "")), "galaxy-a55");
        // The Galaxy Z Flip6 (docs/flip6.md): SM-F741, b6q, SM8650, pineapple — by model, codename, SoC and platform.
        assert_eq!(name(&facts("SM-F741B", "b6q", "pineapple", "SM8650")), "galaxy-flip6");
        assert_eq!(name(&facts("", "b6q", "", "")), "galaxy-flip6");
        // The Galaxy S23 (issue #111): SM-S911, dm1q, SM8550, kalama — by model, codename, SoC and platform.
        assert_eq!(name(&facts("SM-S911B", "dm1q", "kalama", "SM8550")), "galaxy-s23");
        assert_eq!(name(&facts("", "dm1q", "", "")), "galaxy-s23");
        assert_eq!(name(&facts("SM-S911U", "", "", "SM8550")), "galaxy-s23");
        assert_eq!(name(&facts("", "", "kalama", "")), "galaxy-s23");
        // Xiaomi Mi A3 (laurel_sprout, SM6125 / trinket): model, codename with empty ro.soc.model, SoC, and platform.
        assert_eq!(name(&facts("Mi A3", "laurel_sprout", "trinket", "SM6125")), "xiaomi-mi-a3");
        assert_eq!(name(&facts("", "laurel_sprout", "trinket", "")), "xiaomi-mi-a3");
        assert_eq!(name(&facts("", "", "trinket", "")), "xiaomi-mi-a3");
        assert_eq!(name(&facts("", "", "", "Trinket")), "xiaomi-mi-a3");
        assert_eq!(name(&facts("", "pa1q", "", "")), "galaxy-s25");
        assert_eq!(name(&facts("SM-S921B", "e1q", "pineapple", "SM8650")), "galaxy-s24-ultra");
        assert_eq!(name(&facts("", "", "SUN", "")), "galaxy-s25-ultra");
        assert_eq!(name(&facts("Pixel 11 Pro", "frankel", "zuma", "Tensor G5")), "unknown");
        let dt = Facts { compatible: "qcom,pineapple-mtp,qcom,pineapple".into(), ..Default::default() };
        assert_eq!(name(&dt), "galaxy-s24-ultra");
        let dt = Facts { compatible: "qcom,pineapple-mtp".into(), ..Default::default() };
        assert_eq!(name(&dt), "unknown");
        let m = Facts { machine: "SM8850".into(), ..Default::default() };
        assert_eq!(name(&m), "galaxy-s26-ultra");
    }

    #[test]
    fn lines() {
        let f = parse("ro.product.model=SM-S928B\nro.product.device=e3q\nro.board.platform=pineapple\nro.soc.model=SM8650\nro.soc.manufacturer=QTI\nsoc0.machine=\nsoc0.soc_id=\ndt=\n");
        assert!(line(&f).starts_with("host: galaxy-s24-ultra (Galaxy S24 Ultra (SM-S928, SM8650)), matched by ro.product.model=SM-S928B; defaults: pen=auto, encoder=auto, session-mode=takeover, display-ack=send, gpu-level=hold, gpu-anim-hold-ms=1200, cpu-ui-hold-ms=250, sensors-hz=20, ram-session-reserve=2048M, thermal-cap-uclamp-max=640, thermal-cap-dwell-ms=30000, boot-args-add=oneios-cpufreq-classes=0x3c8"));
        assert!(line(&f).ends_with("ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1"));
        let f = parse("ro.product.model=SM-A566E\nro.soc.model=s5e8855\n");
        assert_eq!(line(&f), "host: galaxy-a56 (Galaxy A56 (SM-A566, Exynos 1580)), matched by ro.product.model=SM-A566E; defaults: gpu=auto, panel-fallback=1080x2340@120, width=720, height=1560, scale=2, hz=60, return-graceful-ms=4000, astc=0, hw-backend-haptics=treble, hw-backend-fallback=1");
        let f = parse("ro.product.model=SM-A556B\nro.soc.model=s5e8845\n");
        assert_eq!(line(&f), "host: galaxy-a55 (Galaxy A55 (SM-A556, Exynos 1480)), matched by ro.product.model=SM-A556B; defaults: gpu=2d, panel-fallback=1080x2340@120, width=720, height=1560, scale=2, hz=60, return-graceful-ms=4000, astc=0, ios16-serial=ONEIOS16A55, ram-heap=1");
        let f = parse(
            "ro.product.model=Mi A3\nro.product.device=laurel_sprout\nro.board.platform=trinket\nro.soc.model=\n",
        );
        assert_eq!(line(&f), "host: xiaomi-mi-a3 (Xiaomi Mi A3 (laurel_sprout, SM6125)), matched by ro.product.model=Mi A3; defaults: gpu=auto, panel-fallback=720x1560@60, width=720, height=1560, scale=2, hz=60, return-graceful-ms=4000, astc=0, hw-backend=treble, hw-backend-fallback=1, ram-gpu-reserve=1024M, ram-tasks=200, ram-tasks-awake=100, ram-task-cost=2M, ram-session-reserve=512M, sensors-hz=25, ONEIOS_BRIGHT_MAX=2047");
        let f = parse("ro.product.model=SM-S931B\nro.product.device=pa1q\nro.soc.model=SM8750\n");
        assert!(line(&f).contains("clocks-top=oneui, gpu-level=deadline, gpu-anim-hold-ms=400, cpu-ui-hold-ms=100"));
        assert!(line(&f).contains("thermal-cap-uclamp-max=320, thermal-cap-dwell-ms=60000, ONEIOS_THERMAL_SOC_TRIPS=1"));
        assert!(line(&f).contains("ONEIOS_THERMAL_SKIN=39,42,44,46,47"));
        let f = parse("ro.product.model=SM-S936B\nro.product.device=pa2q\nro.soc.model=SM8750\n");
        assert!(line(&f).starts_with("host: galaxy-s25-plus (Galaxy S25+ (SM-S936, SM8750)), matched by ro.product.model=SM-S936B; defaults: panel-fallback=1440x3120@120, boot-args-add=oneios-hid-buttons-builtin=1 oneios-button-haptics=1"));
        assert!(line(&f).ends_with("thermal-cap-uclamp-max=448, thermal-cap-dwell-ms=120000, ONEIOS_THERMAL_SOC_TRIPS=1, ONEIOS_THERMAL_SOC_SAMPLES=3, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1"));
        let f = parse("ro.product.model=SM-S938B\nro.product.device=pa3q\nro.soc.model=SM8750\n");
        assert!(line(&f).starts_with("host: galaxy-s25-ultra (Galaxy S25 Ultra (SM-S938, SM8750)), matched by ro.product.model=SM-S938B; defaults: panel-fallback=1440x3120@120, width=1179, height=2556, scale=3, artwork-subtype=2556, corner-radius=19, hz=60, boot-args-add=oneios-hid-buttons-builtin=1 oneios-button-haptics=1 oneios-malloc-reclaim=backboardd,SpringBoard"));
        assert!(line(&f).contains("oneios-fault-around=8"));
        assert!(line(&f).ends_with("thermal-cap-uclamp-max=320, thermal-cap-dwell-ms=120000, clocks-top=oneui, ONEIOS_THERMAL_SOC_TRIPS=1, ONEIOS_THERMAL_SOC_SAMPLES=3, ONEIOS_THERMAL_SKIN=39,42,44,46,47, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1, ONEIOS_CPU_ALL_P=1"));
        let f = parse("ro.product.model=SM-S948B\nro.soc.model=SM8850\n");
        assert!(line(&f).contains("defaults: encoder=auto, session-mode=takeover, display-ack=send"));
        assert!(line(&f).ends_with(
            "ONEIOS_BRIGHT_MAX=2300, ONEIOS_AUDIO_PROBE_PREFILL=1, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1"
        ));
        let f =
            parse("ro.product.model=SM-S911B\nro.product.device=dm1q\nro.board.platform=kalama\nro.soc.model=SM8550\n");
        assert!(line(&f).starts_with("host: galaxy-s23 (Galaxy S23 (SM-S911, SM8550)), matched by ro.product.model=SM-S911B; defaults: panel-fallback=1080x2340@120, hw-backend-haptics=treble, hw-backend-fallback=1, session-mode=takeover, display-ack=send"));
        assert!(line(&f).ends_with("ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1"));
        let f = parse("ro.product.model=SC-51G\nro.product.device=m1q\nro.board.platform=canoe\nro.soc.model=SM8850\n");
        assert!(line(&f).contains("width=1179, height=2556, scale=3, hz=120, artwork-subtype=2556, corner-radius=39"));
        assert!(line(&f).contains("cpu-pin=1, brightness-hold-off=1, memory-class=auto, ram-session-reserve=2048M, task-trim-idle=20, hw-backend-haptics=treble, wifi-cell-if-no-wifi=1, cell-iradio=1"));
        assert!(line(&f).contains(
            "gpu-level=deadline, gpu-anim-hold-ms=400, cpu-ui-hold-ms=100, sensors-hz=20, thermal-cap-uclamp-max=320, thermal-cap-dwell-ms=60000"
        ));
        assert!(line(&f).contains("oneios-fault-around=8") && !line(&f).contains("clocks-top=oneui"));
        let f = parse("ro.product.model=Pixel 11 Pro\nro.soc.model=Tensor G5\nsoc0.soc_id=519\ndt=google,zuma,\n");
        assert_eq!(
            line(&f),
            "host: unknown phone (ro.product.model=Pixel 11 Pro ro.product.device=(none) ro.board.platform=(none) ro.soc.model=Tensor G5 \
             ro.soc.manufacturer=(none) soc0.soc_id=519 dt=google,zuma): xnuhost keeps today's defaults, hw-backend-haptics=treble, hw-backend-fallback=1 (host-device=NAME forces one)"
        );
    }

    #[test]
    fn s22_plus_requires_snapdragon_model_codename_and_soc() {
        for (model, device, soc, expected) in [
            ("SM-S906U1", "g0q", "SM8450", true),
            ("SM-S906B", "g0s", "s5e9925", false),
            ("SM-S901U", "r0q", "SM8450", false),
            ("SM-S908U", "b0q", "SM8450", false),
            ("unknown", "g0q", "SM8450", false),
            ("SM-S906U1", "g0q", "", false),
            ("SM-S906U1", "", "SM8450", false),
        ] {
            let f = parse(&format!(
                "ro.product.model={model}\nro.product.device={device}\nro.soc.model={soc}\nro.board.platform=taro\n"
            ));
            let found = matched(&f).map(|(row, _)| row);
            if expected {
                let row = found.expect("S22+ host row");
                assert_eq!(row.name, "galaxy-s22-plus");
                assert!(!row.takeover);
                assert!(row.config.contains(&"session-mode=hosted"));
            } else {
                assert!(found.is_none(), "unexpected host row for {model}/{device}/{soc}");
            }
        }
    }

    /// The strings of `field: &["a", "b"],` (or `field: NONE,`) in one entry of the bridges' Rust table.
    fn rs_list(entry: &str, field: &str) -> Vec<String> {
        let key = format!("{field}: &[");
        let Some(at) = entry.find(&key) else {
            return Vec::new();
        };
        let rest = &entry[at + key.len()..];
        let body = &rest[..rest.find(']').expect("a closing bracket")];
        body.split('"').skip(1).step_by(2).map(str::to_string).collect()
    }

    fn rs_string(entry: &str, field: &str) -> String {
        let key = format!("{field}: \"");
        let at = entry.find(&key).unwrap_or_else(|| panic!("no {field} in {entry}")) + key.len();
        entry[at..at + entry[at..].find('"').unwrap()].to_string()
    }

    #[test]
    fn table_matches_the_bridges() {
        let path = concat!(env!("CARGO_MANIFEST_DIR"), "/../../../../runtime/bridges/hw/host_device.rs");
        let source = std::fs::read_to_string(path).expect("runtime/bridges/hw/host_device.rs");
        let start = source.find("static TABLE: [HostDevice; ").expect("the table");
        let body = &source[start..start + source[start..].find("\n];").expect("the table's end")];
        let code: String = body.lines().filter(|l| !l.trim_start().starts_with("//")).collect::<Vec<_>>().join("\n");
        let entries: Vec<&str> = code.split("HostDevice {").skip(1).collect();
        assert_eq!(entries.len(), TABLE.len(), "host_device.rs has {} entries, host.rs {}", entries.len(), TABLE.len());
        for (b, r) in entries.iter().zip(TABLE) {
            assert_eq!(rs_string(b, "name"), r.name);
            assert_eq!(rs_string(b, "label"), r.label);
            for (field, ours) in [
                ("models", r.models),
                ("devices", r.devices),
                ("socs", r.socs),
                ("platforms", r.platforms),
                ("config", r.config),
                ("env", r.env),
            ] {
                assert_eq!(
                    rs_list(b, field),
                    ours.iter().map(|s| s.to_string()).collect::<Vec<_>>(),
                    "{}: {field}",
                    r.name
                );
            }
            assert_eq!(b.contains("takeover: true"), r.takeover, "{}: takeover", r.name);
        }
    }
}
