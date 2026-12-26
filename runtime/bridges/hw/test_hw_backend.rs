// SPDX-License-Identifier: MIT
//! Host unit tests of the hardware backend layer (C: hw/test_hw_backend.c): the settings, the merge of the command line
//! over the image set's xnuhost.conf, the environment of the ctl tools, the choice and its log lines; and the host
//! device table and its detection on stand-in property dumps and sysfs folders.

use super::testdir::{env_lock, TempDir};
use super::*;
use crate::log::{Capture, Level};
use std::env;

/// A stand-in phone's properties as `adb shell getprop` prints them.
fn phone(
    dir: &TempDir,
    name: &str,
    model: &str,
    device: &str,
    platform: &str,
    soc: &str,
    manufacturer: &str,
) -> String {
    dir.put(
        &format!("{name}.props"),
        format!(
            "[ro.build.version.release]: [16]\n[ro.product.model]: [{model}]\n[ro.product.device]: [{device}]\n\
             [ro.board.platform]: [{platform}]\n[ro.soc.model]: [{soc}]\n[ro.soc.manufacturer]: [{manufacturer}]\n\
             [ro.product.name]: [x]\n"
        ),
    )
}

/// The entry's name ("unknown", "error") and why.
fn detect(props: &str, root: &str) -> (&'static str, String) {
    match host_choose("auto", props, root) {
        Err(why) => ("error", why),
        Ok((e, _, why)) => (e.map_or("unknown", |e| e.name), why),
    }
}

#[test]
fn host_device() {
    let _env = env_lock();
    let tmp = TempDir::new("host");
    let empty = tmp.at("empty-root");
    std::fs::create_dir_all(&empty).unwrap();

    // The table: the home device first; names unique; every entry matches by a model; its xnuhost settings are only the
    // keys the config merges as device defaults (gpu, panel-fallback, hz, width, height, scale, return-graceful-ms, astc,
    // ios16-serial, pen, encoder, ram-gpu-reserve, ram-tasks, ram-tasks-awake, ram-task-cost, ram-session-reserve,
    // ram-heap, hw-backend*), its
    // environment ones only
    // variables a bridge (or the audio helper, which inherits them) reads. The S24 Ultra's entry holds no environment
    // default: its bridges behave as today.
    let t = host_table();
    assert!(t.len() == 13 && t[0].name == "galaxy-s24-ultra");
    for (i, e) in t.iter().enumerate() {
        assert!(!e.name.is_empty() && !e.label.is_empty() && !e.models.is_empty());
        assert!(std::ptr::eq(host_find(e.name).unwrap(), e));
        assert!(t[..i].iter().all(|o| !o.name.eq_ignore_ascii_case(e.name)));
        for c in e.config {
            let key = c.split('=').next().unwrap_or("");
            let device_key = matches!(
                key,
                "gpu"
                    | "panel-fallback"
                    | "corner-radius"
                    | "artwork-subtype"
                    | "boot-args-add"
                    | "thermal-cap"
                    | "thermal-cap-dwell-ms"
                    | "thermal-cap-uclamp-max"
                    | "display-ack"
                    | "gpu-anim-hold-ms"
                    | "cpu-ui-hold-ms"
                    | "hz"
                    | "width"
                    | "height"
                    | "scale"
                    | "return-graceful-ms"
                    | "astc"
                    | "ios16-serial"
                    | "pen"
                    | "encoder"
                    | "session-mode"
                    | "wifi"
                    | "gpu-level"
                    | "s26-gpu-refresh-budget"
                    | "s26-gpu-blob-prep"
                    | "ram-gpu-reserve"
                    | "ram-tasks"
                    | "ram-tasks-awake"
                    | "ram-task-cost"
                    | "ram-session-reserve"
                    | "ram-heap"
                    | "sensors-hz"
                    | "memory-class"
                    | "brightness-hold-off"
                    | "clocks-top"
                    | "task-trim-idle"
                    | "cpu-pin"
                    | "wifi-cell-if-no-wifi"
                    | "cell-iradio"
            );
            assert!(device_key || key.starts_with("hw-backend"), "{c}");
        }
        for v in e.env {
            assert!(
                v.starts_with("ONEIOS_BRIGHT_MAX=")
                    || v.starts_with("ONEIOS_THERMAL_SOC_TRIPS=")
                    || v.starts_with("ONEIOS_THERMAL_SOC_SAMPLES=")
                    || v.starts_with("ONEIOS_THERMAL_SKIN=")
                    || v.starts_with("ONEIOS_AUDIO_PROBE_PREFILL=")
                    || v.starts_with("ONEIOS_CPU_FAST_FIRST=")
                    || v.starts_with("ONEIOS_CPU_PIN_CORE_CTL=")
                    || v.starts_with("ONEIOS_CPU_ALL_P=")
                    || v.starts_with("ONEIOS_WIFI_CELL_IF_NO_WIFI="),
                "{v}"
            );
        }
    }
    for e in t {
        let is_ultra = e.name == "galaxy-s26-ultra";
        assert_eq!(e.config.contains(&"s26-gpu-refresh-budget=1"), is_ultra, "{}", e.name);
        assert_eq!(e.config.contains(&"s26-gpu-blob-prep=1"), is_ultra, "{}", e.name);
    }
    // The home device (S24 Ultra): usage-based full GPU/CPU ramping + Boot11-proved fast-first / core_ctl pins.
    assert!(
        t[0].config.contains(&"pen=auto")
            && t[0].config.contains(&"encoder=auto")
            && t[0].config.contains(&"session-mode=takeover")
            && t[0].config.contains(&"gpu-level=hold")
            && t[0].config.contains(&"gpu-anim-hold-ms=1200")
            && t[0].config.contains(&"cpu-ui-hold-ms=250")
            && t[0].config.contains(&"thermal-cap-uclamp-max=640")
            && t[0].config.contains(&"thermal-cap-dwell-ms=30000")
            && t[0].config.contains(&"sensors-hz=20")
            && t[0].config.contains(&"ram-session-reserve=2048M")
            && t[0].config.iter().any(|c| c.contains("oneios-fault-around=8"))
            && t[0].env == ["ONEIOS_CPU_FAST_FIRST=1", "ONEIOS_CPU_PIN_CORE_CTL=1"]
            && t[0].takeover
    );
    // Galaxy S25 Ultra: keeps metal2vulkan-rt / camera / pen=auto / encoder=auto / 1440x3120@120 + oneios-fault-around=8;
    // since 2026-12-08 the cooler @3x frame (1179x2556 @3x subtype 2556 corner-radius 19 at 60 Hz, gpu-level=deadline) and the earlier step.
    let s25u = host_find("galaxy-s25-ultra").unwrap();
    assert!(
        s25u.config.contains(&"panel-fallback=1440x3120@120")
            && [
                "width=1179",
                "height=2556",
                "scale=3",
                "artwork-subtype=2556",
                "corner-radius=19",
                "hz=60",
                "gpu-level=deadline",
                "thermal-cap-uclamp-max=320",
            ]
            .iter()
            .all(|k| s25u.config.contains(k))
            && !s25u.config.iter().any(|c| c.starts_with("gpu-anim-hold-ms=") || *c == "gpu-level=hold")
            && s25u.env.contains(&"ONEIOS_THERMAL_SKIN=39,42,44,46,47")
            && s25u.config.contains(&"pen=auto")
            && s25u.config.contains(&"encoder=auto")
            && s25u.config.iter().any(|c| c.starts_with("boot-args-add=") && c.contains("oneios-fault-around=8"))
            && s25u.takeover
    );
    assert!(std::ptr::eq(host_find("GALAXY-A56").unwrap(), &t[7]) && host_find("pixel").is_none());
    assert!(std::ptr::eq(host_find("GALAXY-A55").unwrap(), &t[8]));
    assert!(std::ptr::eq(host_find("XIAOMI-MI-A3").unwrap(), &t[9]));
    assert!(std::ptr::eq(host_find("GALAXY-FLIP6").unwrap(), &t[10]));
    assert!(std::ptr::eq(host_find("GALAXY-S23").unwrap(), &t[11]) && host_find("pixel").is_none());
    assert_eq!(
        host_names(),
        "galaxy-s24-ultra, galaxy-s25-ultra, galaxy-s25, galaxy-s25-plus, galaxy-s26-ultra, galaxy-s26, galaxy-s26-exynos, galaxy-a56, galaxy-a55, xiaomi-mi-a3, galaxy-flip6, galaxy-s23, galaxy-s22-plus"
    );

    // Each known phone by its model (the phone gates' properties).
    let p = phone(&tmp, "s24u", "SM-S928B", "e3q", "pineapple", "SM8650", "QTI");
    assert_eq!(detect(&p, &empty), ("galaxy-s24-ultra", "matched by ro.product.model=SM-S928B".to_owned()));
    // Every S24 Ultra model number gets the home entry by its own model (host_device.rs's record): the US, Canadian
    // (SM-S928W, with the US vendor partition that nothing here reads), Korean and Chinese ones.
    for model in ["SM-S928U", "SM-S928U1", "SM-S928W", "SM-S928N", "SM-S9280"] {
        let p = phone(&tmp, model, model, "e3q", "pineapple", "SM8650", "QTI");
        assert_eq!(detect(&p, &empty), ("galaxy-s24-ultra", format!("matched by ro.product.model={model}")));
    }
    // The SM-S928W as its stock firmware reports it (the OneOS fork's public issue 128): the US bootloader and vendor
    // model.
    let p = tmp.put(
        "s928w-stock.props",
        "[ro.product.model]: [SM-S928W]\n[ro.product.vendor.model]: [SM-S928U]\n[ro.bootloader]: [S928USQU6EZIF]\n\
         [ro.product.device]: [e3q]\n[ro.board.platform]: [pineapple]\n[ro.soc.model]: [SM8650]\n",
    );
    assert_eq!(detect(&p, &empty), ("galaxy-s24-ultra", "matched by ro.product.model=SM-S928W".to_owned()));
    // The S26 Ultra by its codename and by its platform alone (docs/s26.md: m3q, canoe [F]), as a ROM that renames it.
    let p = phone(&tmp, "s26u-rom", "Galaxy S26 Ultra", "m3q", "", "", "");
    assert_eq!(detect(&p, &empty), ("galaxy-s26-ultra", "matched by ro.product.device=m3q".to_owned()));
    let p = phone(&tmp, "s26u-board", "", "", "canoe", "", "");
    let (got, why) = detect(&p, &empty);
    assert!(got == "galaxy-s26-ultra" && why.contains("ro.board.platform=canoe"), "{got} {why}");
    for (name, model, device, platform, soc, maker, want) in [
        ("s25u", "SM-S938B", "pa3q", "sun", "SM8750", "QTI", "galaxy-s25-ultra"),
        ("s25", "SM-S931B", "pa1q", "sun", "SM8750", "QTI", "galaxy-s25"),
        ("s25plus", "SM-S936B", "pa2q", "sun", "SM8750", "QTI", "galaxy-s25-plus"),
        ("s25plus-u", "SM-S936U", "pa2q", "sun", "SM8750", "QTI", "galaxy-s25-plus"),
        ("s26u", "SM-S948B", "", "", "SM8850", "QTI", "galaxy-s26-ultra"),
        ("s26-sc51g", "SC-51G", "m1q", "canoe", "SM8850", "QTI", "galaxy-s26"),
        ("s26-snap", "SM-S942B", "m1q", "canoe", "SM8850", "QTI", "galaxy-s26"),
        ("s26-exynos", "SM-S942B", "m1s", "s5e9965", "s5e9965", "Samsung", "galaxy-s26-exynos"),
        ("a56", "SM-A566E", "a56x", "s5e8855", "s5e8855", "Samsung", "galaxy-a56"),
        ("a55", "SM-A556B", "a55x", "s5e8845", "s5e8845", "Samsung", "galaxy-a55"),
        ("a55-225", "SM-A556E", "a55x", "s5e8845", "s5e8845", "Samsung", "galaxy-a55"),
        ("mia3", "Mi A3", "laurel_sprout", "trinket", "SM6125", "QTI", "xiaomi-mi-a3"),
        ("flip6", "SM-F741B", "b6q", "pineapple", "SM8650", "QTI", "galaxy-flip6"),
        ("s22-plus", "SM-S906U1", "g0q", "taro", "SM8450", "QTI", "galaxy-s22-plus"),
        ("s22-plus-exynos", "SM-S906B", "g0s", "s5e9925", "s5e9925", "Samsung", "unknown"),
        ("s22-other-device", "SM-S908U", "b0q", "taro", "SM8450", "QTI", "unknown"),
        ("s22-only-platform", "", "", "taro", "", "", "unknown"),
        ("s23", "SM-S911B", "dm1q", "kalama", "SM8550", "QTI", "galaxy-s23"),
        ("s23-plat", "", "", "kalama", "", "", "galaxy-s23"),
    ] {
        let p = phone(&tmp, name, model, device, platform, soc, maker);
        let (got, why) = detect(&p, &empty);
        assert!(got == want && (want == "unknown" || why.contains(model)), "{name}: {got} {why}");
    }
    // The Galaxy A55: the A56's frame and fallback, 2D first (the Xclipse 530's 3D is untested), evdev haptics
    // (sec_vibrator_inputff is a force-feedback device, so no treble haptics as on the A56).
    let a55 = host_find("galaxy-a55").unwrap();
    assert!(a55.config.contains(&"gpu=2d") && a55.config.contains(&"panel-fallback=1080x2340@120"));
    assert!(
        a55.config.contains(&"width=720") && a55.config.contains(&"height=1560") && a55.config.contains(&"scale=2")
    );
    assert!(
        a55.config.contains(&"hz=60")
            && a55.config.contains(&"return-graceful-ms=4000")
            && a55.config.contains(&"astc=0")
    );
    // iOS 16.5's About says this phone's serial, not the A56's default ONEIOS16A56
    assert!(a55.config.contains(&"ios16-serial=ONEIOS16A55"));
    assert!(a55.config.contains(&"ram-heap=1"), "its sgpu cannot import a udmabuf");
    assert!(!host_find("galaxy-a56").unwrap().config.iter().any(|c| c.starts_with("ios16-serial")));
    assert!(!a55.config.iter().any(|c| c.starts_with("hw-backend")) && a55.env.is_empty() && !a55.takeover);
    // Xiaomi Mi A3 (laurel_sprout) on 4.14 / LineageOS where ro.soc.model is often empty: matched by model, codename, or platform.
    let p = phone(&tmp, "mia3-nosoc", "", "laurel_sprout", "trinket", "", "");
    assert_eq!(detect(&p, &empty), ("xiaomi-mi-a3", "matched by ro.product.device=laurel_sprout".to_owned()));
    let p = phone(&tmp, "mia3-plat", "", "", "trinket", "", "");
    let (got, why) = detect(&p, &empty);
    assert!(got == "xiaomi-mi-a3" && why.contains("ro.board.platform=trinket"), "{got} {why}");
    let mia3 = host_find("xiaomi-mi-a3").unwrap();
    assert!(mia3.config.contains(&"hw-backend=treble") && mia3.config.contains(&"hw-backend-fallback=1"));
    assert!(mia3.config.contains(&"panel-fallback=720x1560@60") && mia3.env == ["ONEIOS_BRIGHT_MAX=2047"]);
    assert!(
        mia3.config.contains(&"ram-gpu-reserve=1024M")
            && mia3.config.contains(&"ram-tasks=200")
            && mia3.config.contains(&"ram-tasks-awake=100")
            && mia3.config.contains(&"ram-task-cost=2M")
            && mia3.config.contains(&"ram-session-reserve=512M")
    );
    assert!(!mia3.takeover);
    // Then the codename, then the SoC (a phone of the same SoC gets its entry: the S24 on SM8650 the home device's).
    let p = phone(&tmp, "codename", "", "pa1q", "", "", "");
    assert_eq!(detect(&p, &empty), ("galaxy-s25", "matched by ro.product.device=pa1q".to_owned()));
    // The S25+ by its codename alone (a ROM that renames the model), and by its model when the codename is renamed: never
    // the S25 Ultra's SoC entry it had before its row (1440x3120 either way, but its own buttons and fallback).
    let p = phone(&tmp, "codename-s25plus", "", "pa2q", "", "", "");
    assert_eq!(detect(&p, &empty), ("galaxy-s25-plus", "matched by ro.product.device=pa2q".to_owned()));
    let p = phone(&tmp, "s25plus-rom", "SM-S936B", "custom", "sun", "SM8750", "QTI");
    assert_eq!(detect(&p, &empty), ("galaxy-s25-plus", "matched by ro.product.model=SM-S936B".to_owned()));
    let s25p = host_find("galaxy-s25-plus").unwrap();
    assert!(
        s25p.config.contains(&"panel-fallback=1440x3120@120") && !s25p.config.iter().any(|c| c.contains("1080x2340"))
    );
    assert!(s25p.config.iter().any(|c| c.starts_with("boot-args-add=")
        && c.contains("oneios-hid-buttons-builtin=1")
        && c.contains("oneios-button-haptics=1")
        && c.contains("oneios-malloc-reclaim=backboardd,SpringBoard")));
    assert!(
        s25p.config.contains(&"encoder=auto")
            && s25p.config.contains(&"session-mode=takeover")
            && s25p.config.contains(&"thermal-cap-uclamp-max=448")
            && s25p.config.contains(&"thermal-cap-dwell-ms=120000")
            && s25p.config.contains(&"sensors-hz=20")
            && s25p.config.contains(&"ram-session-reserve=2048M")
    );
    assert!(
        s25p.env
            == [
                "ONEIOS_THERMAL_SOC_TRIPS=1",
                "ONEIOS_THERMAL_SOC_SAMPLES=3",
                "ONEIOS_CPU_FAST_FIRST=1",
                "ONEIOS_CPU_PIN_CORE_CTL=1",
            ]
            && s25p.takeover
    );
    let p = phone(&tmp, "s24", "SM-S921B", "e1q", "pineapple", "SM8650", "QTI");
    assert_eq!(detect(&p, &empty), ("galaxy-s24-ultra", "matched by ro.soc.model=SM8650 (the SoC's entry)".to_owned()));
    let p = phone(&tmp, "platform", "", "", "SUN", "", "");
    let (got, why) = detect(&p, &empty);
    assert!(got == "galaxy-s25-ultra" && why.contains("ro.board.platform=SUN"));
    // An unknown phone: none, and what was read is said.
    let p = phone(&tmp, "pixel", "Pixel 11 Pro", "frankel", "zuma", "Tensor G5", "Google");
    assert_eq!(detect(&p, &empty), ("unknown", "unknown phone".to_owned()));
    let f = host_read(&p, &empty).unwrap();
    assert!(f.props && f.model == "Pixel 11 Pro" && f.soc_manufacturer == "Google");
    assert_eq!(
        host_describe(&f),
        "ro.product.model=Pixel 11 Pro ro.product.device=frankel ro.board.platform=zuma ro.soc.model=Tensor G5 \
         ro.soc.manufacturer=Google"
    );
    // The fallbacks: soc0's machine, the device tree's compatible list (a board's own entry does not match).
    let root = tmp.at("soc0-root");
    tmp.put("soc0-root/sys/devices/soc0/machine", "SM8850\n");
    tmp.put("soc0-root/sys/devices/soc0/soc_id", "1234\n");
    let p = tmp.put("none.props", "# nothing\n");
    assert_eq!(detect(&p, &root), ("galaxy-s26-ultra", "matched by soc0.machine=SM8850 (the SoC's entry)".to_owned()));
    let f = host_read(&p, &root).unwrap();
    assert_eq!(f.soc_id, "1234");
    let line = host_describe(&f);
    assert!(line.contains("ro.product.model=(none)") && line.contains(" soc0.machine=SM8850 soc0.soc_id=1234"));
    let root = tmp.at("dt-root");
    tmp.put("dt-root/proc/device-tree/compatible", b"qcom,pineapple-mtp\0qcom,pineapple\0");
    let (got, why) = detect(&p, &root);
    assert!(got == "galaxy-s24-ultra" && why.contains("compatible qcom,pineapple-mtp,qcom,pineapple"), "{why}");
    tmp.put("dt-root/proc/device-tree/compatible", b"qcom,pineapple-mtp\0");
    assert_eq!(detect(&p, &root).0, "unknown");
    // build.prop's form too; a file that cannot be read is an error, not an unknown phone.
    let p = tmp.put("build.prop", "# build\nro.product.model=SM-A566B\nro.soc.model=s5e8855\n");
    assert_eq!(detect(&p, &empty).0, "galaxy-a56");
    let why = host_choose("auto", &tmp.at("missing.props"), &empty).unwrap_err();
    assert!(why.contains("cannot read"));

    // Forced and off: a name wins over what the phone says; none reads nothing; a bad name is refused.
    let p = phone(&tmp, "s24u", "SM-S928B", "e3q", "pineapple", "SM8650", "QTI");
    let (e, f, why) = host_choose("galaxy-a56", &p, &empty).unwrap();
    assert!(e == Some(&t[7]) && why == "host-device=galaxy-a56 (forced)" && f.model == "SM-S928B");
    let (e, f, why) = host_choose("none", &p, &empty).unwrap();
    assert!(e.is_none() && why == "host-device=none: detection off" && !f.props);
    assert!(host_choose("pixel", &p, &empty).unwrap_err().contains("host-device=pixel is not a known phone"));
    assert_eq!(host_choose("", &p, &empty).unwrap().0, Some(&t[0]));

    // The environment's defaults: taken when unset, a variable already set wins (the S26 Ultra's brightness cap & CPU placement).
    for v in ["ONEIOS_BRIGHT_MAX", "ONEIOS_AUDIO_PROBE_PREFILL", "ONEIOS_CPU_FAST_FIRST", "ONEIOS_CPU_PIN_CORE_CTL"] {
        env::remove_var(v);
    }
    let s26 = host_find("galaxy-s26-ultra").unwrap();
    assert_eq!(
        host_env_describe(s26),
        "ONEIOS_BRIGHT_MAX=2300, ONEIOS_AUDIO_PROBE_PREFILL=1, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1"
    );
    host_env_apply(s26);
    assert_eq!(env::var("ONEIOS_BRIGHT_MAX").as_deref(), Ok("2300"));
    assert_eq!(env::var("ONEIOS_AUDIO_PROBE_PREFILL").as_deref(), Ok("1"));
    assert_eq!(env::var("ONEIOS_CPU_FAST_FIRST").as_deref(), Ok("1"));
    assert_eq!(env::var("ONEIOS_CPU_PIN_CORE_CTL").as_deref(), Ok("1"));
    env::remove_var("ONEIOS_AUDIO_PROBE_PREFILL");
    env::remove_var("ONEIOS_CPU_FAST_FIRST");
    env::remove_var("ONEIOS_CPU_PIN_CORE_CTL");
    env::set_var("ONEIOS_BRIGHT_MAX", "1000");
    assert_eq!(
        host_env_describe(s26),
        "ONEIOS_BRIGHT_MAX=2300 not taken (the environment's 1000), ONEIOS_AUDIO_PROBE_PREFILL=1, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1"
    );
    host_env_apply(s26);
    assert_eq!(env::var("ONEIOS_BRIGHT_MAX").as_deref(), Ok("1000"));
    for v in ["ONEIOS_BRIGHT_MAX", "ONEIOS_AUDIO_PROBE_PREFILL", "ONEIOS_CPU_FAST_FIRST", "ONEIOS_CPU_PIN_CORE_CTL"] {
        env::remove_var(v);
    }
    // S24 Ultra sets ONEIOS_CPU_FAST_FIRST=1 and ONEIOS_CPU_PIN_CORE_CTL=1 (and respects explicit =0 env opt-out).
    assert_eq!(host_env_describe(&t[0]), "ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1");
    env::set_var("ONEIOS_CPU_FAST_FIRST", "0");
    assert_eq!(
        host_env_describe(&t[0]),
        "ONEIOS_CPU_FAST_FIRST=1 not taken (the environment's 0), ONEIOS_CPU_PIN_CORE_CTL=1"
    );
    host_env_apply(&t[0]);
    assert!(env::var("ONEIOS_BRIGHT_MAX").is_err());
    assert_eq!(env::var("ONEIOS_CPU_FAST_FIRST").as_deref(), Ok("0"));
    assert_eq!(env::var("ONEIOS_CPU_PIN_CORE_CTL").as_deref(), Ok("1"));
    env::remove_var("ONEIOS_CPU_FAST_FIRST");
    env::remove_var("ONEIOS_CPU_PIN_CORE_CTL");

    // The ctl tools: ONEIOS_HOST_DEVICE, ONEIOS_HOST_PROPS, ONEIOS_HOST_ROOT; the line; the environment set; hw untouched
    // and what the environment gave kept.
    let mut hw = HwSettings::default();
    hw.setting("hw-backend-backlight", "treble").unwrap();
    let p = phone(&tmp, "s26u", "SM-S948B", "", "", "SM8850", "QTI");
    env::set_var("ONEIOS_HOST_PROPS", &p);
    env::set_var("ONEIOS_HOST_ROOT", &empty);
    let (e, line) = host_tool(&mut hw).unwrap();
    assert!(e == Some(s26) && env::var("ONEIOS_BRIGHT_MAX").as_deref() == Ok("2300"));
    assert_eq!(
        line,
        "host: galaxy-s26-ultra, matched by ro.product.model=SM-S948B; read: ro.product.model=SM-S948B \
         ro.product.device=(none) ro.board.platform=(none) ro.soc.model=SM8850 ro.soc.manufacturer=QTI; defaults: \
         ONEIOS_BRIGHT_MAX=2300, ONEIOS_AUDIO_PROBE_PREFILL=1, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1"
    );
    assert!(hw.one[Bridge::Backlight as usize] == Backend::Treble && hw.all == Backend::Unset);
    for v in ["ONEIOS_BRIGHT_MAX", "ONEIOS_AUDIO_PROBE_PREFILL", "ONEIOS_CPU_FAST_FIRST", "ONEIOS_CPU_PIN_CORE_CTL"] {
        env::remove_var(v);
    }
    env::set_var("ONEIOS_HOST_PROPS", phone(&tmp, "s24u", "SM-S928B", "e3q", "pineapple", "SM8650", "QTI"));
    let (e, line) = host_tool(&mut hw).unwrap();
    assert!(e == Some(&t[0]) && line.contains("host: galaxy-s24-ultra, matched by ro.product.model=SM-S928B;"));
    assert!(
        line.contains("; defaults: ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1")
            && env::var("ONEIOS_BRIGHT_MAX").is_err()
    );
    for v in ["ONEIOS_CPU_FAST_FIRST", "ONEIOS_CPU_PIN_CORE_CTL"] {
        env::remove_var(v);
    }
    env::set_var("ONEIOS_HOST_PROPS", phone(&tmp, "pixel", "Pixel 11 Pro", "frankel", "zuma", "Tensor G5", "Google"));
    let (e, line) = host_tool(&mut hw).unwrap();
    assert!(
        e.is_none()
            && line.contains("host: unknown phone (ro.product.model=Pixel 11 Pro ")
            && line.contains("): today's defaults, hw-backend-haptics=treble, hw-backend-fallback=1")
            && hw.one[Bridge::Haptics as usize] == Backend::Treble
            && hw.fallback == Some(true)
            && hw.one[Bridge::Backlight as usize] == Backend::Treble
    );
    let mut hw_sam = HwSettings::default();
    hw_sam.setting("hw-backend", "samsung").unwrap();
    let (e, line) = host_tool(&mut hw_sam).unwrap();
    assert!(
        e.is_none()
            && line.ends_with("): today's defaults")
            && hw_sam.one[Bridge::Haptics as usize] == Backend::Unset
            && hw_sam.fallback.is_none()
    );
    let s26_base = host_find("galaxy-s26").unwrap();
    for want in [
        "panel-fallback=1080x2340@120",
        "width=1179",
        "height=2556",
        "scale=3",
        "hz=120",
        "artwork-subtype=2556",
        "corner-radius=39",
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
        "thermal-cap-uclamp-max=320",
        "thermal-cap-dwell-ms=60000",
    ] {
        assert!(s26_base.config.contains(&want), "galaxy-s26 missing {want}");
    }
    assert!(!s26_base.config.contains(&"clocks-top=oneui"));
    env::set_var("ONEIOS_HOST_DEVICE", "none");
    assert_eq!(
        host_tool(&mut hw).unwrap(),
        (None, "host: detection off (ONEIOS_HOST_DEVICE=none): today's defaults".to_owned())
    );
    env::set_var("ONEIOS_HOST_DEVICE", "galaxy-s26-ultra");
    let (e, line) = host_tool(&mut hw).unwrap();
    assert!(e == Some(s26) && line.contains("host-device=galaxy-s26-ultra (forced)"));
    assert_eq!(env::var("ONEIOS_BRIGHT_MAX").as_deref(), Ok("2300"));
    env::set_var("ONEIOS_HOST_DEVICE", "toaster");
    let line = host_tool(&mut hw).unwrap_err();
    assert!(line.contains("toaster is not a known phone") && line.contains("galaxy-a56"));
    for v in [
        "ONEIOS_HOST_DEVICE",
        "ONEIOS_HOST_PROPS",
        "ONEIOS_HOST_ROOT",
        "ONEIOS_BRIGHT_MAX",
        "ONEIOS_AUDIO_PROBE_PREFILL",
        "ONEIOS_CPU_FAST_FIRST",
        "ONEIOS_CPU_PIN_CORE_CTL",
    ] {
        env::remove_var(v);
    }
}

#[test]
fn settings_choice_and_lines() {
    // Nothing set: every bridge samsung, "the default", no fallback.
    let mut s = HwSettings::default();
    for b in Bridge::ALL {
        assert_eq!(s.choose(b, Backend::Unset), (Backend::Samsung, "the default".to_owned()));
    }
    assert!(!s.fallback_allowed());

    // The keys: hw-backend, hw-backend-<bridge>, hw-backend-fallback; other keys are not ours; bad values refused.
    use HwSettingError::{BadValue, NotOurs};
    assert!(s.setting("hw-backend", "treble").is_ok() && s.all == Backend::Treble);
    assert!(s.setting("hw-backend-touch", "samsung").is_ok() && s.one[Bridge::Touch as usize] == Backend::Samsung);
    assert!(
        s.setting("hw-backend-backlight", "treble").is_ok() && s.one[Bridge::Backlight as usize] == Backend::Treble
    );
    assert!(s.setting("hw-backend-fallback", "1").is_ok() && s.fallback == Some(true) && s.fallback_allowed());
    assert!(s.setting("hw-backend-fallback", "no").is_ok() && s.fallback == Some(false) && !s.fallback_allowed());
    assert!(s.setting("hw-backend", "pixel") == Err(BadValue) && s.all == Backend::Treble);
    assert!(s.setting("hw-backend-fallback", "maybe") == Err(BadValue) && s.fallback == Some(false));
    assert_eq!(s.setting("hw-backend-toaster", "treble"), Err(BadValue));
    assert!(s.setting("hw-backend-battery", "") == Err(BadValue) && s.one[Bridge::Battery as usize] == Backend::Unset);
    assert!(s.setting("haptics", "sim") == Err(NotOurs) && s.setting("hw-backendx", "treble") == Err(NotOurs));
    let names = [
        "backlight",
        "battery",
        "thermal",
        "haptics",
        "touch",
        "keys",
        "audio",
        "camera",
        "wifi",
        "bluetooth",
        "display",
        "encoder",
    ];
    for (i, name) in names.iter().enumerate() {
        let mut t = HwSettings::default();
        assert_eq!(Bridge::ALL[i].name(), *name);
        assert!(t.setting(&format!("hw-backend-{name}"), "treble").is_ok() && t.one[i] == Backend::Treble);
    }

    // The choice: per bridge over hw-backend over the default; a forced one (a test, a ctl tool) over all.
    assert_eq!(s.choose(Bridge::Touch, Backend::Unset), (Backend::Samsung, "hw-backend-touch=samsung".to_owned()));
    assert_eq!(
        s.choose(Bridge::Backlight, Backend::Unset),
        (Backend::Treble, "hw-backend-backlight=treble".to_owned())
    );
    assert_eq!(s.choose(Bridge::Thermal, Backend::Unset), (Backend::Treble, "hw-backend=treble".to_owned()));
    assert_eq!(s.choose(Bridge::Thermal, Backend::Samsung), (Backend::Samsung, "the caller's choice".to_owned()));

    // The command line over the image set's xnuhost.conf: what the first leaves unset comes from the second.
    let mut s = HwSettings::default();
    let mut under = HwSettings::default();
    s.setting("hw-backend-battery", "samsung").unwrap();
    under.setting("hw-backend", "treble").unwrap();
    under.setting("hw-backend-battery", "treble").unwrap();
    under.setting("hw-backend-haptics", "treble").unwrap();
    under.setting("hw-backend-fallback", "1").unwrap();
    s.merge(&under);
    assert!(s.all == Backend::Treble && s.one[Bridge::Battery as usize] == Backend::Samsung);
    assert!(s.one[Bridge::Haptics as usize] == Backend::Treble && s.fallback == Some(true));
    s.setting("hw-backend-fallback", "0").unwrap();
    s.merge(&HwSettings::default());
    assert_eq!(s.fallback, Some(false));

    // The environment (the ctl tools).
    {
        let _env = env_lock();
        let mut s = HwSettings::default();
        env::set_var("ONEIOS_HW_BACKEND", "treble");
        env::set_var("ONEIOS_HW_BACKEND_KEYS", "samsung");
        env::set_var("ONEIOS_HW_FALLBACK", "1");
        assert!(s.env().is_ok() && s.all == Backend::Treble);
        assert!(s.one[Bridge::Keys as usize] == Backend::Samsung && s.fallback == Some(true));
        env::set_var("ONEIOS_HW_BACKEND_BATTERY", "lg");
        assert_eq!(s.env(), Err("ONEIOS_HW_BACKEND_BATTERY".to_owned()));
        for v in ["ONEIOS_HW_BACKEND", "ONEIOS_HW_BACKEND_KEYS", "ONEIOS_HW_FALLBACK", "ONEIOS_HW_BACKEND_BATTERY"] {
            env::remove_var(v);
        }
    }

    // The process's settings and the log lines. Not configured: samsung, the default.
    let settings = super::settings_lock();
    let log = Capture::start();
    let last = || log.lines().pop().unwrap();
    assert_eq!(select(Bridge::Battery, Backend::Unset), Backend::Samsung);
    assert_eq!(last(), (Level::Info, "hw: battery: backend samsung (the default)".to_owned()));
    let mut s = HwSettings::default();
    s.setting("hw-backend", "treble").unwrap();
    settings.configure(&s);
    assert_eq!(select(Bridge::Thermal, Backend::Unset), Backend::Treble);
    assert_eq!(last().1, "hw: thermal: backend treble (hw-backend=treble)");
    assert!(!missing(Bridge::Thermal, "android.hardware.thermal.IThermal/default is not registered"));
    assert_eq!(
        last(),
        (
            Level::Error,
            "hw: thermal: treble: missing: android.hardware.thermal.IThermal/default is not registered; the bridge stays \
             off (hw-backend-fallback=0)"
                .to_owned()
        )
    );
    s.setting("hw-backend-fallback", "1").unwrap();
    settings.configure(&s);
    assert!(missing(Bridge::Haptics, "x"));
    assert_eq!(
        last(),
        (Level::Info, "hw: haptics: treble: missing: x; falling back to samsung (hw-backend-fallback=1)".to_owned())
    );
    settings.configure(&HwSettings::default());
    assert!(select(Bridge::Haptics, Backend::Unset) == Backend::Samsung && !hw_current().fallback_allowed());
}
