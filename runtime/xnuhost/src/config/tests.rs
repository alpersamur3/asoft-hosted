// SPDX-License-Identifier: MIT
// tests/test_xnuhost.c's test_config, test_host_device and test_session_mode: the settings, the image set's xnuhost.conf
// under the command line, ram=auto and what fits, the display's mode, the boot arguments' helpers, the host phone's layer,
// session-mode= and --host-info.

use super::*;
use std::path::PathBuf;

const M: u64 = 1 << 20;
const G: u64 = 1 << 30;
const PHONE: u64 = 11_746_000 << 10; // a 12 GB phone's MemTotal (about 11.2 GiB)

/// A fresh folder of its own for one test.
fn testdir(name: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("xnuhost-config-{}-{name}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).expect("test folder");
    dir
}

fn write(path: impl AsRef<Path>, text: &str) {
    fs::write(path, text).expect("test file");
}

/// An image set with a kernel, two volumes and a Data seed (one byte each).
fn image_set(dir: &Path, name: &str) -> String {
    let image = dir.join(name);
    fs::create_dir_all(&image).unwrap();
    for f in ["kernel.kc", "os.img", "systemos.img", "data.seed"] {
        write(image.join(f), "x");
    }
    image.to_str().unwrap().to_owned()
}

fn argv(args: &[&str]) -> Vec<String> {
    std::iter::once("xnuhost").chain(args.iter().copied()).map(str::to_owned).collect()
}

/// xh_config_args with no environment.
fn args(c: &mut Config, a: &[&str]) -> Result<(), ConfigError> {
    c.args_with_env(&argv(a), |_| None)
}

/// The command line, finished, with the lock's answer `can_lock`.
fn run_lock(a: &[&str], can_lock: bool) -> Result<Config, ConfigError> {
    let mut c = Config::new();
    args(&mut c, a)?;
    c.finish_with(&|| can_lock)?;
    Ok(c)
}

/// As on the PC: no CAP_IPC_LOCK, RLIMIT_MEMLOCK 8 MiB.
fn run(a: &[&str]) -> Result<Config, ConfigError> {
    run_lock(a, false)
}

#[test]
fn settings_and_sizes() {
    // Explicit, disabled-by-default touchscreen exclusivity is not confused with the existing input= boolean. Live
    // EVIOCGRAB requires the phone.
    let mut c = Config::new();
    assert!(!c.touch_exclusive && c.input);
    assert!(c.set("touch-exclusive", "1").is_ok() && c.touch_exclusive);
    assert!(c.set("touch-exclusive", "wrong").is_err());
    assert!(c.set("touch-exclusive", "0").is_ok() && !c.touch_exclusive);
    assert_eq!(parse_size("4G"), Some(4 << 30));
    assert_eq!(parse_size("512m"), Some(512 << 20));
    assert_eq!(parse_size("0x1000"), Some(4096));
    assert_eq!(parse_size("12q"), None);
    assert_eq!(parse_size("010"), Some(8)); // strtoull's base 0: octal
    assert_eq!(parse_size(""), None);
    let mut c = Config::new();
    assert!(
        c.set("ram-giveback", "2").is_err() && c.set("ram-lock", "x").is_err() && c.set("ram-prefault", "").is_err()
    );
    assert!(c.set("ram-session-reserve", "lots").is_err() && c.set("ram-unlock-below", "2T").is_err());
    // A headroom is 0 or at least 1 MiB: Boot 15's (2026-12-06) bare `ram-session-reserve=2048` was 2 KiB, the lock's
    // minimum made it 512 MiB, and the guest got 6656 MiB until the host swapped and killed xnuhost. Refused now.
    for key in ["ram-host-floor", "ram-session-reserve", "ram-gpu-reserve", "ram-unlock-below"] {
        assert!(c.set(key, "2048").is_err() && c.set(key, "1023K").is_err(), "{key}");
        assert!(c.set(key, "0").is_ok() && c.set(key, "1M").is_ok() && c.set(key, "1048576").is_ok(), "{key}");
    }
    assert!(c.set("ram-session-reserve", "2048M").is_ok() && c.ram_session_reserve == 2048 << 20);
    assert!(c.set("ram-fit", "x").is_err() && c.set("ram-pagetable-percent", "51").is_err());
    assert!(c.set("ram-ondemand", "2").is_err() && c.set("ram-ondemand", "1").is_ok());
    assert!(
        c.set("ram-hold-percent", "51").is_err()
            && c.set("ram-tasks", "4097").is_err()
            && c.set("ram-task-cost", "2T").is_err()
    );
    assert!(
        c.set("ram-tasks", "350").is_ok()
            && c.ram_tasks == 350
            && c.set("ram-task-cost", "3M").is_ok()
            && c.ram_task_cost == 3 << 20
    );
    assert!(c.set("ram-gpu-reserve", "?").is_err());
    assert!(
        c.set("task-trim", "x").is_err()
            && c.set("task-trim-idle", "0").is_err()
            && c.set("ram-tasks-awake", "4097").is_err()
            && c.set("ram-task-idle-cost", "2T").is_err()
    );
    assert!(
        c.set("task-trim-idle", "1").is_ok()
            && c.task_trim_idle == 1
            && c.set("task-trim", "0").is_ok()
            && !c.task_trim
    );
    assert!(c.set("ram-percent", "5").is_err() && c.set("ram-percent", "101").is_err() && c.set("ram", "0").is_err());
    assert!(
        c.set("ram", "lots").is_err() && c.set("ram-host-floor", "x").is_err() && c.set("host-mem-log", "-1").is_err()
    );
    assert!(c.set("ram-huge", "0").is_ok() && !c.ram_huge && c.set("ram-huge", "x").is_err());
    assert!(c.set("haptics", "off").is_ok() && c.haptics == Haptics::Off && c.set("haptics", "evdev").is_err());
    assert!(c.set("encoder", "sim").is_ok() && c.encoder == Encoder::Sim);
    assert!(c.set("encoder", "off").is_ok() && c.encoder == Encoder::Off && c.set("encoder", "mediacodec").is_err());
    assert!(c.set("touch-sleep", "0").is_ok() && !c.touch_sleep && c.set("touch-sleep", "maybe").is_err());
    assert!(c.set("haptics-native-impacts", "maybe").is_err());
    assert!(c.set("cpu-pin", "2").is_ok() && c.cpu_pin == CpuPin::Always);
    assert!(c.set("cpu-pin", "0").is_ok() && c.cpu_pin == CpuPin::Off && c.set("cpu-pin", "3").is_err());
    assert!(
        c.set("clusters", "EEPPPPPP").is_ok()
            && c.set("clusters", "EEPPPPPPP").is_err()
            && c.set("clusters", "EX").is_err()
    );
    // sensors=: auto by default (2026-11-25); off, ssc; the rate 5..200; the light by index 0..7 or auto
    let mut s = Config::new();
    assert!(s.sensors == Sensors::Auto && s.sensors_hz == 50 && s.sensors_light.is_none());
    assert!(s.set("sensors", "auto").is_ok() && s.sensors == Sensors::Auto && s.set("sensors", "hal").is_err());
    assert!(s.set("sensors", "ssc").is_ok() && s.sensors == Sensors::Ssc);
    assert!(s.set("sensors-hz", "100").is_ok() && s.sensors_hz == 100 && s.set("sensors-hz", "4").is_err());
    assert!(s.set("sensors-hz", "201").is_err() && s.sensors_hz == 100);
    assert!(s.set("sensors-light", "1").is_ok() && s.sensors_light == Some(1) && s.set("sensors-light", "8").is_err());
    assert!(s.set("sensors-light", "auto").is_ok() && s.sensors_light.is_none());
    let mut c = Config::new();
    assert!(c.set("pen-mirror", "maybe").is_err() && !c.given("pen-mirror")); // a bad value refused
    assert!(c.set("encoder", "mediacodec").is_err() && !c.given("encoder") && c.encoder == Encoder::Off);
    // display-format: the two names, nothing else
    let mut f = Config::new();
    assert!(f.set("display-format", "rgba16f").is_ok() && f.display_format == DisplayFormat::Rgba16f);
    assert_eq!(f.display_format.pixels(), 2);
    assert!(f.set("display-format", "bgrx").is_ok() && f.display_format == DisplayFormat::Bgrx8);
    assert!(f.set("display-format", "rgb565").is_err());
    // ram-view=
    let mut vc = Config::new();
    assert!(vc.ram_view == 0 && vc.set("ram-view", "12G").is_ok() && vc.ram_view == 12 << 30 && vc.given("ram-view"));
    assert!(vc.set("ram-view", "off").is_ok() && vc.ram_view == 0);
    assert!(vc.set("ram-view", "auto").is_ok() && vc.ram_view == 12 << 30);
    assert!(vc.set("ram-view", "lots").is_err());
    // disks
    let mut d = Config::new();
    assert!(
        d.set("disk", "a.img").is_ok() && d.set("disk", "a.img,seed").is_err() && d.set("disk-rw", ",seed").is_err()
    );
    assert!(d.set("data-store", "data.img,seed.img").is_ok());
    assert_eq!(
        d.disks[1],
        DiskConfig { path: "data.img".into(), writable: true, data_store: true, seed: "seed.img".into() }
    );
    for _ in 0..4 {
        assert!(d.set("disk-rw", "x").is_ok());
    }
    assert!(d.set("disk", "one-too-many").is_err());
    // unknown keys
    assert!(Config::new().set("no-such-key", "1").is_err());
}

#[test]
fn command_line_and_image_set() {
    let dir = testdir("cmdline");
    let dirs = dir.to_str().unwrap();
    let image = image_set(&dir, "image");
    let path = format!("{image}/xnuhost.conf");
    // the OneOS fork's command line (oneos/interface.md, section 4)
    let fork = [
        "--session-abi",
        "1",
        "--mode",
        "takeover",
        "--runtime",
        "/data/runtime",
        "--image",
        &image,
        "--data",
        dirs,
        "--session",
        dirs,
    ];
    let c = run(&fork).unwrap();
    assert!(c.kernel.ends_with("/image/kernel.kc") && c.disks.len() == 4);
    assert!(c.disks[3].path.contains("data.seed") && !c.disks[3].writable && !c.disks[0].writable);
    assert!(c.disks[1].path.contains("systemos.img"));
    assert!(c.disks[2].data_store && c.disks[2].writable && c.disks[2].path.ends_with("/data.img"));
    assert!(c.disks[2].seed.contains("data.seed"));
    assert!(c.ncpu >= 1 && c.ncpu as usize <= MAX_CPUS && c.display == DisplayBackend::Shm && c.input && c.tasks);
    assert!(c.bridges && c.bluetooth == Bluetooth::Auto && c.wifi == Wifi::Auto); // on in a session
    assert!(c.touch_sleep);
    // The exclusive physical touchscreen may only be grabbed in a non-takeover bench using the SHM display and no
    // hardware bridges. All other modes fail.
    let c = run(&[
        "--image",
        &image,
        "--mode",
        "bench",
        "--display",
        "shm",
        "--set",
        "bridges=0",
        "--set",
        "touch-exclusive=1",
    ])
    .unwrap();
    assert!(c.touch_exclusive && c.input && !c.bridges && c.display == DisplayBackend::Shm);
    assert!(run(&["--image", &image, "--set", "touch-exclusive=1"]).is_err());
    let no_input =
        ["--image", &image, "--mode", "bench", "--set", "bridges=0", "--set", "touch-exclusive=1", "--no-input"];
    assert!(run(&no_input).is_err());
    let bad_display =
        ["--image", &image, "--mode", "bench", "--display", "none", "--set", "bridges=0", "--set", "touch-exclusive=1"];
    assert!(run(&bad_display).is_err());
    let bridges =
        ["--image", &image, "--mode", "bench", "--display", "shm", "--set", "bridges=1", "--set", "touch-exclusive=1"];
    assert!(run(&bridges).is_err());
    // the image set's own settings, and what the command line overrides
    write(&path, "# settings of this image\nboot-args=-v debug=0x8\n");
    let c = run(&["--image", &image, "--cpus", "6", "--ram", "6G", "--set", "display=none", "--no-input"]).unwrap();
    assert!(c.boot_args == "-v debug=0x8" && c.ncpu == 6 && c.ram_bytes == 6 << 30);
    assert!(c.display == DisplayBackend::None && !c.input && c.disks.len() == 3);
    // Bluetooth, haptics, the encoder, Wi-Fi from the command line
    let bench_hidl = ["--image", &image, "--mode", "bench", "--bluetooth", "hidl"];
    let c = run(&bench_hidl).unwrap();
    assert!(!c.bridges && c.bluetooth == Bluetooth::Hidl);
    assert_eq!(run(&["--image", &image, "--set", "bluetooth=virtual"]).unwrap().bluetooth, Bluetooth::Virtual);
    let c = run(&["--image", &image, "--mode", "bench", "--set", "bluetooth=sim"]).unwrap(); // the PC's stand-in
    assert!(!c.bridges && c.bluetooth == Bluetooth::Sim);
    assert_eq!(Config::new().haptics, Haptics::Auto);
    let c = run(&["--image", &image, "--mode", "bench", "--set", "haptics=sim"]).unwrap(); // the PC's stand-in actuator
    assert!(!c.bridges && c.haptics == Haptics::Sim);
    // encoder: off by default; auto (the phone's MediaCodec in a session, the stand-in with the bridges off); sim (the
    // stand-in always); anything else refused.
    assert_eq!(Config::new().encoder, Encoder::Off);
    let c = run(&["--image", &image, "--mode", "bench", "--set", "encoder=auto"]).unwrap(); // a PC boot
    assert!(!c.bridges && c.encoder == Encoder::Auto);
    assert_eq!(run(&["--image", &image, "--set", "wifi=off"]).unwrap().wifi, Wifi::Off);
    assert_eq!(run(&["--image", &image, "--set", "wifi=sim"]).unwrap().wifi, Wifi::Sim);
    assert_eq!(run(&["--image", &image, "--set", "wifi=cell"]).unwrap().wifi, Wifi::Cell);
    // mobile data for wifi=auto and the IRadio client: unset (the environment decides) until xnuhost.conf says
    assert_eq!(Config::new().wifi_cell_if_no_wifi, None);
    let c = run(&["--image", &image, "--set", "wifi-cell-if-no-wifi=1", "--set", "cell-iradio=0"]).unwrap();
    assert_eq!((c.wifi_cell_if_no_wifi, c.cell_iradio), (Some(true), Some(false)));
    assert!(args(&mut Config::new(), &["--image", &image, "--set", "wifi-cell-if-no-wifi=maybe"]).is_err());
    // refused
    assert!(args(&mut Config::new(), &["--image", &image, "--set", "wifi=nat"]).is_err());
    assert!(args(&mut Config::new(), &["--image", &image, "--bluetooth", "usb"]).is_err());
    let e = run(&["--image", &image, "--session-abi", "2"]).unwrap_err();
    assert_eq!(e.lines, ["session ABI 2 is not supported (this build: 1)"]);
    assert!(args(&mut Config::new(), &["--image", &image, "--cpus", "9"]).is_err());
    assert!(args(&mut Config::new(), &["--image", &image, "--scale", "4"]).is_err());
    assert!(args(&mut Config::new(), &["--image", &image, "--hz", "500"]).is_err());
    assert!(args(&mut Config::new(), &["--image", &image, "--text-fixup", "file,10,aa"]).is_err());
    let e = run(&["--image", dirs]).unwrap_err(); // no kernel there
    assert_eq!(e.lines, [format!("no kernel.kc in {dirs} (and no --kernel)")]);
    // what the command line says when it is wrong, as C said it
    let e = args(&mut Config::new(), &["--image"]).unwrap_err();
    assert!(e.usage && e.lines == ["unknown or incomplete argument --image"]);
    let e = args(&mut Config::new(), &["--set", "novalue"]).unwrap_err();
    assert_eq!(e.lines, ["--set takes KEY=VALUE"]);
    let e = args(&mut Config::new(), &["--cpus", "x"]).unwrap_err();
    assert_eq!(e.lines, ["bad value for --cpus"]);
    let e = args(&mut Config::new(), &["--set", "cpus=x"]).unwrap_err();
    assert_eq!(e.lines, ["bad setting cpus"]);
    let e = args(&mut Config::new(), &["-h"]).unwrap_err();
    assert!(e.usage && e.lines.is_empty());
    let e = run(&["--image", &image, "--mode", "shell"]).unwrap_err();
    assert_eq!(e.lines, ["mode shell is not supported"]);
    let e = run(&["--image", &image, "--display", "vnc"]).unwrap_err();
    assert_eq!(e.lines, ["display vnc is not supported"]);
    let e = run(&[]).unwrap_err();
    assert_eq!(e.lines, ["--image DIR is required"]);
    // a bad line of a --config file: both lines, as C printed them
    let bad = format!("{dirs}/bad.conf");
    write(&bad, "cpus=6\nwidth=1\n\n# c\ncpus=99\n");
    let e = args(&mut Config::new(), &["--config", &bad]).unwrap_err();
    assert_eq!(e.lines, [format!("{bad}:5: bad setting cpus"), format!("cannot use {bad}")]);
    let mut c = Config::new();
    write(&bad, "  cpus=3  \n");
    assert!(args(&mut c, &["--config", &bad]).is_ok() && c.ncpu == 3);
    // the environment (ONEIOS_*) first, then argv
    let mut c = Config::new();
    let env = |name: &str| match name {
        "ONEIOS_MODE" => Some("bench".to_owned()),
        "ONEIOS_IMAGE" => Some(image.clone()),
        "ONEIOS_DATA" => Some(String::new()), // empty: not used
        _ => None,
    };
    assert!(c.args_with_env(&argv(&["--mode", "takeover"]), env).is_ok());
    assert!(c.mode == Mode::Takeover && c.image == image && c.data.is_empty());
    let e = Config::new().args_with_env(&argv(&[]), |n| (n == "ONEIOS_SESSION_ABI").then(|| "1".repeat(600))).err();
    assert!(e.is_none()); // session-abi takes any text (atoi), refused at the finish
    let e = Config::new().args_with_env(&argv(&[]), |n| (n == "ONEIOS_IMAGE").then(|| "x".repeat(600))).unwrap_err();
    assert_eq!(e.lines, ["bad ONEIOS_IMAGE"]);
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn image_set_settings() {
    let dir = testdir("imageset");
    let image = image_set(&dir, "image");
    let path = format!("{image}/xnuhost.conf");
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemFree:          401234 kB\nMemAvailable:    7340032 kB\nBuffers:            1234 kB\n");
    let set_meminfo = format!("ram-meminfo={}", meminfo.display());
    let img1 = ["--image", image.as_str(), "--mode", "takeover"];
    // The image set's bridges=, wifi=, bluetooth=, haptics= apply when the command line has none (they were read, then
    // ignored)
    write(&path, &format!("boot-args=-v debug=0x8\nbridges=0\nwifi=sim\nbluetooth=sim\nhaptics=sim\n{set_meminfo}\n"));
    let c = run(&img1).unwrap();
    assert!(!c.bridges && c.wifi == Wifi::Sim && c.bluetooth == Bluetooth::Sim && c.haptics == Haptics::Sim);
    let c = run(&[&img1[..], &["--set", "bridges=1", "--set", "wifi=auto", "--set", "haptics=off"]].concat()).unwrap();
    assert!(c.bridges && c.wifi == Wifi::Auto && c.bluetooth == Bluetooth::Sim && c.haptics == Haptics::Off); // the command line wins, auto too
                                                                                                              // The image set's pen=, pen-rotate=, pen-mirror= apply too (until 2026-11-22 they were read, then dropped: the
                                                                                                              // phone's pen=auto never turned the pen on); the command line wins.
    write(&path, &format!("boot-args=-v debug=0x8\npen=auto\npen-rotate=90\npen-mirror=1\n{set_meminfo}\n"));
    let c = run(&img1).unwrap();
    assert!(c.pen == Pen::Auto && c.pen_rotate == PenRotate::R90 && c.pen_rotate.degrees() == Some(90) && c.pen_mirror);
    let c =
        run(&[&img1[..], &["--set", "pen=off", "--set", "pen-rotate=auto", "--set", "pen-mirror=0"]].concat()).unwrap();
    assert!(c.pen == Pen::Off && c.pen_rotate == PenRotate::Auto && !c.pen_mirror);
    // The image set's sensors=, sensors-hz=, sensors-light= apply; the command line wins.
    write(&path, &format!("boot-args=-v debug=0x8\nsensors=auto\nsensors-hz=25\nsensors-light=1\n{set_meminfo}\n"));
    let c = run(&img1).unwrap();
    assert!(c.sensors == Sensors::Auto && c.sensors_hz == 25 && c.sensors_light == Some(1));
    let c = run(&[&img1[..], &["--set", "sensors=off", "--set", "sensors-hz=50"]].concat()).unwrap();
    assert!(c.sensors == Sensors::Off && c.sensors_hz == 50 && c.sensors_light == Some(1));
    // The image set's encoder= applies (until 2026-11-22 it was read, then dropped: encoder=auto in the phone's
    // xnuhost.conf never gave the guest its encoder); the command line wins.
    write(&path, &format!("boot-args=-v debug=0x8\nencoder=auto\n{set_meminfo}\n"));
    assert_eq!(run(&img1).unwrap().encoder, Encoder::Auto);
    assert_eq!(run(&[&img1[..], &["--set", "encoder=off"]].concat()).unwrap().encoder, Encoder::Off);
    // the image set's camera-model= applies (the phone's overlay/userland/xnuhost.conf); the command line wins
    write(&path, &format!("boot-args=-v debug=0x8\ncamera-model=V54AP\n{set_meminfo}\n"));
    assert_eq!(run(&img1).unwrap().camera_model, "V54AP");
    assert_eq!(run(&[&img1[..], &["--set", "camera-model=OneiOSAP"]].concat()).unwrap().camera_model, "OneiOSAP");
    write(&path, &format!("boot-args=-v debug=0x8\ncamera-vm=show\n{set_meminfo}\n"));
    assert_eq!(run(&img1).unwrap().camera_vm, CameraVm::Show);
    assert_eq!(run(&[&img1[..], &["--set", "camera-vm=hide"]].concat()).unwrap().camera_vm, CameraVm::Hide);
    // hw-backend: samsung by default for every bridge; xnuhost.conf, --set and --hw-backend*; the command line wins per
    // setting over the image set's file; a bad value or an unknown bridge refused.
    let c = Config::new();
    for b in Bridge::ALL {
        assert_eq!(c.hw.choose(b, Backend::Unset).0, Backend::Samsung);
    }
    assert!(!c.hw.fallback_allowed());
    write(&path, "boot-args=-v debug=0x8\nhw-backend=treble\nhw-backend-keys=samsung\nhw-backend-fallback=1\n");
    let c = run(&["--image", &image, "--hw-backend-battery", "samsung", "--set", "hw-backend-fallback=0"]).unwrap();
    assert_eq!(c.hw.choose(Bridge::Backlight, Backend::Unset).0, Backend::Treble);
    assert_eq!(c.hw.choose(Bridge::Keys, Backend::Unset).0, Backend::Samsung);
    assert!(c.hw.choose(Bridge::Battery, Backend::Unset).0 == Backend::Samsung && !c.hw.fallback_allowed());
    let c = run(&["--image", &image, "--hw-backend", "samsung"]).unwrap();
    assert_eq!(c.hw.choose(Bridge::Thermal, Backend::Unset).0, Backend::Samsung);
    assert!(c.hw.choose(Bridge::Keys, Backend::Unset).0 == Backend::Samsung && c.hw.fallback_allowed());
    assert!(args(&mut Config::new(), &["--image", &image, "--hw-backend", "pixel"]).is_err());
    assert!(args(&mut Config::new(), &["--image", &image, "--set", "hw-backend-toaster=treble"]).is_err());
    // the panel's fallback from the image set's xnuhost.conf; the command line's wins
    write(&path, "# settings of this image\nboot-args=-v debug=0x8\npanel-fallback=1080x2340@120\n");
    let c = run(&["--image", &image]).unwrap();
    assert_eq!(c.panel_fallback, Some(PanelMode { width: 1080, height: 2340, hz: 120 }));
    let c = run(&["--image", &image, "--set", "panel-fallback=1260x2800@60"]).unwrap();
    assert_eq!(c.panel_fallback, Some(PanelMode { width: 1260, height: 2800, hz: 60 }));
    // boot-args-add (YumikoHayamato/OneiOS 440abb2): added to the boot arguments, whichever gave them, each unless they
    // name it; the command line's wins over the image set's.
    write(&path, "# settings of this image\nboot-args=-v debug=0x8\nboot-args-add=oneios-disable-jobs=a,b -x\n");
    assert_eq!(run(&["--image", &image]).unwrap().boot_args, "-v debug=0x8 oneios-disable-jobs=a,b -x");
    let c = run(&["--image", &image, "--set", "boot-args-add=oneios-disable-jobs=c"]).unwrap();
    assert_eq!(c.boot_args, "-v debug=0x8 oneios-disable-jobs=c");
    let c = run(&["--image", &image, "--set", "boot-args=-x oneios-disable-jobs=z"]).unwrap();
    assert_eq!(c.boot_args, "-x oneios-disable-jobs=z"); // both named already
    write(&path, "boot-args-add=oneios-disable-jobs=a,b\n");
    let c = run(&["--image", &image]).unwrap();
    assert!(c.boot_args.contains("vgpu-3d=1 ") && c.boot_args.ends_with(" oneios-disable-jobs=a,b")); // after the default
    assert!(c.boot_args.starts_with(DEFAULT_BOOT_ARGS));
    let long = format!("boot-args=-{}", "a".repeat(4071));
    let e = run(&["--image", &image, "--set", &long]).unwrap_err(); // 4072 + 24 do not fit
    assert_eq!(e.lines, ["boot-args-add does not fit beside the guest boot args (4095 bytes at most)"]);
    // display=, display-present=, touch-exclusive= in image/xnuhost.conf and overlay/userland/xnuhost.conf apply when
    // the command line has none (until 2026-11-27 display= and display-present= were dropped and touch-exclusive=0 was
    // overwritten in takeover).
    let overlay = format!("{image}/overlay/userland");
    fs::create_dir_all(&overlay).unwrap();
    let overlay_conf = format!("{overlay}/xnuhost.conf");
    write(&path, &format!("boot-args=-v debug=0x8\n{set_meminfo}\n"));
    write(&overlay_conf, "display=drm\ndisplay-present=window\n");
    let c = run(&img1).unwrap();
    assert_eq!(c.display, DisplayBackend::Drm);
    assert!(!c.display_present_ahb);
    let c = run(&[&img1[..], &["--display", "shm", "--set", "display-present=ahb"]].concat()).unwrap();
    assert_eq!(c.display, DisplayBackend::Shm);
    assert!(c.display_present_ahb);
    write(&overlay_conf, "display=drm\ndisplay-format=rgba16f\n");
    assert_eq!(run(&img1).unwrap_err().lines, ["display-format=rgba16f needs --display shm"]);
    write(&overlay_conf, "display=vnc\n");
    assert_eq!(run(&img1).unwrap_err().lines, ["display vnc is not supported"]);
    assert_eq!(run(&[&img1[..], &["--display", "none"]].concat()).unwrap().display, DisplayBackend::None);
    write(&overlay_conf, "session-mode=takeover\ntouch-exclusive=0\nhost-device=galaxy-s24-ultra\n");
    let c = run(&img1).unwrap();
    assert_eq!(c.session_mode, SessionMode::Takeover);
    assert!(!c.touch_exclusive);
    let c = run(&[&img1[..], &["--set", "touch-exclusive=1"]].concat()).unwrap();
    assert!(c.touch_exclusive);
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn native_impacts() {
    // haptics-native-impacts (docs/hardware.md 5): unset by default (the environment decides, no boot argument added);
    // =1 in the image set's xnuhost.conf, the OneOS fork's command line (which passes no environment) turns on both
    // halves: the HAL's presets and oneios_native_impacts=1 after the default boot arguments, kept whole.
    let dir = testdir("impacts");
    let dirs = dir.to_str().unwrap();
    let image = image_set(&dir, "image");
    let path = format!("{image}/xnuhost.conf");
    let fork = [
        "--session-abi",
        "1",
        "--mode",
        "takeover",
        "--runtime",
        "/data/runtime",
        "--image",
        &image,
        "--data",
        dirs,
        "--session",
        dirs,
        "--ram",
        "4G",
    ];
    write(&path, "hw-backend-haptics=treble\n");
    let c = run(&fork).unwrap();
    assert!(c.haptics_native_impacts.is_none() && !c.boot_args.contains("oneios_native_impacts"));
    write(&path, "haptics-native-impacts=1\nhw-backend-haptics=treble\nhw-backend-fallback=0\n");
    let c = run(&fork).unwrap();
    assert_eq!(c.haptics_native_impacts, Some(true));
    assert_eq!(c.hw.choose(Bridge::Haptics, Backend::Unset).0, Backend::Treble);
    assert!(c.boot_args.contains("native-source-storage=1 ") && c.boot_args.ends_with(" oneios_native_impacts=1"));
    assert_eq!(c.boot_args.matches("oneios_native_impacts").count(), 1);
    // the image set's own boot arguments: kept, and an oneios_native_impacts=1 already there not doubled
    write(
        &path,
        "haptics-native-impacts=1\nhw-backend-haptics=treble\nboot-args=-v oneios_native_impacts=1 debug=0x8\n",
    );
    assert_eq!(run(&fork).unwrap().boot_args, "-v oneios_native_impacts=1 debug=0x8");
    write(&path, "haptics-native-impacts=1\nhw-backend-haptics=treble\nboot-args=-v debug=0x8\n");
    assert_eq!(run(&fork).unwrap().boot_args, "-v debug=0x8 oneios_native_impacts=1");
    // refused: the guest told otherwise (=0, a longer value, twice), the evdev backend, a fallback to it, no motor bridge
    for refused in [
        "haptics-native-impacts=1\nhw-backend-haptics=treble\nboot-args=-v oneios_native_impacts=0\n",
        "haptics-native-impacts=1\nhw-backend-haptics=treble\nboot-args=-v oneios_native_impacts=10\n",
        "haptics-native-impacts=1\nhw-backend-haptics=treble\nboot-args=oneios_native_impacts=1 oneios_native_impacts=1\n",
        "haptics-native-impacts=1\nhw-backend-haptics=treble\nhw-backend-fallback=1\n",
        "haptics-native-impacts=1\nhw-backend-haptics=samsung\n",
        "haptics-native-impacts=1\n",
    ] {
        write(&path, refused);
        assert!(run(&fork).is_err(), "{refused}");
    }
    // no motor bridge: haptics=sim or off (command line), or bench mode (the bridges off unless asked for)
    write(&path, "haptics-native-impacts=1\nhw-backend-haptics=treble\n");
    assert!(run(&["--image", &image, "--ram", "4G", "--set", "haptics=sim"]).is_err());
    assert!(run(&["--image", &image, "--ram", "4G", "--set", "haptics=off"]).is_err());
    assert!(run(&["--image", &image, "--ram", "4G", "--mode", "bench"]).is_err());
    // the command line's =0 wins over the image set's =1: off, no boot argument
    let c = run(&["--image", &image, "--ram", "4G", "--set", "haptics-native-impacts=0"]).unwrap();
    assert!(c.haptics_native_impacts == Some(false) && !c.boot_args.contains("oneios_native_impacts"));
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn ram_arithmetic() {
    // ram=auto (docs/booter.md 1): min(90% of MemTotal, MemTotal - 1.5 GiB) in 256 MiB steps, at least 1 GiB, at most
    // 64 GiB. 11,746,000 kB stands for a 12 GB phone's MemTotal (about 11.2 GiB; the phone's own number is read at the
    // start).
    assert_eq!(ram_auto(PHONE, 90, RAM_AUTO_FLOOR), 9728 * M); // the floor decides: 9.5 GiB
    assert_eq!(ram_auto(PHONE, 50, RAM_AUTO_FLOOR), 5632 * M); // the share decides
    assert_eq!(ram_auto(PHONE, 90, 4 * G), 7168 * M);
    assert!(ram_auto(64 * G, 90, RAM_AUTO_FLOOR) == 58880 * M && ram_auto(128 * G, 90, RAM_AUTO_FLOOR) == RAM_MAX);
    assert!(ram_auto(2560 * M, 90, RAM_AUTO_FLOOR) == G && ram_auto(2 * G, 90, RAM_AUTO_FLOOR) == 0);
    assert_eq!(ram_auto(G, 100, 0), G);
    assert!(ram_auto(RAM_AUTO_FLOOR, 90, RAM_AUTO_FLOOR) == 0 && ram_auto(0, 90, 0) == 0);
    // What fits as of 2026-11-14 (the arithmetic, with the terms of then: no tasks, 8% of the guest for page tables):
    // G + 8% of G + 256 MiB (GPU) + 1 GiB (headroom) <= MemAvailable at the start.
    let (r, gr, pt) = (G, RAM_GPU_RESERVE, 8);
    let old = |r: u64| FitTerms {
        reserve: r,
        gpu: gr,
        tasks: 0,
        task_cost: 0,
        awake: 0,
        idle_cost: 0,
        hold_percent: 0,
        pagetable_percent: pt,
    };
    assert_eq!(ram_fit(7 * G, &old(r)) / M, 5451); // (7168 - 1280) / 1.08
    assert!(ram_fit(r + gr + 108 * M, &old(r)) == 100 * M && ram_fit(r + gr, &old(r)) == 0 && ram_fit(0, &old(r)) == 0);
    assert_eq!(
        ram_fit(
            6 * G,
            &FitTerms {
                reserve: 0,
                gpu: 0,
                tasks: 0,
                task_cost: 0,
                awake: 0,
                idle_cost: 0,
                hold_percent: 0,
                pagetable_percent: 0
            }
        ),
        6 * G
    );
    let floor = RAM_AUTO_FLOOR;
    assert_eq!(ram_fit_auto(PHONE, 90, floor, Some(ram_fit(7 * G, &old(r)))), (5376 * M, Some(RamBound::Available)));
    assert_eq!(ram_fit_auto(PHONE, 90, floor, None), (9728 * M, Some(RamBound::Floor))); // ram-fit=0
    assert_eq!(ram_fit_auto(PHONE, 90, floor, Some(10000 * M)), (9728 * M, Some(RamBound::Floor))); // fits: the floor
    assert_eq!(ram_fit_auto(PHONE, 50, floor, Some(10000 * M)), (5632 * M, Some(RamBound::Share)));
    assert_eq!(ram_fit_auto(PHONE, 90, floor, Some(1279 * M)).0, G);
    assert_eq!(ram_fit_auto(PHONE, 90, floor, Some(1023 * M)), (0, None));
    // The phone of 2026-11-14 (MemTotal 11,084 MiB): the old ram=auto gave 9472 MiB and Linux swapped 2126 MiB of it.
    // What fits for a start MemAvailable of 8.5 GiB [assumed: that session's start line is not in the notes] is 6656.
    assert_eq!(ram_auto(11084 * M, 90, floor), 9472 * M);
    assert_eq!(ram_fit_auto(11084 * M, 90, floor, Some(ram_fit(8704 * M, &old(r)))).0, 6656 * M);
    // The host swaps the guest's RAM: a line once past 64 MiB, then at each further 256 MiB (320, 576, ...).
    let mut next = 0;
    assert!(
        !swap_note(10 * M, &mut next)
            && !swap_note(64 * M, &mut next)
            && swap_note(65 * M, &mut next)
            && next == 320 * M
    );
    assert!(!swap_note(300 * M, &mut next) && !swap_note(320 * M, &mut next) && swap_note(321 * M, &mut next));
    assert_eq!(next, 576 * M);
    assert!(
        swap_note(2126 * M, &mut next)
            && next == 2368 * M
            && !swap_note(2200 * M, &mut next)
            && !swap_note(0, &mut next)
    );
    // The fit with the lock (fix-ram-locked, 2026-11-15), the phone's session of main 3233fed: MemAvailable 8561 MiB at
    // the start. With the lock the headroom is 768 MiB: (8561 - 768 - 256) / 1.08 = 6978 MiB -> 6912 MiB; without it
    // 6741 -> 6656 MiB, as that session.
    assert_eq!(ram_fit(8561 * M, &old(768 * M)) / M, 6978);
    let locked = ram_fit(8561 * M, &old(768 * M));
    assert_eq!(ram_fit_auto(11084 * M, 90, floor, Some(locked)), (6912 * M, Some(RamBound::Available)));
    assert_eq!(ram_fit_auto(11084 * M, 90, floor, Some(ram_fit(8561 * M, &old(r)))).0, 6656 * M);
    // What that leaves the host when the session is up (page tables at 8 % of the guest, the GPU's 256 MiB): 8561 -
    // 6912 - 552 - 256 = 841 MiB of MemAvailable, the valve's 256 MiB and 585 MiB more for what else grows.
    assert!(8561 * M - 6912 * M - 6912 * M * pt as u64 / 100 - gr > RAM_UNLOCK_BELOW + 512 * M);
}

/// The terms of ram=auto with the lock, as on the phone (2026-11-23).
fn locked_terms(reserve: u64) -> FitTerms {
    FitTerms {
        reserve,
        gpu: RAM_GPU_RESERVE,
        tasks: RAM_TASKS,
        task_cost: RAM_TASK_COST,
        awake: u32::MAX, // the terms of 2026-11-23, before the trim: every task at ram-task-cost
        idle_cost: RAM_TASK_IDLE_COST,
        hold_percent: RAM_HOLD_PERCENT,
        pagetable_percent: RAM_PAGETABLE_PERCENT,
    }
}

#[test]
fn ram_fit_sessions_2026_11_23() {
    // The phone's two sessions of 2026-11-23 (MemTotal 11084 MiB, the lock, the image's ram-session-reserve=2G, the
    // terms of 2026-11-14): out/session-logs/2026-11-23-mac-s1824 and -s1904. Their ram=auto lines: "what fits ...
    // 5686 MiB" and "5793 MiB", the guest 5632 MiB both times.
    let floor = RAM_AUTO_FLOOR;
    let then = FitTerms {
        reserve: 2 * G,
        gpu: RAM_GPU_RESERVE,
        tasks: 0,
        task_cost: 0,
        awake: 0,
        idle_cost: 0,
        hold_percent: 0,
        pagetable_percent: 8,
    };
    assert_eq!(ram_fit(8445 * M, &then) / M, 5686);
    assert_eq!(ram_fit(8561 * M, &then) / M, 5793);
    assert_eq!(ram_fit_auto(11084 * M, 90, floor, Some(ram_fit(8561 * M, &then))).0, 5632 * M);
    // What the sessions needed outside the guest (MiB), measured: holding the RAM (MemAvailable at the start less the
    // guest less MemAvailable once it was held), and the growth after it to the end (MemAvailable's fall plus the RAM
    // the host freed by swapping, 2/3 of the swap's growth at zram's 3:1 [guess]).
    // (start, held, the end's MemAvailable, swap at the lock, swap at the end, live tasks, page tables at the lock and the end)
    let sessions = [
        (8445u64, 2480u64, 1159u64, 533u64, 902u64, 342u64, 60u64, 743u64),
        (8561, 2540, 1077, 628, 905, 353, 60, 788),
    ];
    let t = locked_terms(RAM_SESSION_RESERVE_LOCKED);
    for (start, held, end, swap0, swap1, tasks, pt0, pt1) in sessions {
        let hold = start - 5632 - held;
        let growth = held - end + (swap1 - swap0) * 2 / 3;
        assert!((333..=389).contains(&hold) && (1500..=1700).contains(&growth), "{start}: hold {hold} growth {growth}");
        // The terms cover what was measured: 7 % of the guest for holding it, 400 tasks at 4 MiB and the GPU's 256 MiB
        // for the growth; page tables alone were 2.0-2.1 MiB a task.
        assert!(5632 * t.percent() / 100 >= hold && (t.tasks_bytes() + t.gpu) >> 20 >= growth);
        assert!((pt1 - pt0) * 1024 / tasks <= RAM_TASK_COST >> 10 && (pt1 - pt0) * 1024 / tasks > 1900);
        // The old size did not leave the headroom: MemAvailable at the end would have been under it without the swap.
        assert!(start - 5632 - hold - growth < RAM_SESSION_RESERVE_LOCKED >> 20);
        // The new size: what fits, in 256 MiB steps, is 4608 MiB for both starts.
        let fit = ram_fit(start * M, &t);
        let (ram, bound) = ram_fit_auto(11084 * M, 90, floor, Some(fit));
        assert_eq!((ram, bound), (4608 * M, Some(RamBound::Available)), "{start}");
        // With it, the measured needs (holding scaled to the size) leave more than the headroom at the peak, and the
        // model's own estimate of the peak too.
        let left = start - 4608 - hold * 4608 / 5632 - growth;
        assert!(left >= RAM_SESSION_RESERVE_LOCKED >> 20, "{start}: {left}");
        assert!(t.left_at_peak(start * M, ram) >= RAM_SESSION_RESERVE_LOCKED as i64);
    }
    assert_eq!(ram_fit(8561 * M, &t) / M, 4830); // (8561 - 1536 - 256 - 1600) / 1.07
    assert_eq!(ram_fit(8445 * M, &t) / M, 4722);
    assert_eq!(t.left_at_peak(8561 * M, 4608 * M) / M as i64, 1774); // 8561 - 4608 - 322 - 256 - 1600
                                                                     // With the image's ram-session-reserve=2G kept: (8561 - 2048 - 1856) / 1.07 = 4352 MiB.
    assert_eq!(ram_fit_auto(11084 * M, 90, floor, Some(ram_fit(8561 * M, &locked_terms(2 * G)))).0, 4352 * M);
    // Nothing fits under the fixed terms; a host with less than they need starts no guest.
    assert_eq!(ram_fit(t.fixed(), &t), 0);
    assert_eq!(ram_fit_auto(4 * G, 90, floor, Some(ram_fit(4 * G, &t))), (0, None));
    // ram-tasks=0 and ram-hold-percent=0: only the headroom and the GPU's (the test kernel's check sets them small).
    let bare = FitTerms { tasks: 0, hold_percent: 0, ..t };
    assert_eq!(ram_fit(4 * G, &bare), 4 * G - RAM_SESSION_RESERVE_LOCKED - RAM_GPU_RESERVE);
}

#[test]
fn ram_fit_with_the_trim() {
    // The terms with task-trim (task.rs, "The trim", the default since 2026-11-23): of 400 tasks 150 awake at 4 MiB,
    // 250 trimmed at 1 MiB: 850 MiB instead of 1600.
    let t = FitTerms { awake: RAM_TASKS_AWAKE, ..locked_terms(RAM_SESSION_RESERVE_LOCKED) };
    assert_eq!(t.tasks_bytes(), 850 * M);
    // The S24 Ultra's starts of 2026-11-23 (MemAvailable 8561 and 8445 MiB): 5376 MiB both times, 768 MiB more than
    // the 4608 MiB of the terms without the trim.
    for (start, fit) in [(8561u64, 5531u64), (8445, 5423)] {
        assert_eq!(ram_fit(start * M, &t) / M, fit); // (start - 1536 - 256 - 850) / 1.07
        let (ram, bound) = ram_fit_auto(11084 * M, 90, RAM_AUTO_FLOOR, Some(ram_fit(start * M, &t)));
        assert_eq!((ram, bound), (5376 * M, Some(RamBound::Available)), "{start}");
        assert!(t.left_at_peak(start * M, ram) >= RAM_SESSION_RESERVE_LOCKED as i64);
        assert_eq!(
            ram_fit_auto(
                11084 * M,
                90,
                RAM_AUTO_FLOOR,
                Some(ram_fit(start * M, &locked_terms(RAM_SESSION_RESERVE_LOCKED)))
            )
            .0,
            4608 * M
        );
    }
    // 8561 - 5376 - 376.3 (7 %) - 256 - 850 = 1702 MiB left at the peak, 166 above the headroom.
    assert_eq!(t.left_at_peak(8561 * M, 5376 * M) / M as i64, 1702);
    // More awake than tasks: all of them at 4 MiB; none awake: all at 1 MiB.
    assert_eq!(FitTerms { awake: 4096, ..t }.tasks_bytes(), 1600 * M);
    assert_eq!(FitTerms { awake: 0, ..t }.tasks_bytes(), 400 * M);
}

#[test]
fn host_change_by_user() {
    // The hold line (memory.rs held_tick): the change by user between two looks, largest first, 1 MiB or more.
    let before = [("page cache", 3000 * M), ("anonymous", 400 * M), ("page tables", 60 * M), ("the rest", 900 * M)];
    let after = [
        ("the guest's RAM", 5632 * M),
        ("page cache", 2700 * M),
        ("anonymous", 400 * M),
        ("page tables", 71 * M),
        ("the rest", 1180 * M),
    ];
    assert_eq!(
        host_change_text(&before, 6000 * M, &after, 30 * M),
        "free -5970, the guest's RAM +5632, page cache -300, the rest +280, page tables +11"
    );
    assert_eq!(host_change_text(&before, 0, &before, 0), "");
}

#[test]
fn host_pressure() {
    let r = RAM_SESSION_RESERVE_LOCKED;
    let mut p = Pressure::default();
    // The phone at 19:04-19:06 (one look a 30 s line here): 2540, 1966: nothing; 1503 (under 1536): the line, once;
    // 1187, 1208 and 1105 with swap-ins of 36 MB/s and 1077 with 42: no more lines.
    assert_eq!(p.step(0, 2540 * M, 0, 5, r), None);
    assert_eq!(p.step(30, 1966 * M, 22 << 10, 5, r), None);
    assert_eq!(p.step(60, 1503 * M, 108 << 10, 5, r), Some(PressureNote::Start { short: true, swapping: false }));
    assert!(p.active());
    for (t, a, s) in
        [(90, 1187, 597u64 << 10), (120, 1208, 2540 << 10), (150, 1105, 36324 << 10), (180, 1077, 41717 << 10)]
    {
        assert_eq!(p.step(t, a * M, s, 5, r), None);
    }
    // Calm (MemAvailable at least the headroom and 128 MiB, swap-ins under 1 MiB/s) for 30 s: over, once.
    assert_eq!(p.step(185, 1700 * M, 0, 5, r), None);
    assert_eq!(p.step(200, 1700 * M, 2 << 20, 5, r), None); // swap-ins of 2 MiB/s: not calm, the 30 s start again
    assert_eq!(p.step(205, 1700 * M, 0, 5, r), None);
    assert_eq!(p.step(230, 1600 * M, 0, 5, r), None); // under 1536 + 128: not calm
    assert_eq!(p.step(235, 1700 * M, 0, 5, r), None);
    assert_eq!(p.step(260, 1700 * M, 0, 5, r), None);
    let over = p.step(265, 1800 * M, 0, 5, r);
    let swapped = ((108 + 597 + 2540 + 36324 + 41717) << 10) * 5 + (2 << 20) * 5;
    assert_eq!(over, Some(PressureNote::Over { seconds: 205, lowest: 1077 * M, swapped_in: swapped }));
    assert!(!p.active() && p.step(270, 1800 * M, 0, 5, r).is_none());
    // Swap-ins alone start one (MemAvailable above the headroom): 4 MiB/s or more over the look.
    assert_eq!(p.step(275, 2000 * M, (4 << 20) - 1, 5, r), None);
    assert_eq!(p.step(280, 2000 * M, 4 << 20, 5, r), Some(PressureNote::Start { short: false, swapping: true }));
    assert_eq!(p.step(285, 1000 * M, 50 << 20, 5, r), None);

    // The host's RAM by user, largest first (MiB), as at the end of 19:06 [the slab and stack figures made up].
    let m = HostMemory {
        total: 11084 * M,
        free: 210 * M,
        cached: 6420 * M,
        shmem: 5700 * M,
        anon: 905 * M,
        page_tables: 788 * M,
        slab_unreclaimable: 690 * M,
        slab_reclaimable: 150 * M,
        kernel_stack: 61 * M,
    };
    let users = host_users(&m, 5632 * M, 2 * M, 300 * M);
    assert_eq!(
        host_users_text(&users),
        "the guest's RAM 5632, the rest 1558, anonymous 905, page tables 788, page cache 720, unreclaimable slab 690, \
         zram's pool 300, reclaimable slab 150, other shmem 68, kernel stacks 61, KGSL's own 2"
    );
    // From one proc_values read; a missing value counts 0 and drops out; nothing named past the total: no rest.
    let v = [Some(4 * G), Some(G), None, None, Some(G), None, None, None, None, Some(2 * G), None, None];
    let h = HostMemory::from_values(&v);
    assert!(h.total == 4 * G && h.free == G && h.anon == G && h.cached == 0);
    assert_eq!(host_users_text(&host_users(&h, 0, 0, 0)), "the rest 2048, anonymous 1024");
    assert_eq!(host_users_text(&host_users(&HostMemory { total: G, anon: 2 * G, ..h }, 0, 0, 0)), "anonymous 2048");
}

#[test]
fn task_trim_pressure_hysteresis() {
    let r = RAM_SESSION_RESERVE_LOCKED; // 1536 MiB
    assert_eq!(TRIM_PRESSURE_MARGIN, 0);
    assert_eq!(TASK_TRIM_IDLE_PRESSED, 10);
    assert_eq!(PRESSURE_CALM_MARGIN, 128 * M);
    // Steady-state S24 Ultra MemAvailable (1818-2237 MiB with 5632 MiB locked) never trips pressure trim.
    for mib in [2237, 2048, 2000, 1818, 1664, 1536] {
        assert!(!trim_pressure_step(false, mib * M, r), "should not trip at {mib} MiB");
    }
    // Dropping under the headroom engages pressure mode; hysteresis holds until reserve + 128 MiB (1664 MiB).
    assert!(trim_pressure_step(false, 1535 * M, r));
    assert!(trim_pressure_step(true, 1535 * M, r));
    assert!(trim_pressure_step(true, 1536 * M, r));
    assert!(trim_pressure_step(true, 1663 * M, r));
    assert!(!trim_pressure_step(true, 1664 * M, r));
    assert!(!trim_pressure_step(true, 1818 * M, r));
    // Log phrasing omits any "and 0 MiB" suffix when TRIM_PRESSURE_MARGIN is 0.
    assert_eq!(trim_pressure_limit_text(Some(r)), "under the headroom (1536 MiB)");
    assert_eq!(trim_pressure_limit_text(None), "under the headroom");
}

#[test]
fn proc_reads() {
    let dir = testdir("proc");
    let meminfo = dir.join("meminfo");
    let partial = dir.join("meminfo-partial");
    write(&meminfo, "MemTotal:       11746000 kB\nMemFree:          401234 kB\nMemAvailable:    7340032 kB\nBuffers:            1234 kB\n");
    write(&partial, "MemTotal:        2097152 kB\nMemFree:          1048576 kB\n");
    assert_eq!(meminfo_fn(&meminfo), Some((PHONE, 7 * G)));
    assert!(meminfo_fn(&partial).is_none() && meminfo_fn("/nonexistent/meminfo").is_none());
    assert_eq!(meminfo_value(&meminfo, "MemFree"), Some(401234 << 10));
    assert_eq!(meminfo_value(&meminfo, "Buffers"), Some(1234 << 10));
    assert!(meminfo_value(&meminfo, "Mem").is_none() && meminfo_value(&meminfo, "SwapTotal").is_none());
    assert!(meminfo_value("/nonexistent/meminfo", "MemFree").is_none());
    // Several values in one read (host_memory_tick's one /proc/meminfo; vmstat's "key N" lines too).
    let mv = proc_values(&meminfo, &["MemAvailable", "Buffers", "SwapFree", "MemTotal"]);
    assert_eq!(mv, [Some(7 * G), Some(1234 << 10), None, Some(PHONE)]);
    assert_eq!(proc_values("/nonexistent/meminfo", &["MemAvailable"]), [None]);
    let vmstat = dir.join("vmstat");
    write(&vmstat, "nr_free_pages 12345\npswpin 777\npswpout 888888\npswpout_zero 1\n");
    assert_eq!(proc_values(&vmstat, &["pswpin", "pswpout"]), [Some(777), Some(888888)]);
    let _ = fs::remove_dir_all(&dir);
}

/// config::meminfo (the module's function, beside the tests' own `meminfo` paths).
fn meminfo_fn(path: impl AsRef<Path>) -> Option<(u64, u64)> {
    super::meminfo(path)
}

#[test]
fn ram_config() {
    let dir = testdir("ram");
    let image = image_set(&dir, "image");
    let path = format!("{image}/xnuhost.conf");
    let meminfo = dir.join("meminfo");
    let small = dir.join("meminfo-small");
    write(&meminfo, "MemTotal:       11746000 kB\nMemFree:          401234 kB\nMemAvailable:    7340032 kB\nBuffers:            1234 kB\n");
    write(&small, "MemTotal:        2097152 kB\nMemAvailable:    1048576 kB\n");
    let set_meminfo = format!("ram-meminfo={}", meminfo.display());
    let set_small = format!("ram-meminfo={}", small.display());
    let set_none = format!("ram-meminfo={}/none", dir.display());
    let with = |extra: &[&str]| -> Vec<String> {
        let mut a: Vec<String> = vec!["--image".into(), image.clone(), "--set".into(), set_meminfo.clone()];
        for s in extra {
            a.push("--set".into());
            a.push((*s).into());
        }
        a
    };
    let go = |a: &[String], lock: bool| run_lock(&a.iter().map(String::as_str).collect::<Vec<_>>(), lock);
    // The default since fix-ram-locked (2026-11-15): ram-giveback=0, prefaulted and locked, with what fits: MemAvailable
    // 7 GiB here. Where the lock cannot work (here) the headroom is 1792 MiB, and of the 400 tasks 150 awake at 4 MiB and 250
    // trimmed at 1 MiB (task-trim, 850 MiB): (7168 - 1792 - 256 - 850) / 1.07 = 3990 -> 3840 MiB.
    let c = go(&with(&[]), false).unwrap();
    assert!(c.ram_bytes == 3840 * M && c.ram_auto_total == PHONE && c.ram_auto_available == 7 * G);
    assert!(c.ram_percent == 90 && c.ram_host_floor == RAM_AUTO_FLOOR && c.host_mem_log == 30 && c.usb_log == 3);
    assert!(
        c.ready_content_wait == READY_CONTENT_WAIT && c.ram_auto_bound == Some(RamBound::Available) && c.ram_fit_on
    );
    assert!(c.ram_fit / M == 3990 && c.ram_fit_available == 7 * G && !c.ram_giveback && c.ram_prefault && c.ram_lock);
    assert!(!c.ram_lock_expected && c.ram_lock_fit == 0 && c.ram_session_reserve == RAM_SESSION_RESERVE);
    assert!(
        c.ram_unlock_below == RAM_UNLOCK_BELOW
            && c.ram_gpu_reserve == RAM_GPU_RESERVE
            && c.ram_pagetable_percent == RAM_PAGETABLE_PERCENT
    );
    assert!(c.ram_hold_percent == RAM_HOLD_PERCENT && c.ram_tasks == RAM_TASKS && c.ram_task_cost == RAM_TASK_COST);
    assert!(c.return_graceful_ms == 0);
    // Where the lock can work (the phone: root with CAP_IPC_LOCK): the headroom is 1536 MiB, (7168 - 2642) / 1.07 = 4229
    // -> 4096 MiB.
    let c = go(&with(&[]), true).unwrap();
    assert!(c.ram_bytes == 4096 * M && c.ram_lock_expected && c.ram_session_reserve == RAM_SESSION_RESERVE_LOCKED);
    assert!(c.ram_fit / M == 4229 && !c.ram_giveback && c.ram_lock);
    assert!(c.ram_lock_fit == 4096 * M && c.ram_huge); // the locked size that fits; 2 MiB pages asked
    assert!(
        c.task_trim
            && c.task_trim_idle == TASK_TRIM_IDLE
            && c.ram_tasks_awake == RAM_TASKS_AWAKE
            && c.ram_task_idle_cost == RAM_TASK_IDLE_COST
    );
    // Without the trim every task counts at 4 MiB, as on 2026-11-23: (7168 - 1536 - 256 - 1600) / 1.07 = 3528 -> 3328.
    let c = go(&with(&["task-trim=0"]), true).unwrap();
    assert!(c.ram_bytes == 3328 * M && c.ram_fit / M == 3528 && !c.task_trim);
    // ram-fit-terms=old (docs/switches.md): the terms before 3b8742a: headroom 768 MiB locked, page tables 8 %, no tasks,
    // no hold share: (7168 - 768 - 256) / 1.08 = 5688. A key given by hand still wins; unlocked the headroom is 1 GiB.
    let c = go(&with(&["ram-fit-terms=old"]), true).unwrap();
    assert!(c.ram_fit_terms_old && c.ram_fit / M == 5688 && c.ram_session_reserve == RAM_SESSION_RESERVE_LOCKED_OLD);
    assert!(c.ram_pagetable_percent == 8 && c.ram_hold_percent == 0 && c.ram_tasks == 0 && c.ram_bytes <= c.ram_fit);
    let c = go(&with(&["ram-fit-terms=old", "ram-hold-percent=7"]), true).unwrap();
    assert!(c.ram_hold_percent == 7 && c.ram_pagetable_percent == 8 && c.ram_fit / M == (7168 - 768 - 256) * 100 / 115);
    let c = go(&with(&["ram-fit-terms=old"]), false).unwrap();
    assert!(c.ram_session_reserve == RAM_SESSION_RESERVE_OLD && c.ram_fit / M == (7168 - 1024 - 256) * 100 / 108);
    assert!(go(&with(&["ram-fit-terms=new"]), true).is_err());
    // The tasks' terms by hand: 400 tasks, 100 awake at 4 MiB, 300 at 512 KiB: (7168 - 1536 - 256 - 550) / 1.07 = 4510.
    let c = go(&with(&["ram-tasks-awake=100", "ram-task-idle-cost=512K"]), true).unwrap();
    assert!(c.ram_fit / M == 4510 && c.ram_bytes == 4352 * M);
    // The owner's boot of 2026-11-15 says the default explicitly: the same.
    let c = go(&with(&["ram-giveback=0", "ram-prefault=1", "ram-lock=1"]), true).unwrap();
    assert!(c.ram_bytes == 4096 * M && c.ram_lock_expected && c.ram_prefault);
    // One setting flips it back: ram-giveback=1 is 0058's way, nothing prefaulted or locked, the 1 GiB headroom.
    let c = go(&with(&["ram-giveback=1"]), true).unwrap();
    assert!(c.ram_bytes == 3840 * M && c.ram_giveback && !c.ram_prefault && !c.ram_lock && !c.ram_lock_expected);
    assert_eq!(c.ram_session_reserve, RAM_SESSION_RESERVE);
    // Option C (ram-ondemand=1, 2026-11-23, off by default): ram-giveback=1's way (nothing prefaulted or locked whole,
    // free pages given back) with each page locked as it comes in: the locked headroom and the valve. ram=auto stays what
    // fits (4096 MiB); a size by hand above that is taken (the start says what happens when iOS fills it).
    let c = go(&with(&["ram-ondemand=1"]), true).unwrap();
    assert!(c.ram_ondemand && c.ram_giveback && !c.ram_prefault && !c.ram_lock && c.ram_lock_expected);
    assert!(c.ram_bytes == 4096 * M && c.ram_session_reserve == RAM_SESSION_RESERVE_LOCKED);
    let c = go(&with(&["ram-ondemand=1", "ram-unlock-below=0"]), true).unwrap();
    assert_eq!(c.ram_unlock_below, RAM_UNLOCK_MIN);
    let mut big = with(&["ram-ondemand=1"]);
    big.extend(["--ram".to_owned(), "9G".to_owned()]);
    let c = go(&big, true).unwrap();
    assert!(c.ram_bytes == 9 * G && c.ram_fit / M == 4229 && c.ram_ondemand);
    assert!(!go(&with(&[]), true).unwrap().ram_ondemand);
    // The valve stays on with the lock: ram-unlock-below=0 or 64M becomes 128 MiB; a headroom under the valve's level
    // and 256 MiB is raised to that (else the valve would open as soon as the session is up).
    let c = go(&with(&["ram-unlock-below=0", "ram-session-reserve=200M"]), true).unwrap();
    assert!(c.ram_unlock_below == RAM_UNLOCK_MIN && c.ram_session_reserve == RAM_UNLOCK_MIN + RAM_VALVE_MARGIN);
    let c = go(&with(&["ram-unlock-below=512M", "ram-session-reserve=1G"]), true).unwrap();
    assert!(c.ram_unlock_below == 512 * M && c.ram_session_reserve == G);
    // The RAM held fixed (ram-giveback=0 said): the same size; prefaulted and locked.
    let c = go(&with(&["ram-giveback=0"]), false).unwrap();
    assert!(
        c.ram_bytes == 3840 * M
            && c.ram_auto_bound == Some(RamBound::Available)
            && !c.ram_giveback
            && c.ram_prefault
            && c.ram_lock
    );
    let c = go(&with(&["ram-giveback=0", "ram-fit=0"]), false).unwrap(); // what fits off: the old formula
    assert!(c.ram_bytes == 9728 * M && c.ram_auto_bound == Some(RamBound::Floor) && c.ram_prefault && c.ram_lock);
    let c = go(&with(&["ram-giveback=1", "ram-fit=0"]), false).unwrap(); // 0058's way as before 2026-11-14
    assert!(c.ram_bytes == 9728 * M && c.ram_giveback && !c.ram_prefault && !c.ram_lock);
    let no_prefault =
        ["ram-prefault=0", "ram-lock=1", "ram-session-reserve=512M", "ram-unlock-below=0", "ram-giveback=0"];
    // (7168 - 512 - 256 - 850) / 1.07 = 5186 -> 5120 MiB
    let c = go(&with(&no_prefault), false).unwrap(); // no prefault: no lock either
    assert!(c.ram_bytes == 5120 * M && !c.ram_prefault && !c.ram_lock && c.ram_unlock_below == 0 && !c.ram_giveback);
    let c = go(&with(&["ram-percent=50", "host-mem-log=0"]), false).unwrap();
    assert!(c.ram_bytes == 3840 * M && c.host_mem_log == 0 && c.ram_auto_bound == Some(RamBound::Available));
    let c = go(&with(&["ram-host-floor=4G", "ram-fit=0"]), false).unwrap();
    assert_eq!(c.ram_bytes, 7168 * M);
    // a host too small for auto: say so, start nothing
    assert!(run(&["--image", &image, "--set", &set_small]).is_err());
    // no meminfo: the old 4 GiB
    let c = run(&["--image", &image, "--set", &set_none]).unwrap();
    assert!(c.ram_bytes == 4 * G && c.ram_auto_total == 0);
    // a size given: no auto
    let c = run(&["--image", &image, "--set", &set_small, "--ram", "1536M"]).unwrap();
    assert!(c.ram_bytes == 1536 * M && c.ram_auto_total == 0);
    let e = run(&["--image", &image, "--ram", "65G"]).unwrap_err();
    assert_eq!(e.lines, ["--ram must be a multiple of 2 MiB, at least 256 MiB, at most 64 GiB"]);
    // The image set's xnuhost.conf: its ram= and ram-percent= apply when the command line has none; --ram auto wins.
    write(&path, &format!("boot-args=-v debug=0x8\nram=3G\nram-percent=80\nram-fit=0\n{set_meminfo}\n"));
    let c = run(&["--image", &image]).unwrap();
    assert!(c.ram_bytes == 3 * G && c.ram_percent == 80);
    let c = run(&["--image", &image, "--ram", "auto"]).unwrap();
    assert!(c.ram_bytes == 8960 * M && c.ram_auto_total == PHONE); // 80% of 11.2 GiB
                                                                   // The image set's own ram-giveback=0 holds the RAM fixed, at what fits (3840 MiB of MemAvailable 7 GiB)
    write(&path, &format!("boot-args=-v debug=0x8\nram-percent=80\nram-giveback=0\n{set_meminfo}\n"));
    let c = run(&["--image", &image, "--ram", "auto"]).unwrap();
    assert!(c.ram_bytes == 3840 * M && !c.ram_giveback && c.ram_lock);
    let c = run(&["--image", &image, "--set", "ram-giveback=1"]).unwrap(); // the command line wins
    assert!(c.ram_bytes == 3840 * M && c.ram_giveback && !c.ram_lock);
    // ... and its ram-ondemand=1 too; the command line's =0 wins
    write(&path, &format!("boot-args=-v debug=0x8\nram-ondemand=1\n{set_meminfo}\n"));
    let c = run(&["--image", &image]).unwrap();
    assert!(c.ram_ondemand && c.ram_giveback && !c.ram_prefault);
    let c = run(&["--image", &image, "--set", "ram-ondemand=0"]).unwrap();
    assert!(!c.ram_ondemand && !c.ram_giveback && c.ram_prefault);
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn ram_auto_refresh() {
    let dir = testdir("ram-refresh");
    let image = image_set(&dir, "image");
    let meminfo_path = dir.join("meminfo");
    // Real Galaxy S25+ issue #100 startup numbers: MemTotal 11113 MiB, MemAvailable 5476 MiB at finish_with -> 2560 MiB
    // locked ((5476 - 1536 - 256 - 850) / 1.07 = 2649 -> 2560 MiB), then 8440 MiB 900 ms later after display connect ->
    // (8440 - 1536 - 256 - 850) / 1.07 = 5418 -> 5376 MiB locked (5120 MiB unlocked).
    let set_meminfo = format!("ram-meminfo={}", meminfo_path.display());
    let mem =
        |avail_mib: u64| format!("MemTotal:       {} kB\nMemAvailable:   {} kB\n", 11113u64 << 10, avail_mib << 10);
    write(&meminfo_path, &mem(5476));
    let mut c = run_lock(&["--image", &image, "--set", &set_meminfo], true).unwrap();
    assert_eq!(c.ram_bytes, 2560 * M);
    assert_eq!(c.ram_auto_available, 5476 * M);
    // Flat MemAvailable is a 0-op.
    assert_eq!(c.refresh_ram_auto(), None);
    assert_eq!(c.ram_bytes, 2560 * M);
    // Lower MemAvailable never shrinks.
    write(&meminfo_path, &mem(4000));
    assert_eq!(c.refresh_ram_auto(), None);
    assert_eq!(c.ram_bytes, 2560 * M);
    assert_eq!(c.ram_auto_available, 5476 * M);
    // Higher MemAvailable grows ram_bytes, ram_fit, ram_lock_fit, and ram_auto_available.
    write(&meminfo_path, &mem(8440));
    assert_eq!(c.refresh_ram_auto(), Some((5476 * M, 8440 * M, 2560 * M, 5376 * M)));
    assert_eq!(c.ram_bytes, 5376 * M);
    assert_eq!(c.ram_auto_available, 8440 * M);
    assert_eq!(c.ram_fit_available, 8440 * M);
    assert_eq!(c.ram_lock_fit, 5376 * M);
    // Unlocked host (1792 MiB reserve) grows 2304 -> 5120 MiB for the same 5476 -> 8440 MiB jump.
    write(&meminfo_path, &mem(5476));
    let mut u = run_lock(&["--image", &image, "--set", &set_meminfo], false).unwrap();
    assert_eq!(u.ram_bytes, 2304 * M);
    write(&meminfo_path, &mem(8440));
    assert_eq!(u.refresh_ram_auto(), Some((5476 * M, 8440 * M, 2304 * M, 5120 * M)));
    assert_eq!(u.ram_bytes, 5120 * M);
    assert_eq!(u.ram_lock_fit, 0);
    // Explicit --ram SIZE is never touched by refresh_ram_auto.
    write(&meminfo_path, &mem(5476));
    let mut explicit = run_lock(&["--image", &image, "--set", &set_meminfo, "--ram", "3G"], true).unwrap();
    assert_eq!(explicit.ram_bytes, 3 * G);
    assert_eq!(explicit.ram_auto_total, 0);
    write(&meminfo_path, &mem(8440));
    assert_eq!(explicit.refresh_ram_auto(), None);
    assert_eq!(explicit.ram_bytes, 3 * G);
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn boot_argument_helpers() {
    // owner-hide-vmm naming bluetoothd (a crash loop in 24A446): found in any position of the list, not as a prefix
    assert!(boot_args_hides_vmm_from("-v owner-hide-vmm=bluetoothd,BlueTool wdt=-1", "bluetoothd"));
    assert!(boot_args_hides_vmm_from("owner-hide-vmm=audiomxd,bluetoothd", "bluetoothd"));
    assert!(!boot_args_hides_vmm_from("owner-hide-vmm=audiomxd,com.apple.WebKit.GPU bluetoothd=1", "bluetoothd"));
    assert!(!boot_args_hides_vmm_from("owner-hide-vmm=bluetoothd2 xowner-hide-vmm=bluetoothd", "bluetoothd"));
    assert!(!boot_args_hides_vmm_from("", "bluetoothd"));
    // cameracaptured added to the first owner-hide-vmm= word (the one the kernel reads), or a new word; never twice
    let add = |args: &str, size: usize, name: &str| {
        let mut a = args.to_owned();
        let r = boot_args_hide_vmm_add(&mut a, size, name);
        (r, a)
    };
    let (r, a) = add("-v wdt=-1", 96, "cameracaptured");
    assert_eq!((r, a.as_str()), (Ok(true), "-v wdt=-1 owner-hide-vmm=cameracaptured"));
    assert_eq!(add(&a, 96, "cameracaptured"), (Ok(false), "-v wdt=-1 owner-hide-vmm=cameracaptured".to_owned()));
    let (r, b) = add("-v owner-hide-vmm=audiomxd,com.apple.WebKit.GPU wdt=-1", 96, "cameracaptured");
    assert_eq!((r, b.as_str()), (Ok(true), "-v owner-hide-vmm=audiomxd,com.apple.WebKit.GPU,cameracaptured wdt=-1"));
    assert!(boot_args_hides_vmm_from(&b, "cameracaptured") && boot_args_hides_vmm_from(&b, "audiomxd"));
    assert_eq!(add("owner-hide-vmm=", 96, "cameracaptured"), (Ok(true), "owner-hide-vmm=cameracaptured".to_owned()));
    let (r, d) = add("owner-hide-vmm=audiomxd x owner-hide-vmm=cameracaptured", 96, "cameracaptured"); // the first word
    assert_eq!((r, d.as_str()), (Ok(true), "owner-hide-vmm=audiomxd,cameracaptured x owner-hide-vmm=cameracaptured"));
    assert_eq!(add("-v wdt=-1", 24, "cameracaptured"), (Err(NoRoom), "-v wdt=-1".to_owned())); // no room: unchanged
    let mut g = String::from("owner-hide-vmm=procname1"); // the kernel's 127 characters for the list
    for _ in 1..12 {
        g.push_str(",procname");
    }
    assert_eq!(g.len() - 15, 108);
    assert_eq!(boot_args_hide_vmm_add(&mut g, 200, "cameracaptured"), Ok(true));
    assert_eq!(boot_args_hide_vmm_add(&mut g, 200, "anotherprocess"), Err(NoRoom));
    // Safe Wi-Fi + AirPlay + Camera set (wifip2pd,airplayd,cameracaptured) fits comfortably without audiomxd/bluetoothd.
    let mut safe = String::from("-v");
    for name in ["wifip2pd", "airplayd", "cameracaptured"] {
        assert_eq!(boot_args_hide_vmm_add(&mut safe, 256, name), Ok(true));
    }
    assert_eq!(safe, "-v owner-hide-vmm=wifip2pd,airplayd,cameracaptured");
    assert!(boot_args_hides_vmm_from(&safe, "airplayd"));
    assert!(!boot_args_hides_vmm_from(&safe, "audiomxd"));
    assert!(boot_args_hides_vmm_from("owner-hide-vmm=wifip2pd,audiomxd,airplayd", "audiomxd"));
    // boot_args_hide_vmm_take: audiomxd leaves every list; entries of other names and neighbouring words stay.
    let mut t = String::from("-v owner-hide-vmm=wifip2pd,cameracaptured,audiomxd,airplayd wdt=-1");
    assert_eq!(boot_args_hide_vmm_take(&mut t, "audiomxd"), 1);
    assert_eq!(t, "-v owner-hide-vmm=wifip2pd,cameracaptured,airplayd wdt=-1");
    let mut t = String::from("owner-hide-vmm=audiomxd,mediaremoted,audiomxd oneios-pen=1"); // both entries, one word
    assert_eq!(boot_args_hide_vmm_take(&mut t, "audiomxd"), 2);
    assert_eq!(t, "owner-hide-vmm=mediaremoted oneios-pen=1");
    let mut t = String::from("owner-hide-vmm=audiomxd wdt=-1"); // the list empties: the word goes, one space with it
    assert_eq!(boot_args_hide_vmm_take(&mut t, "audiomxd"), 1);
    assert_eq!(t, "wdt=-1");
    let mut t = String::from("owner-hide-vmm=audiomxd"); // the whole tail
    assert_eq!(boot_args_hide_vmm_take(&mut t, "audiomxd"), 1);
    assert_eq!(t, "");
    let mut t = String::from("-v owner-hide-vmm=audiomxd,wdt=-1 owner-hide-vmm=airplayd"); // both words read... the kernel's first
    assert_eq!(boot_args_hide_vmm_take(&mut t, "wdt=-1"), 1);
    assert_eq!(t, "-v owner-hide-vmm=audiomxd owner-hide-vmm=airplayd");
    let mut t = String::from("-v wdt=-1"); // absent: nothing changes
    assert_eq!(boot_args_hide_vmm_take(&mut t, "audiomxd"), 0);
    assert_eq!(t, "-v wdt=-1");
    let mut t = String::from("xowner-hide-vmm=audiomxd owner-hide-vmm=bluetoothd,audiomxd"); // only a word-standing list
    assert_eq!(boot_args_hide_vmm_take(&mut t, "audiomxd"), 1);
    assert_eq!(t, "xowner-hide-vmm=audiomxd owner-hide-vmm=bluetoothd");
    // camera-vm=: hide by default, show; nothing else
    let mut c = Config::new();
    assert_eq!(c.camera_vm, CameraVm::Hide);
    assert!(
        c.set("camera-vm", "show").is_ok() && c.camera_vm == CameraVm::Show && c.set("camera-vm", "maybe").is_err()
    );
    // camera-model= (/product unique-model with the cameras): ONEIOSV54AP by default (in no AVGestalt table: VirtualAudio
    // starts; CommCenter parses it as V54AP does); V54AP the iPhone's; letters and digits ending in AP only, at most 15
    let mut c = Config::new();
    assert!(c.camera_model == "ONEIOSV54AP" && !c.given("camera-model"));
    assert!(c.set("camera-model", "V54AP").is_ok() && c.given("camera-model") && c.camera_model == "V54AP");
    assert!(c.set("camera-model", "OneiOSAP").is_ok() && c.camera_model == "OneiOSAP");
    assert!(c.set("camera-model", "V54").is_err() && c.set("camera-model", "AP").is_err());
    assert!(c.set("camera-model", "../V54AP").is_err() && c.set("camera-model", "One iOSAP").is_err());
    // product-id= (iOS 27's /product product-id without an identity tree): auto by default, off; nothing else. The id
    // is V54's 20 bytes (MGIsDeviceOfType compares all 20; CoreMotion's check has them, 0x1a842e978 of 24B156)
    let mut c = Config::new();
    assert!(c.product_id && c.switch_value("product-id").as_deref() == Some("auto"));
    assert!(
        c.set("product-id", "off").is_ok() && !c.product_id && c.switch_value("product-id").as_deref() == Some("off")
    );
    assert!(c.set("product-id", "auto").is_ok() && c.product_id);
    assert!(c.set("product-id", "1").is_err() && c.set("product-id", "v54").is_err());
    assert_eq!(IOS27_PRODUCT_ID.len(), 20);
    assert_eq!(&IOS27_PRODUCT_ID[16..], &0x3ce3_8580u32.to_le_bytes());
    assert!(c.set("camera-model", "ABCDEFGHIJKLMAP").is_ok() && c.set("camera-model", "ABCDEFGHIJKLMNAP").is_err());
    assert_eq!(c.camera_model, "ABCDEFGHIJKLMAP");
    // bt-transport-override read as bluetoothd reads it: any word that contains the name, the value after its '=',
    // under 13, the last word wins
    assert_eq!(boot_args_bt_transport("-v bt-transport-override=10 wdt=-1"), Some(10));
    assert_eq!(boot_args_bt_transport("bt-transport-override=10 bt-transport-override=1"), Some(1));
    assert_eq!(boot_args_bt_transport("xbt-transport-override=10"), Some(10));
    assert_eq!(boot_args_bt_transport("bt-transport-override=13"), None);
    assert_eq!(boot_args_bt_transport("bt-transport-override=10 bt-transport-override=99"), Some(10));
    assert_eq!(boot_args_bt_transport("bt-transport-override"), None);
    assert_eq!(boot_args_bt_transport("-v wdt=-1 transport=10"), None);
    assert_eq!(boot_args_bt_transport(""), None);
    // ram-view=: the compressor's room for the view (the view over the RAM, rounded up), added once; a given value stays
    let mut v = "-v".to_owned();
    assert!(view_boot_args(&mut v, 96, 0, 7 << 30) == Ok(0) && v == "-v"); // off
    assert!(view_boot_args(&mut v, 96, 6 << 30, 7 << 30) == Ok(0) && v == "-v"); // not over the RAM
    assert!(view_boot_args(&mut v, 96, 12 << 30, 7 << 30) == Ok(2) && v == "-v kern.compressor_pool_multiplier=2");
    assert!(view_boot_args(&mut v, 96, 12 << 30, 7 << 30) == Ok(2) && v == "-v kern.compressor_pool_multiplier=2");
    let mut v = "kern.compressor_pool_multiplier=4".to_owned();
    assert!(view_boot_args(&mut v, 96, 12 << 30, 4 << 30) == Ok(3) && v == "kern.compressor_pool_multiplier=4");
    assert_eq!(view_boot_args(&mut String::new(), 20, 12 << 30, 4 << 30), Err(NoRoom)); // no room
                                                                                        // the display driver's switches on the kernel's command line: added once, a given value stays
    let mut a = "-v debug=0x8".to_owned();
    assert!(display_boot_args(&mut a, 128, 3, 120, DisplayFormat::Bgrx8, false).is_ok());
    assert_eq!(a, "-v debug=0x8 offline-legacy-unit-scale=3 sheng-vsync=120 sheng-vsync-fixed=1");
    assert!(display_boot_args(&mut a, 128, 2, 60, DisplayFormat::Bgrx8, false).is_ok());
    assert_eq!(a, "-v debug=0x8 offline-legacy-unit-scale=3 sheng-vsync=120 sheng-vsync-fixed=1");
    let mut a = "sheng-vsync=90 not-sheng-vsync=1".to_owned();
    assert!(display_boot_args(&mut a, 128, 2, 120, DisplayFormat::Bgrx8, false).is_ok());
    assert_eq!(a, "sheng-vsync=90 not-sheng-vsync=1 offline-legacy-unit-scale=2 sheng-vsync-fixed=1");
    // 60 Hz does not add sheng-vsync-fixed; an explicit sheng-vsync-fixed=0 opts into the 60..120 Hz range
    let mut a = String::new();
    assert!(display_boot_args(&mut a, 128, 3, 60, DisplayFormat::Bgrx8, false).is_ok());
    assert_eq!(a, "offline-legacy-unit-scale=3 sheng-vsync=60");
    let mut a = "sheng-vsync-fixed=0".to_owned();
    assert!(display_boot_args(&mut a, 128, 3, 120, DisplayFormat::Bgrx8, false).is_ok());
    assert_eq!(a, "sheng-vsync-fixed=0 offline-legacy-unit-scale=3 sheng-vsync=120");
    let mut a = "sheng-vsync-fixed=1".to_owned();
    assert!(display_boot_args(&mut a, 128, 3, 120, DisplayFormat::Bgrx8, false).is_ok());
    assert_eq!(a, "sheng-vsync-fixed=1 offline-legacy-unit-scale=3 sheng-vsync=120");
    let mut a = String::new();
    assert!(display_boot_args(&mut a, 128, 2, 120, DisplayFormat::Bgrx8, false).is_ok());
    assert_eq!(a, "offline-legacy-unit-scale=2 sheng-vsync=120 sheng-vsync-fixed=1");
    assert!(display_boot_args(&mut a, 64, 2, 120, DisplayFormat::Bgrx8, false).is_ok());
    assert_eq!(display_boot_args(&mut String::new(), 60, 2, 120, DisplayFormat::Bgrx8, false), Err(NoRoom)); // no room
                                                                                                             // display-ack=send: the guest's tick stays on its 1/hz grid; a given value stays
    let mut a = String::new();
    assert!(display_boot_args(&mut a, 128, 3, 120, DisplayFormat::Bgrx8, true).is_ok());
    assert_eq!(a, "offline-legacy-unit-scale=3 sheng-vsync=120 sheng-vsync-fixed=1 sheng-vsync-grid=1");
    let mut a = "sheng-vsync-grid=0".to_owned();
    assert!(display_boot_args(&mut a, 128, 3, 120, DisplayFormat::Bgrx8, true).is_ok());
    assert_eq!(a, "sheng-vsync-grid=0 offline-legacy-unit-scale=3 sheng-vsync=120 sheng-vsync-fixed=1");
    // a half-float frame: the guest is told to hand its half-float surfaces over as they are; a given value stays
    let mut a = String::new();
    assert!(display_boot_args(&mut a, 128, 3, 120, DisplayFormat::Rgba16f, false).is_ok());
    assert_eq!(a, "oneios-display-wide=1 offline-legacy-unit-scale=3 sheng-vsync=120 sheng-vsync-fixed=1");
    let mut a = "oneios-display-wide=0".to_owned();
    assert!(display_boot_args(&mut a, 128, 3, 120, DisplayFormat::Rgba16f, false).is_ok());
    assert_eq!(a, "oneios-display-wide=0 offline-legacy-unit-scale=3 sheng-vsync=120 sheng-vsync-fixed=1");
}

#[test]
fn display_mode() {
    let dir = testdir("display");
    let image = image_set(&dir, "image");
    let path = format!("{image}/xnuhost.conf");
    write(&path, "# settings of this image\nboot-args=-v debug=0x8\n");
    let pm = |width, height, hz| PanelMode { width, height, hz };
    // The display's mode: the panel's native (largest) mode, not the one One UI runs; overrides; the defaults.
    let modes = [
        pm(1080, 2340, 120),
        pm(1440, 3120, 60),
        pm(1440, 3120, 120),
        pm(720, 1560, 120),
        pm(1440, 3120, 24),
        pm(0, 0, 120),
    ];
    assert_eq!(panel_native(&modes), Some(pm(1440, 3120, 120)));
    assert_eq!(panel_native(&modes[..1]), Some(pm(1080, 2340, 120))); // an FHD+ panel is its own native
    assert!(panel_native(&modes[5..]).is_none() && panel_native(&[]).is_none());
    let bench_hidl = ["--image", image.as_str(), "--mode", "bench", "--bluetooth", "hidl"];
    let mut c = run(&bench_hidl).unwrap();
    assert!(c.scale == 3 && c.hz == 0 && c.scale_fixup);
    assert_eq!(c.corner_radius, 0);
    let mut r = c.clone();
    assert!(r.set("corner-radius", "34").is_ok() && r.corner_radius == 34);
    assert!(r.set("corner-radius", "0").is_ok() && r.corner_radius == 0);
    assert!(r.set("corner-radius", "201").is_err() && r.set("corner-radius", "-1").is_err());
    assert_eq!(c.artwork_subtype, 0);
    let mut r = c.clone();
    assert!(r.set("artwork-subtype", "2340").is_ok() && r.artwork_subtype == 2340);
    assert!(r.set("artwork-subtype", "2868").is_ok() && r.artwork_subtype == 2868);
    assert!(r.set("artwork-subtype", "0").is_ok() && r.artwork_subtype == 0);
    assert!(r.set("artwork-subtype", "10001").is_err() && r.set("artwork-subtype", "-1").is_err());
    assert!(c.thermal_cap, "thermal-cap defaults on (S24 Ultra unchanged)");
    let mut r = c.clone();
    assert!(r.set("thermal-cap", "0").is_ok() && !r.thermal_cap);
    assert!(r.set("thermal-cap", "1").is_ok() && r.thermal_cap);
    assert!(r.set("thermal-cap", "sometimes").is_err());
    assert_eq!(c.gpu_anim_hold_ms, 0, "gpu-anim-hold-ms defaults to 0 (S24 Ultra unchanged)");
    assert!(r.set("gpu-anim-hold-ms", "1500").is_ok() && r.gpu_anim_hold_ms == 1500);
    assert!(r.set("gpu-anim-hold-ms", "0").is_ok() && r.gpu_anim_hold_ms == 0);
    assert!(r.set("gpu-anim-hold-ms", "10001").is_err());
    assert!(r.set("gpu-anim-hold-ms", "-1").is_err());
    assert_eq!(c.cpu_ui_hold_ms, 0, "cpu-ui-hold-ms defaults to 0 (S24 Ultra unchanged, fix/120fps-latency)");
    assert!(r.set("cpu-ui-hold-ms", "150").is_ok() && r.cpu_ui_hold_ms == 150);
    assert!(r.set("cpu-ui-hold-ms", "0").is_ok() && r.cpu_ui_hold_ms == 0);
    assert!(r.set("cpu-ui-hold-ms", "10001").is_err());
    assert!(!c.frame_gap_probe, "frame-gap-probe defaults off");
    assert!(r.set("frame-gap-probe", "1").is_ok() && r.frame_gap_probe);
    assert!(r.set("frame-gap-probe", "0").is_ok() && !r.frame_gap_probe);
    assert!(r.set("frame-gap-probe", "sometimes").is_err());
    assert_eq!(c.display_mode(None), pm(1440, 3120, 120)); // nothing readable: the S24 Ultra's
    assert_eq!(c.display_mode(Some(&pm(1260, 2800, 144))), pm(1260, 2800, 144)); // another panel: its own
    assert_eq!(c.display_mode(Some(&pm(1260, 2800, 0))).hz, 120); // a mode without a rate
                                                                  // panel-fallback= (the Galaxy S25's and A56's 1080x2340): only where the panel is not read; a read panel still wins
    assert_eq!(c.panel_fallback(), pm(1440, 3120, 120));
    assert!(c.set("panel-fallback", "1080x2340@120").is_ok() && c.panel_fallback == Some(pm(1080, 2340, 120)));
    assert_eq!(c.display_mode(None), pm(1080, 2340, 120));
    assert_eq!(c.display_mode(Some(&pm(1260, 2800, 144))), pm(1260, 2800, 144));
    assert!(c.set("panel-fallback", "1080x2340").is_ok() && c.panel_fallback == Some(pm(1080, 2340, 0)));
    assert_eq!(c.display_mode(None).hz, 120);
    assert!(c.set("panel-fallback", "1080x2340@60").is_ok() && c.display_mode(None).hz == 60);
    let rateless = pm(1260, 2800, 0);
    assert!(c.display_mode(Some(&rateless)).width == 1260 && c.display_mode(Some(&rateless)).hz == 60); // a rate-less report: the fallback's
    for bad in [
        "",
        "1080",
        "1080x",
        "x2340",
        "0x2340",
        "1080x0",
        "1080x2340@",
        "1080x2340@20",
        "1080x2340@241",
        "1080x2340 ",
        "20000x2340",
        "1080x2340@120x",
        "-1080x2340",
        "123456x10",
    ] {
        assert!(c.set("panel-fallback", bad).is_err(), "{bad:?}");
    }
    assert_eq!(c.panel_fallback, Some(pm(1080, 2340, 60))); // a refused value changes nothing
    let mode1 = [
        "--image",
        &image,
        "--width",
        "1320",
        "--height",
        "2868",
        "--hz",
        "60",
        "--scale",
        "2",
        "--set",
        "scale-fixup=0",
    ];
    let c = run(&mode1).unwrap();
    assert!(c.scale == 2 && c.hz == 60 && !c.scale_fixup);
    assert_eq!(c.display_mode(Some(&pm(1440, 3120, 120))), pm(1320, 2868, 60));
    // the connector of the panel: not the Virtual (writeback, 5120x2560) ones of the S24 Ultra, not DisplayPort
    assert!(
        panel_connector(16)
            && panel_connector(14)
            && !panel_connector(15)
            && !panel_connector(10)
            && !panel_connector(11)
    );
    // the helper's report of the panel, and the mode it gives a guest with nothing configured
    let report = |magic: &[u8; 4], a: u32, b: u32, c: u32| -> Vec<u8> {
        let mut r = magic.to_vec();
        for w in [a, b, c, 0] {
            r.extend_from_slice(&w.to_ne_bytes());
        }
        r
    };
    assert_eq!(panel_report(&report(b"XHDP", 1440, 3120, 120)), Some(pm(1440, 3120, 120)));
    assert!(panel_report(&report(b"XHDP", 1440, 3120, 120)[..19]).is_none());
    assert!(panel_report(&report(b"XHDP", 0, 3120, 120)).is_none());
    assert!(panel_report(&report(b"XHDP", 16385, 3120, 120)).is_none());
    assert!(panel_report(&report(b"XHDQ", 1440, 3120, 120)).is_none());
    // the scale in the image set (the userland hook's file), under the command line's
    let overlay = format!("{image}/overlay/userland");
    fs::create_dir_all(&overlay).unwrap();
    let overlay = format!("{overlay}/xnuhost.conf");
    write(&overlay, "scale=2\nwidth=1440\nheight=3120\nhz=120\n");
    let c = run(&bench_hidl).unwrap();
    assert!(c.scale == 2 && c.width == 1440 && c.height == 3120 && c.hz == 120); // the image's mode, over any panel
    assert_eq!(c.display_mode(Some(&pm(5120, 2560, 60))), pm(1440, 3120, 120));
    let c = run(&mode1).unwrap();
    assert!(c.width == 1320 && c.hz == 60); // the command line's wins
    let mut c = run(&["--image", &image, "--set", "scale=3", "--text-fixup", "file.01,10,aa,bb"]).unwrap();
    assert!(c.scale == 3 && c.text_fixups.len_bytes() == 17);
    // the fixups of QuartzCore's preferred scale: for @3x on the build they were read in, after the configured ones
    scale_fixups(Some("24A446"), 3, &mut c.text_fixups);
    let f = c.text_fixups.entries();
    assert!(c.text_fixups.len_bytes() == 17 + 54 + 70 && f[0] == "file.01,10,aa,bb");
    assert_eq!(f[1], "dyld_shared_cache_arm64e.01,40b17a8,49008052,69008052");
    assert!(f[2].ends_with(",40b17bc,280080520895889a,680080521f2003d5"));
    let bytes = c.text_fixups.to_bytes();
    assert!(bytes.len() == 141 && bytes[140] == 0 && bytes[16] == 0);
    let one = |fixups: &mut TextFixups| {
        *fixups = TextFixups::default();
        fixups.push_within("file.01,10,aa,bb", TEXT_FIXUPS_SIZE);
    };
    one(&mut c.text_fixups);
    scale_fixups(Some("24A446"), 2, &mut c.text_fixups); // @2x is QuartzCore's own answer
    assert_eq!(c.text_fixups.len_bytes(), 17);
    scale_fixups(Some("24A447"), 3, &mut c.text_fixups);
    scale_fixups(None, 3, &mut c.text_fixups);
    assert_eq!(c.text_fixups.len_bytes(), 17);
    // 27.2.1 (24B156): the same two changes at that build's offsets, the same original and new bytes
    scale_fixups(Some("24B156"), 3, &mut c.text_fixups);
    let f = c.text_fixups.entries();
    assert_eq!(
        f[1..],
        [
            "dyld_shared_cache_arm64e.01,3f9d744,49008052,69008052",
            "dyld_shared_cache_arm64e.01,3f9d758,280080520895889a,680080521f2003d5"
        ]
    );
    one(&mut c.text_fixups);
    scale_fixups(Some("24B156"), 2, &mut c.text_fixups);
    assert_eq!(c.text_fixups.len_bytes(), 17);
    // every build's entries: two, in .01, each a change of whole instructions that keeps the length
    for (build, fixups) in SCALE_FIXUPS_3X {
        assert_eq!(fixups.len(), 2, "{build}");
        for f in fixups.iter() {
            let p: Vec<&str> = f.split(',').collect();
            assert!(
                p.len() == 4
                    && p[0] == "dyld_shared_cache_arm64e.01"
                    && p[2].len() == p[3].len()
                    && p[2].len().is_multiple_of(8),
                "{build}: {f}"
            );
        }
    }
    let _ = fs::remove_dir_all(&dir);
}

// ---- the host phone (onebridges::hw, host_device_layer; docs/hardware.md "The host device") -------------------------
// Each known phone's defaults under the command line and the image set, an unknown phone, a forced one, detection off;
// and the proof that the S24 Ultra's entry and an unknown phone finish to exactly the config of detection off (today's).

fn host_props(dir: &Path, name: &str, model: &str, soc: &str) -> String {
    let path = dir.join(format!("{name}.props"));
    write(&path, &format!("[ro.product.model]: [{model}]\n[ro.soc.model]: [{soc}]\n[ro.soc.manufacturer]: [QTI]\n"));
    path.to_str().unwrap().to_owned()
}

struct HostRig {
    image: String,
    meminfo: String,
    root: String,
}

impl HostRig {
    /// The command line of the OneOS fork's session plus the host settings, finished.
    fn finish(&self, props: Option<&str>, device: Option<&str>, extra: Option<&str>) -> Result<Config, ConfigError> {
        let extras: Vec<&str> = extra.into_iter().collect();
        self.finish_sets(props, device, &extras)
    }

    fn finish_sets(&self, props: Option<&str>, device: Option<&str>, extras: &[&str]) -> Result<Config, ConfigError> {
        let ram_meminfo = format!("ram-meminfo={}", self.meminfo);
        let host_root = format!("host-root={}", self.root);
        let mut a: Vec<String> = ["--image", &self.image, "--ram", "4G", "--set", &ram_meminfo, "--set", &host_root]
            .map(String::from)
            .to_vec();
        if let Some(p) = props {
            a.extend(["--set".into(), format!("host-props={p}")]);
        }
        if let Some(d) = device {
            a.extend(["--set".into(), format!("host-device={d}")]);
        }
        for e in extras {
            a.extend(["--set".into(), (*e).to_owned()]);
        }
        run(&a.iter().map(String::as_str).collect::<Vec<_>>())
    }
}

/// The config's host fields cleared (so two configs compare whole).
fn host_clear(mut c: Config) -> Config {
    c.host_device.clear();
    c.host_props.clear();
    c.host_root.clear();
    c.host_line.clear();
    c.confirmed_s24_ultra_b = false;
    c.native_touch_wake_host = false;
    c.s24_motion_coalesce_host = false;
    c.s25_plus_gpsd_loop_host = false;
    c.gpu_frame_offload = false;
    c.task_trim_pacing = false;
    c.host = None;
    c.given.remove("host-device");
    c
}

#[test]
fn native_touch_wake_host_requires_matching_known_oled_hardware() {
    for (row, model, device, soc) in [
        ("galaxy-s23", "SM-S911B", "dm1q", "SM8550"),
        ("galaxy-s24-ultra", "SM-S928U1", "e3q", "SM8650"),
        ("galaxy-s25", "SM-S931B", "pa1q", "SM8750"),
        ("galaxy-s25-plus", "SM-S936B", "pa2q", "SM8750"),
        ("galaxy-s25-ultra", "SM-S938B", "pa3q", "SM8750"),
        ("galaxy-s26", "SC-51G", "m1q", "SM8850"),
        ("galaxy-s26-ultra", "SM-S948B", "m3q", "SM8850"),
    ] {
        let host = bhw::host_find(row).unwrap();
        let mut facts =
            bhw::HostFacts { model: model.into(), device: device.into(), soc_model: soc.into(), ..Default::default() };
        assert!(native_touch_wake_host(host, &facts), "{row}");
        facts.soc_model = "unknown".into();
        assert!(!native_touch_wake_host(host, &facts), "{row}: mismatched SoC");
        facts.soc_model = soc.into();
        facts.device = "unknown".into();
        assert!(!native_touch_wake_host(host, &facts), "{row}: mismatched device");
        facts.device = device.into();
        facts.model = "unknown".into();
        assert!(!native_touch_wake_host(host, &facts), "{row}: forced profile only");
    }
    let host = bhw::host_find("galaxy-s24-ultra").unwrap();
    let mut previous = bhw::HostFacts { model: "SM-S928B".into(), ..Default::default() };
    assert!(native_touch_wake_host(host, &previous));
    previous.device = "unknown".into();
    assert!(!native_touch_wake_host(host, &previous));

    let not_takeover = bhw::host_find("galaxy-a56").unwrap();
    let facts = bhw::HostFacts {
        model: "SM-A566E".into(),
        device: "a56x".into(),
        soc_model: "s5e8855".into(),
        ..Default::default()
    };
    assert!(!native_touch_wake_host(not_takeover, &facts));
}

#[test]
fn native_touch_wake_defaults_only_in_exclusive_takeover_and_can_be_disabled() {
    let dir = testdir("native-touch-wake");
    let image = image_set(&dir, "host-image");
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    9000000 kB\n");
    let props = dir.join("s25u.props");
    write(&props, "[ro.product.model]: [SM-S938B]\n[ro.product.device]: [pa3q]\n[ro.soc.model]: [SM8750]\n");
    let props = props.to_str().unwrap();
    let rig = HostRig { image, meminfo: meminfo.to_str().unwrap().into(), root: dir.to_str().unwrap().into() };
    let start = rig.finish(Some(props), None, None).unwrap();
    assert!(start.wants_native_touch_wake());
    assert!(start.touch_sleep);
    assert!(!rig.finish(Some(props), None, Some("touch-wake-gesture=0")).unwrap().wants_native_touch_wake());
    assert!(!rig.finish(Some(props), None, Some("touch-exclusive=0")).unwrap().wants_native_touch_wake());
    assert!(!rig.finish(Some(props), None, Some("session-mode=hosted")).unwrap().wants_native_touch_wake());
    assert!(!rig
        .finish(None, Some("galaxy-s25-ultra"), Some("touch-wake-gesture=1"))
        .unwrap()
        .wants_native_touch_wake());
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn s24_motion_coalesce_is_scoped_and_can_be_disabled() {
    let dir = testdir("s24-motion-coalesce");
    let image = image_set(&dir, "host-image");
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    9000000 kB\n");
    let rig = HostRig { image, meminfo: meminfo.to_str().unwrap().into(), root: dir.to_str().unwrap().into() };
    for model in ["SM-S928B", "SM-S928U"] {
        let props = host_props(&dir, model, model, "SM8650");
        let detected = rig.finish(Some(&props), None, None).unwrap();
        assert!(detected.s24_motion_coalesce());
        assert_eq!(detected.s24_motion_stability(), model == "SM-S928B");
        assert!(!rig.finish(Some(&props), None, Some("s24-motion-coalesce=0")).unwrap().s24_motion_coalesce());
    }
    assert!(!rig.finish(None, Some("galaxy-s24-ultra"), None).unwrap().s24_motion_stability());
    // Neither a related variant nor forcing the same host profile is sufficient.
    let props = host_props(&dir, "u1", "SM-S928U1", "SM8650");
    assert!(!rig.finish(Some(&props), Some("galaxy-s24-ultra"), None).unwrap().s24_motion_stability());
    assert!(!rig
        .finish(Some(&props), Some("galaxy-s24-ultra"), Some("s24-motion-coalesce=1"))
        .unwrap()
        .s24_motion_coalesce());
}

#[test]
fn s24_takeover_defaults_do_not_disable_the_camera_daemon() {
    let dir = testdir("s24-torch-default");
    let image = image_set(&dir, "host-image");
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    9000000 kB\n");
    let rig = HostRig { image, meminfo: meminfo.to_str().unwrap().into(), root: dir.to_str().unwrap().into() };
    let props = host_props(&dir, "s24u", "SM-S928B", "SM8650");
    let cfg = rig.finish(Some(&props), None, Some("display=drm")).unwrap();
    assert!(!cfg.boot_args.contains("com.apple.cameracaptured"));
    fs::remove_dir_all(dir).ok();
}

#[test]
fn additive_job_disable_preserves_existing_labels_and_explicit_enable() {
    let patch = |s: &str, size| {
        let mut args = s.to_owned();
        let added = disable_job_boot_arg(&mut args, size, "com.apple.gpsd");
        (args, added)
    };
    let label = "com.apple.gpsd";
    let existing = "-v oneios-disable-jobs-add=one,two debug=0x8";
    assert_eq!(
        patch(existing, BOOT_ARGS_SIZE),
        (format!("-v oneios-disable-jobs-add=one,two,{label} debug=0x8"), true)
    );
    assert_eq!(patch("-v", BOOT_ARGS_SIZE), (format!("-v oneios-disable-jobs-add={label}"), true));
    for unchanged in [
        format!("-v oneios-disable-jobs-add=one,{label}"),
        format!("{existing} oneios-enable-jobs=com.apple.analyticsd,{label}"),
        "-v oneios-disable-jobs-add=-".into(),
        format!("-v oneios-disable-jobs-add={}", "x".repeat(500)),
    ] {
        assert_eq!(patch(&unchanged, BOOT_ARGS_SIZE), (unchanged, false));
    }
    let boundary = existing.len() + label.len() + 1;
    assert_eq!(patch(existing, boundary), (existing.into(), false));
    assert!(patch(existing, boundary + 1).1);
}

#[test]
fn s25_plus_gpsd_workaround_is_scoped_and_reversible() {
    let dir = testdir("s25-plus-gpsd");
    let image = image_set(&dir, "host-image");
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    9000000 kB\n");
    let rig = HostRig { image, meminfo: meminfo.to_str().unwrap().into(), root: dir.to_str().unwrap().into() };
    let props = host_props(&dir, "s25p", "SM-S936B", "SM8750");
    let mut cfg = rig.finish(Some(&props), None, None).unwrap();
    let before = cfg.boot_args.clone();
    assert!(!cfg.apply_s25_plus_gpsd_workaround(Some("24A446"), BOOT_ARGS_SIZE));
    assert!(!cfg.apply_s25_plus_gpsd_workaround(None, BOOT_ARGS_SIZE));
    assert_eq!(cfg.boot_args, before);
    assert!(cfg.apply_s25_plus_gpsd_workaround(Some("24B156"), BOOT_ARGS_SIZE));
    assert!(cfg.boot_args.contains("com.apple.intelligenceplatformd,com.apple.gpsd "));
    assert!(!cfg.apply_s25_plus_gpsd_workaround(Some("24B156"), BOOT_ARGS_SIZE));

    let rollback = "boot-args-add=oneios-enable-jobs=com.apple.analyticsd,com.apple.gpsd";
    let mut cfg = rig.finish(Some(&props), None, Some(rollback)).unwrap();
    let before = cfg.boot_args.clone();
    assert!(!cfg.apply_s25_plus_gpsd_workaround(Some("24B156"), BOOT_ARGS_SIZE));
    assert_eq!(cfg.boot_args, before);

    for (name, model) in [("s25", "SM-S931B"), ("s25u", "SM-S938B"), ("soc-only", "")] {
        let other = host_props(&dir, name, model, "SM8750");
        let mut cfg = rig.finish(Some(&other), Some("galaxy-s25-plus"), None).unwrap();
        assert!(!cfg.apply_s25_plus_gpsd_workaround(Some("24B156"), BOOT_ARGS_SIZE));
    }
    // Matched S24 Ultra and S25 Ultra also suppress gpsd's 24B156 SIGABRT loop, reversible via oneios-enable-jobs.
    for (name, model, soc) in [("s24u", "SM-S928B", "SM8650"), ("s25u", "SM-S938B", "SM8750")] {
        let props = host_props(&dir, name, model, soc);
        let mut cfg = rig.finish(Some(&props), None, None).unwrap();
        assert!(cfg.apply_s25_plus_gpsd_workaround(Some("24B156"), BOOT_ARGS_SIZE));
        assert!(cfg.boot_args.contains("com.apple.gpsd"));
        let mut cfg_enabled = rig.finish(Some(&props), None, Some(rollback)).unwrap();
        assert!(!cfg_enabled.apply_s25_plus_gpsd_workaround(Some("24B156"), BOOT_ARGS_SIZE));
    }
    fs::remove_dir_all(dir).ok();
}

#[test]
fn a55_serial_follows_host_image_and_cli_precedence() {
    let dir = testdir("a55-serial");
    let image = image_set(&dir, "image");
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal: 11746000 kB\nMemAvailable: 9000000 kB\n");
    let rig = HostRig { image: image.clone(), meminfo: meminfo.display().to_string(), root: dir.display().to_string() };
    let props = host_props(&dir, "a55", "SM-A556E", "s5e8845");
    assert_eq!(rig.finish(Some(&props), None, None).unwrap().ios16_serial, "ONEIOS16A55");
    write(PathBuf::from(&image).join("xnuhost.conf"), "ios16-serial=IMAGETEST16\n");
    assert_eq!(rig.finish(Some(&props), None, None).unwrap().ios16_serial, "IMAGETEST16");
    assert_eq!(rig.finish(Some(&props), None, Some("ios16-serial=CLITEST16")).unwrap().ios16_serial, "CLITEST16");
    fs::remove_dir_all(dir).ok();
}

#[test]
fn host_device() {
    let dir = testdir("host");
    let image = image_set(&dir, "host-image");
    let root = dir.join("host-root");
    fs::create_dir_all(&root).unwrap();
    let meminfo = dir.join("host-meminfo"); // a fixed MemAvailable: two finishes agree
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    9000000 kB\n");
    let rig = HostRig {
        image: image.clone(),
        meminfo: meminfo.to_str().unwrap().into(),
        root: root.to_str().unwrap().into(),
    };
    let find = |name| bhw::host_find(name).map(Host);

    // Today's defaults: detection off.
    let off = rig.finish(None, Some("none"), None).unwrap();
    assert!(off.host.is_none() && off.host_line == "host: detection off (host-device=none): today's defaults");
    assert!(off.gpu == Gpu::Auto && off.hw == HwSettings::default());
    let off = host_clear(off);
    // The S24 Ultra (the home device): Boot 15k/15l stable defaults (S Pen, hardware codecs, takeover session,
    // display-ack=send, gpu-level=hold, anim/UI holds, sensors-hz=20, 2048M reserve, thermal uclamp cap + dwell,
    // 0115/0117/0122/0125/prox/baro boot-args, and Boot11 CPU placement env); an unknown phone: byte for byte today's config.
    let mut s24 = off.clone();
    s24.pen = Pen::Auto;
    s24.encoder = Encoder::Auto;
    s24.session_mode = SessionMode::Takeover;
    s24.touch_exclusive = true;
    s24.display_ack_send = true;
    s24.gpu_level = GpuLevel::Hold;
    s24.gpu_anim_hold_ms = 1200;
    s24.cpu_ui_hold_ms = 250;
    s24.sensors_hz = 20;
    s24.ram_session_reserve = 2048 << 20;
    s24.thermal_cap_uclamp_max = Some(640);
    s24.thermal_cap_dwell_ms = 30_000;
    s24.boot_args = format!(
        "{} oneios-cpufreq-classes=0x3c8 oneios-malloc-reclaim=backboardd,SpringBoard oneios-icons-generation=8 \
         oneios-disable-jobs-add=com.apple.PerfPowerServices,com.apple.mediaanalysisd,com.apple.mediaanalysisd.service,\
         com.apple.intelligenceflowd,com.apple.intelligenceplatformd oneios-airfair-deadline=1 oneios-gpu-role=1 \
         oneios-screenrec=1 oneios-prewarm=1 oneios-prewarm-archive=1 oneios-prox=1 oneios-baro=1 oneios-fault-around=8",
        off.boot_args
    );
    let props = host_props(&dir, "s24u", "SM-S928B", "SM8650");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.host == find("galaxy-s24-ultra"));
    assert!(c.ram_fit < off.ram_fit);
    s24.ram_fit = c.ram_fit;
    assert!(c.host_line.contains(
        "host: galaxy-s24-ultra (Galaxy S24 Ultra (SM-S928, SM8650)), matched by ro.product.model=SM-S928B; read: "
    ));
    assert!(
        c.host_line.contains(
            "; defaults: pen=auto, encoder=auto, session-mode=takeover, display-ack=send, gpu-level=hold, \
             gpu-anim-hold-ms=1200, cpu-ui-hold-ms=250, sensors-hz=20, ram-session-reserve=2048M, \
             thermal-cap-uclamp-max=640, thermal-cap-dwell-ms=30000, boot-args-add=oneios-cpufreq-classes=0x3c8"
        ),
        "{}",
        c.host_line
    );
    assert_eq!(host_clear(c), s24);
    let c = rig.finish(Some(&props), Some("galaxy-s24-ultra"), None).unwrap();
    assert!(c.host_line.contains("host-device=galaxy-s24-ultra (forced)"));
    assert_eq!(host_clear(c), s24);
    // The command line still wins over the table: pen=off, encoder=off, session-mode=hosted, thermal/gpu/sensors overrides are kept.
    let c = rig.finish(Some(&props), None, Some("pen=off")).unwrap();
    assert!(c.pen == Pen::Off && c.encoder == Encoder::Auto, "{}", c.host_line);
    assert!(c.host_line.contains("pen=auto not taken (the command line or the image set gives it)"), "{}", c.host_line);
    let c = rig.finish(Some(&props), None, Some("thermal-cap-uclamp-max=512")).unwrap();
    assert_eq!(c.thermal_cap_uclamp_max, Some(512));
    assert!(
        c.host_line.contains("thermal-cap-uclamp-max=640 not taken (the command line or the image set gives it)"),
        "{}",
        c.host_line
    );
    let c = rig.finish(Some(&props), None, Some("session-mode=hosted")).unwrap();
    assert!(c.session_mode == SessionMode::Hosted && !c.touch_exclusive, "{}", c.host_line);
    assert_eq!((c.gpu_level, c.gpu_anim_hold_ms, c.cpu_ui_hold_ms), (GpuLevel::Hold, 1200, 250));
    assert!(
        c.host_line.contains("session-mode=takeover not taken (the command line or the image set gives it)"),
        "{}",
        c.host_line
    );
    let c = rig.finish(Some(&props), None, Some("cpu-fast-first=0")).unwrap();
    assert_eq!(c.cpu_fast_first, Some(false));
    let c = rig.finish(Some(&props), None, Some("cpu-pin-core-ctl=0")).unwrap();
    assert_eq!(c.cpu_pin_core_ctl, Some(false));
    let props = host_props(&dir, "pixel", "Pixel 11 Pro", "Tensor G5");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.host.is_none());
    assert!(c.host_line.contains("host: unknown phone (read: ro.product.model=Pixel 11 Pro ro.product.device=(none) "));
    assert!(c.host_line.contains("ro.soc.model=Tensor G5 ro.soc.manufacturer=QTI): today's defaults, hw-backend-haptics=treble, hw-backend-fallback=1 (host-device=NAME forces one of galaxy-s24-ultra, "));
    assert_eq!(c.hw.choose(Bridge::Haptics, Backend::Unset).0, Backend::Treble);
    assert!(c.hw.fallback_allowed());
    assert_eq!(c.hw.choose(Bridge::Backlight, Backend::Unset).0, Backend::Samsung);
    let mut c = host_clear(c);
    c.hw = HwSettings::default();
    assert_eq!(c, off);
    // Explicit hw-backend=samsung or hw-backend-haptics=samsung overrides the unknown-phone Treble haptics default.
    let c_sam = rig.finish(Some(&props), None, Some("hw-backend=samsung")).unwrap();
    assert_eq!(c_sam.hw.choose(Bridge::Haptics, Backend::Unset).0, Backend::Samsung);
    assert!(!c_sam.hw.fallback_allowed());
    let c_hsam = rig.finish(Some(&props), None, Some("hw-backend-haptics=samsung")).unwrap();
    assert_eq!(c_hsam.hw.choose(Bridge::Haptics, Backend::Unset).0, Backend::Samsung);
    assert!(!c_hsam.hw.fallback_allowed());
    // No property area at all (this PC: no bionic, no file) is an unknown phone too. Not on a bionic build: that reads
    // the property area (qemu-user's has none of a phone's).
    if cfg!(not(target_os = "android")) {
        let c = rig.finish(None, None, None).unwrap();
        assert!(c.host.is_none() && c.host_line.contains("unknown phone (read: no property area)"));
        assert_eq!(host_clear(c), off);
    }
    // The S25 Ultra: 1440x3120@120 panel fallback, a 1179x2556 @3x frame (subtype 2556, corner-radius 19) at 60 Hz, built-in side keys, deferred libmalloc reclaim, background job
    // disables, S Pen, hardware encoder, and SoC thermal + Oryon CPU placement environment defaults (set by the
    // session, not here).
    let props = host_props(&dir, "s25u", "SM-S938B", "SM8750");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.host == find("galaxy-s25-ultra"));
    assert_eq!(c.panel_fallback, Some(PanelMode { width: 1440, height: 3120, hz: 120 }));
    assert_eq!((c.width, c.height, c.scale, c.hz), (1179, 2556, 3, 60));
    assert_eq!((c.artwork_subtype, c.corner_radius), (2556, 19));
    assert_eq!(c.pen, Pen::Auto);
    assert_eq!(c.encoder, Encoder::Auto);
    assert_eq!(c.session_mode, SessionMode::Takeover);
    assert!(c.touch_exclusive);
    assert!(c.display_ack_send && c.gpu_level == GpuLevel::Deadline);
    assert_eq!((c.gpu_anim_hold_ms, c.cpu_ui_hold_ms, c.sensors_hz), (0, 250, 20));
    assert_eq!(c.ram_session_reserve, 2048 << 20);
    assert_eq!((c.thermal_cap_uclamp_max, c.thermal_cap_dwell_ms), (Some(320), 120_000));
    assert!(c.clocks_top_oneui);
    assert!(
        c.boot_args.contains("oneios-hid-buttons-builtin=1")
            && c.boot_args.contains("oneios-button-haptics=1")
            && c.boot_args.contains("oneios-malloc-reclaim=backboardd,SpringBoard")
            && c.boot_args.contains("oneios-disable-jobs-add=com.apple.mediaanalysisd,")
    );
    assert!(
        c.host_line.contains(
            "; defaults: panel-fallback=1440x3120@120, width=1179, height=2556, scale=3, artwork-subtype=2556, corner-radius=19, hz=60, boot-args-add=oneios-hid-buttons-builtin=1 oneios-button-haptics=1 oneios-malloc-reclaim=backboardd,SpringBoard"
        ) && c.host_line.contains("thermal-cap-uclamp-max=320, thermal-cap-dwell-ms=120000, clocks-top=oneui, ONEIOS_THERMAL_SOC_TRIPS=1, ONEIOS_THERMAL_SOC_SAMPLES=3, ONEIOS_THERMAL_SKIN=39,42,44,46,47"),
        "{}",
        c.host_line
    );
    // Switches UI presets on S25 Ultra: display-resolution=native + display-hz=120 opt into full panel resolution & 120 Hz while keeping corner-radius=19.
    let native120 = rig.finish_sets(Some(&props), None, &["display-resolution=native", "display-hz=120"]).unwrap();
    assert_eq!((native120.width, native120.height, native120.scale, native120.hz), (0, 0, 3, 120));
    assert_eq!((native120.artwork_subtype, native120.corner_radius), (0, 19));
    // Explicit hz= still overrides display-hz=, and display-resolution=balanced works on any phone (e.g. S24 Ultra).
    let explicit_hz = rig.finish_sets(Some(&props), None, &["display-hz=120", "hz=90"]).unwrap();
    assert_eq!(explicit_hz.hz, 90);
    let s24_props = host_props(&dir, "s24u-bal", "SM-S928B", "SM8650");
    let s24_bal = rig.finish_sets(Some(&s24_props), None, &["display-resolution=balanced", "display-hz=60"]).unwrap();
    assert_eq!(
        (s24_bal.width, s24_bal.height, s24_bal.scale, s24_bal.artwork_subtype, s24_bal.hz),
        (1179, 2556, 3, 2556, 60)
    );
    assert!(std::env::var_os("ONEIOS_THERMAL_SOC_TRIPS").is_none());
    assert!(std::env::var_os("ONEIOS_CPU_FAST_FIRST").is_none());
    let mut c = host_clear(c);
    c.panel_fallback = None;
    (c.width, c.height, c.scale, c.hz) = (off.width, off.height, off.scale, off.hz);
    (c.artwork_subtype, c.corner_radius) = (off.artwork_subtype, off.corner_radius);
    c.pen = Pen::Off;
    c.encoder = Encoder::Off;
    c.session_mode = SessionMode::Hosted;
    c.touch_exclusive = false;
    c.display_ack_send = false;
    c.gpu_level = GpuLevel::Deadline;
    c.gpu_anim_hold_ms = 0;
    c.cpu_ui_hold_ms = 0;
    c.sensors_hz = 50;
    c.ram_session_reserve = off.ram_session_reserve;
    c.ram_fit = off.ram_fit;
    c.thermal_cap_uclamp_max = None;
    c.clocks_top_oneui = false;
    c.thermal_cap_dwell_ms = 0;
    c.boot_args = off.boot_args.clone();
    assert_eq!(c, off);
    // The S25: 1080x2340 panel fallback, corner-radius=34, built-in side keys, treble thermal SKIN with fallback,
    // takeover session default, flagship thermal/efficiency defaults, and SM8750 CPU placement env defaults.
    let props = host_props(&dir, "s25", "SM-S931B", "SM8750");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.host == find("galaxy-s25") && c.panel_fallback == Some(PanelMode { width: 1080, height: 2340, hz: 120 }));
    assert_eq!(c.corner_radius, 34);
    assert_eq!(c.encoder, Encoder::Auto);
    assert_eq!(c.session_mode, SessionMode::Takeover);
    assert!(c.touch_exclusive);
    assert!(c.clocks_top_oneui && c.gpu_level == GpuLevel::Deadline);
    assert_eq!((c.gpu_anim_hold_ms, c.cpu_ui_hold_ms), (400, 100));
    assert_eq!((c.thermal_cap_uclamp_max, c.thermal_cap_dwell_ms), (Some(320), 60_000));
    assert!(c.boot_args.contains("oneios-hid-buttons-builtin=1") && c.boot_args.contains("oneios-button-haptics=1"));
    assert!(c.boot_args.contains("oneios-malloc-reclaim=backboardd,SpringBoard"));
    assert!(c.hw.choose(Bridge::Thermal, Backend::Unset).0 == Backend::Treble && c.hw.fallback_allowed());
    assert!(
        c.host_line.contains("; defaults: panel-fallback=1080x2340@120, corner-radius=34, boot-args-add=")
            && c.host_line
                .contains("thermal-cap-uclamp-max=320, thermal-cap-dwell-ms=60000, ONEIOS_THERMAL_SOC_TRIPS=1")
            && c.host_line.contains("ONEIOS_THERMAL_SKIN=39,42,44,46,47"),
        "{}",
        c.host_line
    );
    let read_panel = PanelMode { width: 1440, height: 3120, hz: 120 };
    assert!(c.display_mode(Some(&read_panel)).width == 1440 && c.display_mode(None).width == 1080);
    let c2 = rig.finish(Some(&props), None, Some("panel-fallback=1260x2800")).unwrap();
    assert!(
        c2.panel_fallback.unwrap().width == 1260 && c2.host_line.contains("panel-fallback=1080x2340@120 not taken")
    );
    // The safer device default must not override existing workload-specific settings.
    let override_cfg = rig
        .finish_sets(
            Some(&props),
            None,
            &[
                "clocks-top=hardware",
                "gpu-level=hold",
                "gpu-anim-hold-ms=1200",
                "cpu-ui-hold-ms=250",
                "thermal-cap-uclamp-max=448",
                "thermal-cap-dwell-ms=120000",
            ],
        )
        .unwrap();
    assert!(!override_cfg.clocks_top_oneui && override_cfg.gpu_level == GpuLevel::Hold);
    assert_eq!((override_cfg.gpu_anim_hold_ms, override_cfg.cpu_ui_hold_ms), (1200, 250));
    assert_eq!((override_cfg.thermal_cap_uclamp_max, override_cfg.thermal_cap_dwell_ms), (Some(448), 120_000));
    assert_eq!(c.display_mode(None), override_cfg.display_mode(None));
    let mut c = host_clear(c);
    c.panel_fallback = None;
    c.corner_radius = 0;
    c.encoder = Encoder::Off;
    c.session_mode = SessionMode::Hosted;
    c.touch_exclusive = false;
    c.display_ack_send = false;
    c.gpu_level = GpuLevel::Deadline;
    c.gpu_anim_hold_ms = 0;
    c.cpu_ui_hold_ms = 0;
    c.sensors_hz = 50;
    c.ram_session_reserve = off.ram_session_reserve;
    c.ram_fit = off.ram_fit;
    c.clocks_top_oneui = false;
    c.thermal_cap_uclamp_max = None;
    c.thermal_cap_dwell_ms = 0;
    c.boot_args = off.boot_args.clone();
    c.hw = HwSettings::default();
    assert_eq!(c, off);
    // The S26 Ultra: takeover session + flagship thermal/efficiency defaults + brightness cap, audio probe prefill, CPU env.
    let props = host_props(&dir, "s26u", "SM-S948B", "SM8850");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.host == find("galaxy-s26-ultra") && c.host_line.contains("matched by ro.product.model=SM-S948B"));
    assert_eq!(c.encoder, Encoder::Auto);
    assert_eq!(c.session_mode, SessionMode::Takeover);
    assert!(c.touch_exclusive);
    assert_eq!((c.thermal_cap_uclamp_max, c.thermal_cap_dwell_ms, c.sensors_hz), (Some(448), 120_000, 20));
    // hz=60 and One UI's CPU ceilings (YMGPwcca/OneiOS integration/sm8850-upstream, the SM-S948B sessions of 2026-12-07).
    assert!(c.hz == 60 && c.clocks_top_oneui);
    assert_eq!(c.gpu_level, GpuLevel::Deadline);
    assert!(c.s26_gpu_refresh_budget && c.s26_gpu_blob_prep);
    let fallback = rig
        .finish_sets(Some(&props), None, &["gpu-level=hold", "s26-gpu-refresh-budget=0", "s26-gpu-blob-prep=0"])
        .unwrap();
    assert_eq!(fallback.gpu_level, GpuLevel::Hold);
    assert!(!fallback.s26_gpu_refresh_budget && !fallback.s26_gpu_blob_prep);
    assert!(
        c.host_line.contains("thermal-cap-uclamp-max=448, thermal-cap-dwell-ms=120000, hz=60, clocks-top=oneui")
            && c.host_line.contains("ONEIOS_BRIGHT_MAX=2300, ONEIOS_AUDIO_PROBE_PREFILL=1, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1"),
        "{}",
        c.host_line
    );
    let mut c = host_clear(c);
    c.encoder = Encoder::Off;
    c.session_mode = SessionMode::Hosted;
    c.touch_exclusive = false;
    c.display_ack_send = false;
    c.gpu_level = GpuLevel::Deadline;
    c.s26_gpu_refresh_budget = false;
    c.s26_gpu_blob_prep = false;
    c.gpu_anim_hold_ms = 0;
    c.cpu_ui_hold_ms = 0;
    c.sensors_hz = 50;
    c.ram_session_reserve = off.ram_session_reserve;
    c.ram_fit = off.ram_fit;
    c.hz = off.hz;
    c.clocks_top_oneui = false;
    c.thermal_cap_uclamp_max = None;
    c.thermal_cap_dwell_ms = 0;
    c.boot_args = off.boot_args.clone();
    assert_eq!(c, off);
    // The base S26 (Snapdragon m1q / SC-51G and Exynos m1s / s5e9965; burugou05-wq/OneiOS e85405f1 + community S26 defaults).
    let props = host_props(&dir, "s26", "SC-51G", "SM8850");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.host == find("galaxy-s26") && c.panel_fallback == Some(PanelMode { width: 1080, height: 2340, hz: 120 }));
    assert!(!c.s26_gpu_refresh_budget && !c.s26_gpu_blob_prep);
    assert_eq!((c.width, c.height, c.scale, c.hz), (1179, 2556, 3, 120));
    assert_eq!((c.artwork_subtype, c.corner_radius), (2556, 39));
    assert_eq!(c.session_mode, SessionMode::Takeover);
    assert!(c.touch_exclusive && c.display_ack_send && c.brightness_hold_off);
    assert_eq!(c.cpu_pin, CpuPin::On);
    assert_eq!(c.memory_class, MemoryClass::Auto);
    assert_eq!(c.ram_session_reserve, 2048 << 20);
    assert_eq!(c.task_trim_idle, 20);
    assert_eq!(c.hw.choose(Bridge::Haptics, Backend::Unset).0, Backend::Treble);
    assert!(!c.hw.fallback_allowed());
    assert_eq!((c.wifi_cell_if_no_wifi, c.cell_iradio), (Some(true), Some(true)));
    assert_eq!(c.gpu_level, GpuLevel::Deadline);
    assert_eq!((c.gpu_anim_hold_ms, c.cpu_ui_hold_ms, c.sensors_hz), (400, 100, 20));
    assert_eq!((c.thermal_cap_uclamp_max, c.thermal_cap_dwell_ms), (Some(320), 60_000));
    assert!(!c.clocks_top_oneui);
    assert!(
        c.boot_args.contains("com.apple.biomed,com.apple.modelcatalogd,com.apple.analyticsd,")
            && c.boot_args.contains("com.apple.spotlightknowledged.updater,com.apple.tipsd,")
            && c.boot_args.contains("oneios-fault-around=8")
    );
    assert!(
        c.host_line.contains("; defaults: panel-fallback=1080x2340@120, width=1179, height=2556, scale=3, hz=120, artwork-subtype=2556, corner-radius=39, encoder=auto, session-mode=takeover")
            && c.host_line.contains("hw-backend-haptics=treble, wifi-cell-if-no-wifi=1, cell-iradio=1, gpu-level=deadline, gpu-anim-hold-ms=400, cpu-ui-hold-ms=100, sensors-hz=20, thermal-cap-uclamp-max=320, thermal-cap-dwell-ms=60000")
            && c.host_line.contains("ONEIOS_BRIGHT_MAX=2300, ONEIOS_THERMAL_SOC_TRIPS=1, ONEIOS_THERMAL_SOC_SAMPLES=3, ONEIOS_CPU_FAST_FIRST=1, ONEIOS_CPU_PIN_CORE_CTL=1"),
        "{}",
        c.host_line
    );
    // CLI overrides win cleanly over S26 defaults.
    let c_over = rig.finish(Some(&props), None, Some("task-trim-idle=60")).unwrap();
    assert_eq!(c_over.task_trim_idle, 60);
    let c_over = rig.finish(Some(&props), None, Some("brightness-hold-off=0")).unwrap();
    assert!(!c_over.brightness_hold_off);
    let c_over = rig.finish(Some(&props), None, Some("memory-class=off")).unwrap();
    assert_eq!(c_over.memory_class, MemoryClass::Off);
    let c_over = rig.finish(Some(&props), None, Some("cell-iradio=0")).unwrap();
    assert_eq!(c_over.cell_iradio, Some(false));
    let props = host_props(&dir, "s26e", "SM-S942B", "s5e9965");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(
        c.host == find("galaxy-s26-exynos")
            && c.gpu == Gpu::TwoD
            && c.panel_fallback == Some(PanelMode { width: 1080, height: 2340, hz: 120 })
            && c.hw.choose(Bridge::Haptics, Backend::Unset).0 == Backend::Treble
            && c.hw.fallback_allowed()
            && c.session_mode == SessionMode::Hosted
            && !c.touch_exclusive
            && c.host_line.contains("ONEIOS_CPU_FAST_FIRST=1")
            && !c.host_line.contains("ONEIOS_CPU_PIN_CORE_CTL=1")
    );
    // The A56: gpu=auto (its amdgpu renderer when the gpuaddon has the plug-in and the self-test passes, else 2D;
    // gpu=2d before 2026-11-24), under the command line and the image set.
    let props = host_props(&dir, "a56", "SM-A566E", "s5e8855");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.host == find("galaxy-a56") && c.gpu == Gpu::Auto);
    assert!(c.host_line.contains("; defaults: gpu=auto") && !c.host_line.contains("not taken"));
    // gpu-node=: the amdgpu render node, "" (renderD128) unless the image set or the command line names one
    assert!(c.gpu_node.is_empty());
    write(format!("{image}/xnuhost.conf"), "gpu-node=/dev/dri/renderD129\n");
    assert_eq!(rig.finish(Some(&props), None, None).unwrap().gpu_node, "/dev/dri/renderD129");
    assert_eq!(rig.finish(Some(&props), None, Some("gpu-node=/x")).unwrap().gpu_node, "/x");
    fs::remove_file(format!("{image}/xnuhost.conf")).unwrap();
    let c = rig.finish(Some(&props), None, None).unwrap();
    // and (2026-11-24, the fork's c83b9ca and e8747cc) the guest frame 720x1560 @2x at 60 Hz, the 4 s graceful return
    // (kernel 0106), haptics on the vibrator HAL with the evdev search behind it
    assert!(c.width == 720 && c.height == 1560 && c.scale == 2 && c.hz == 60 && c.return_graceful_ms == 4000);
    assert!(
        c.display_mode(Some(&PanelMode { width: 1080, height: 2340, hz: 120 }))
            == PanelMode { width: 720, height: 1560, hz: 60 }
    );
    assert!(c.hw.choose(Bridge::Haptics, Backend::Unset).0 == Backend::Treble && c.hw.fallback_allowed());
    assert!(c.host_line.contains(
        "width=720, height=1560, scale=2, hz=60, return-graceful-ms=4000, astc=0, hw-backend-haptics=treble"
    ));
    assert!(!c.astc); // the A56 keeps its device tree without ASTC (2026-11-25)
    assert!(rig.finish(Some(&props), None, Some("astc=1")).unwrap().astc);
    // the frame is one setting: an image set made at the panel's scale (roottweak writes scale=3) gets the frame and @2x;
    // an image set or a command line that gives a width or a height keeps its own frame and scale
    let conf = format!("{image}/xnuhost.conf");
    write(&conf, "scale=3\n");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.width == 720 && c.height == 1560 && c.scale == 2 && !c.host_line.contains("scale=2 not taken"));
    write(&conf, "scale=3\nwidth=1080\nheight=2340\nhz=120\nreturn-graceful-ms=0\n");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.width == 1080 && c.height == 2340 && c.scale == 3 && c.hz == 120 && c.return_graceful_ms == 0);
    assert!(c.host_line.contains("width=720 not taken") && c.host_line.contains("scale=2 not taken"));
    assert!(c.host_line.contains("hz=60 not taken") && c.host_line.contains("return-graceful-ms=4000 not taken"));
    fs::remove_file(&conf).unwrap();
    let c = rig.finish(Some(&props), None, Some("scale=3")).unwrap();
    assert!(c.width == 720 && c.scale == 3 && c.host_line.contains("scale=2 not taken"));
    let c = rig.finish(Some(&props), None, Some("height=2340")).unwrap();
    assert!(c.width == 0 && c.height == 2340 && c.scale == 3);
    let c = rig.finish(Some(&props), None, Some("gpu=2d")).unwrap();
    assert!(
        c.gpu == Gpu::TwoD && c.host_line.contains("gpu=auto not taken (the command line or the image set gives it)")
    );
    assert_eq!(rig.finish(Some(&props), Some("none"), None).unwrap().gpu, Gpu::Auto);
    let c = rig.finish(Some(&props), Some("NONE"), None).unwrap();
    assert!(c.host.is_none() && c.gpu == Gpu::Auto);
    let conf = format!("{image}/xnuhost.conf");
    write(&conf, "gpu=3d\n");
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.gpu == Gpu::ThreeD && c.host_line.contains("gpu=auto not taken"));
    assert_eq!(rig.finish(Some(&props), None, Some("gpu=2d")).unwrap().gpu, Gpu::TwoD); // the command line over the image set
    write(&conf, "host-device=none\n"); // the image set may turn it off
    let c = rig.finish(Some(&props), None, None).unwrap();
    assert!(c.host.is_none() && c.gpu == Gpu::Auto);
    assert!(rig.finish(Some(&props), Some("auto"), None).unwrap().host == find("galaxy-a56")); // and the command line on
    fs::remove_file(&conf).unwrap();
    // Forced: a name wins over the phone's properties; a name that is not in the table is refused, and so is a
    // property file that cannot be read.
    let props = host_props(&dir, "s24u", "SM-S928B", "SM8650");
    let c = rig.finish(Some(&props), Some("galaxy-a56"), None).unwrap();
    assert!(c.host == find("galaxy-a56") && c.gpu == Gpu::Auto);
    assert!(c.host_line.contains("host-device=galaxy-a56 (forced); read: ro.product.model=SM-S928B"));
    assert!(rig.finish(Some(&props), Some("pixel-11"), None).is_err());
    let mut c = Config::new();
    assert!(c.set("host-device", "pixel-11").is_err() && c.set("host-device", "galaxy-s26-ultra").is_ok());
    assert!(c.set("host-device", "auto").is_ok() && c.set("host-device", "none").is_ok());
    let missing = dir.join("no-such.props");
    assert!(rig.finish(Some(missing.to_str().unwrap()), None, None).is_err());
    // Every entry of the table: forced, it finishes, and each of its xnuhost defaults is what the finished config holds.
    for entry in bhw::host_table() {
        let c = rig.finish(None, Some(entry.name), None).unwrap();
        assert!(c.host == Some(Host(entry)));
        // the row's hw-backend settings together (one row may give several: galaxy-a56 haptics and the fallback)
        let mut hw = Config::new();
        for pair in entry.config.iter().filter(|p| p.starts_with("hw-backend")) {
            let (key, value) = pair.split_once('=').expect("KEY=VALUE");
            assert!(hw.set(key, value).is_ok(), "{pair}");
        }
        hw.hw.merge(&off.hw);
        for pair in entry.config {
            let (key, value) = pair.split_once('=').expect("KEY=VALUE");
            let mut want = Config::new();
            assert!(want.set(key, value).is_ok(), "{pair}");
            match key {
                "gpu" => assert_eq!(c.gpu, want.gpu),
                "panel-fallback" => assert_eq!(c.panel_fallback, want.panel_fallback),
                "hz" => assert_eq!(c.hz, want.hz),
                "width" => assert_eq!(c.width, want.width),
                "height" => assert_eq!(c.height, want.height),
                "scale" => assert_eq!(c.scale, want.scale),
                "corner-radius" => assert_eq!(c.corner_radius, want.corner_radius),
                "artwork-subtype" => assert_eq!(c.artwork_subtype, want.artwork_subtype),
                "return-graceful-ms" => assert_eq!(c.return_graceful_ms, want.return_graceful_ms),
                "astc" => assert_eq!(c.astc, want.astc),
                "pen" => assert_eq!(c.pen, want.pen),
                "encoder" => assert_eq!(c.encoder, want.encoder),
                "session-mode" => assert_eq!(c.session_mode, want.session_mode),
                "display-ack" => assert_eq!(c.display_ack_send, want.display_ack_send),
                "cpu-pin" => assert_eq!(c.cpu_pin, want.cpu_pin),
                "brightness-hold-off" => assert_eq!(c.brightness_hold_off, want.brightness_hold_off),
                "memory-class" => assert_eq!(c.memory_class, want.memory_class),
                "task-trim-idle" => assert_eq!(c.task_trim_idle, want.task_trim_idle),
                "wifi-cell-if-no-wifi" => assert_eq!(c.wifi_cell_if_no_wifi, want.wifi_cell_if_no_wifi),
                "cell-iradio" => assert_eq!(c.cell_iradio, want.cell_iradio),
                "gpu-level" => assert_eq!(c.gpu_level, want.gpu_level),
                "gpu-anim-hold-ms" => assert_eq!(c.gpu_anim_hold_ms, want.gpu_anim_hold_ms),
                "cpu-ui-hold-ms" => assert_eq!(c.cpu_ui_hold_ms, want.cpu_ui_hold_ms),
                "sensors-hz" => assert_eq!(c.sensors_hz, want.sensors_hz),
                "thermal-cap-uclamp-max" => assert_eq!(c.thermal_cap_uclamp_max, want.thermal_cap_uclamp_max),
                "thermal-cap-dwell-ms" => assert_eq!(c.thermal_cap_dwell_ms, want.thermal_cap_dwell_ms),
                "boot-args-add" => {}
                "ram-gpu-reserve" => assert_eq!(c.ram_gpu_reserve, want.ram_gpu_reserve),
                "ram-tasks" => assert_eq!(c.ram_tasks, want.ram_tasks),
                "ram-tasks-awake" => assert_eq!(c.ram_tasks_awake, want.ram_tasks_awake),
                "ram-task-cost" => assert_eq!(c.ram_task_cost, want.ram_task_cost),
                "ram-session-reserve" => {
                    let min = if c.ram_lock || c.ram_ondemand { c.ram_unlock_below + RAM_VALVE_MARGIN } else { 0 };
                    assert_eq!(c.ram_session_reserve, want.ram_session_reserve.max(min));
                }
                "ram-heap" => assert!(c.ram_heap == want.ram_heap && !c.ram_lock && !c.ram_prefault),
                _ => assert_eq!(c.hw, hw.hw),
            }
        }
    }
    // The selftest leaves no gpu unset.
    let c = run(&["--selftest"]).unwrap();
    assert!(c.gpu == Gpu::Auto && c.host_line.is_empty());
    let _ = fs::remove_dir_all(&dir);
}

// ---- session-mode= and --host-info (docs/booter.md 2.9d) ---------------------------------------------------------------
// hosted is the default and changes nothing; takeover only in the OneOS session, only on a phone whose host-table row
// allows it (the S24 Ultra, the S26 Ultra), and it turns the native touchscreen's grab on unless touch-exclusive= was
// given; the image set's session-mode= under the command line's. And --host-info, the one line the OneOS switch reads
// before it stops anything.

/// The fork's command line on the phone whose properties are `props`, with `extra` after it, finished.
fn mode_finish(rig: &HostRig, props: &str, extra: &[&str]) -> Result<Config, ConfigError> {
    let ram_meminfo = format!("ram-meminfo={}", rig.meminfo);
    let host_props = format!("host-props={props}");
    let host_root = format!("host-root={}", rig.root);
    let mut a = vec!["--image", &rig.image, "--ram", "4G", "--set", &ram_meminfo, "--set", &host_props];
    a.extend(["--set", &host_root]);
    a.extend_from_slice(extra);
    run(&a)
}

/// --host-info's line for a phone (and a host-device=), or "refused".
fn host_info_line(rig: &HostRig, props: &str, device: Option<&str>) -> String {
    let mut a = vec!["--host-info", "--host-props", props, "--host-root", &rig.root];
    if let Some(d) = device {
        a.extend(["--host-device", d]);
    }
    let mut c = Config::new();
    match args(&mut c, &a).map(|()| c.host_info).map(|on| on.then(|| c.host_info_line())) {
        Ok(Some(Ok(line))) => line,
        _ => "refused".to_owned(),
    }
}

/// Every host row leaves room in the current kernel command line for the session's arguments and one diagnostic
/// switch. The tail mirrors the 2026-12-07 SM-S938B v0.1.64 session (issue #121). That session nearly filled the legacy
/// 1024-byte buffer; the current hosted kernel supports 4096 bytes and legacy trimming has its own tests.
#[test]
fn host_rows_leave_boot_args_room() {
    const SWITCH_ROOM: usize = 40;
    let dir = testdir("host-room");
    let image = image_set(&dir, "host-image");
    let root = dir.join("host-root");
    fs::create_dir_all(&root).unwrap();
    let meminfo = dir.join("host-meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    9000000 kB\n");
    let rig = HostRig { image, meminfo: meminfo.to_str().unwrap().into(), root: root.to_str().unwrap().into() };
    for entry in bhw::host_table() {
        let c = rig.finish(None, Some(entry.name), None).unwrap();
        let mut args = c.boot_args.clone();
        timebase_boot_arg(&mut args, BOOT_ARGS_SIZE, 19_200_000).unwrap();
        let mode = c.display_mode(None);
        display_boot_args(&mut args, BOOT_ARGS_SIZE, c.scale, mode.hz, c.display_format, c.display_ack_send).unwrap();
        add_boot_args(
            &mut args,
            BOOT_ARGS_SIZE,
            "oneios-pen=1 oneios-motion=15 oneios-als-spu=1 oneios-audio-latency=682 droidvm-vt-paravirt=1",
        )
        .unwrap();
        for daemon in ["wifip2pd", "airplayd", "cameracaptured"] {
            boot_args_hide_vmm_add(&mut args, BOOT_ARGS_SIZE, daemon).unwrap();
        }
        assert!(
            args.len() + 1 + SWITCH_ROOM < BOOT_ARGS_SIZE,
            "{}: {} of {} bytes with the session's words, under {SWITCH_ROOM} left for a test boot's switch: {args}",
            entry.name,
            args.len(),
            BOOT_ARGS_SIZE - 1
        );
    }
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn session_mode() {
    let dir = testdir("mode");
    let image = image_set(&dir, "mode-image");
    let root = dir.join("mode-root");
    fs::create_dir_all(&root).unwrap();
    let meminfo = dir.join("mode-meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    9000000 kB\n");
    let rig = HostRig {
        image: image.clone(),
        meminfo: meminfo.to_str().unwrap().into(),
        root: root.to_str().unwrap().into(),
    };
    let s24 = host_props(&dir, "mode-s24u", "SM-S928B", "SM8650");
    let s26 = host_props(&dir, "mode-s26u", "SM-S948B", "SM8850");
    let s26b = host_props(&dir, "mode-s26", "SC-51G", "SM8850");
    let s25u = host_props(&dir, "mode-s25u", "SM-S938B", "SM8750");
    let s25 = host_props(&dir, "mode-s25", "SM-S931B", "SM8750");
    let s25p = host_props(&dir, "mode-s25p", "SM-S936B", "SM8750");
    let s23 = host_props(&dir, "mode-s23", "SM-S911B", "SM8550");
    let s22 = dir.join("mode-s22-plus.props");
    write(&s22, "[ro.product.model]: [SM-S906U1]\n[ro.product.device]: [g0q]\n[ro.soc.model]: [SM8450]\n");
    let s22 = s22.to_str().unwrap();
    let a56 = host_props(&dir, "mode-a56", "SM-A566E", "s5e8855");
    let mia3 = host_props(&dir, "mode-mia3", "Mi A3", "SM6125");
    let pixel = host_props(&dir, "mode-pixel", "Pixel 11 Pro", "Tensor G5");
    let find = |name| bhw::host_find(name).map(Host);

    // The table: Snapdragon Galaxy S23/S24/S25/S26 flagships allow and default to takeover; Exynos/midrange/Treble stay false.
    for e in bhw::host_table() {
        let want_takeover = matches!(
            e.name,
            "galaxy-s24-ultra"
                | "galaxy-s25-ultra"
                | "galaxy-s25"
                | "galaxy-s25-plus"
                | "galaxy-s26-ultra"
                | "galaxy-s26"
                | "galaxy-s23"
        );
        assert_eq!(e.takeover, want_takeover, "{}", e.name);
        assert_eq!(e.config.contains(&"session-mode=takeover"), want_takeover, "{}", e.name);
    }

    // Unknown phone and non-takeover rows (A56, Mi A3): hosted is the default, and the same config as explicit hosted.
    let plain_pixel = mode_finish(&rig, &pixel, &[]).unwrap();
    assert!(plain_pixel.session_mode == SessionMode::Hosted && !plain_pixel.touch_exclusive);
    assert!(
        plain_pixel.takeover_line().is_none()
            && plain_pixel.reads_side_keys()
            && plain_pixel.exclusive_touch_text() == "off"
    );
    let mut c = mode_finish(&rig, &pixel, &["--set", "session-mode=hosted"]).unwrap();
    assert!(c.session_mode == SessionMode::Hosted && !c.touch_exclusive);
    c.given.remove("session-mode");
    assert_eq!(c, plain_pixel);
    for non_takeover in [&a56, &mia3] {
        let c = mode_finish(&rig, non_takeover, &[]).unwrap();
        assert!(c.session_mode == SessionMode::Hosted && !c.touch_exclusive && c.takeover_line().is_none());
    }
    let c = mode_finish(&rig, s22, &[]).unwrap();
    assert_eq!(c.host, find("galaxy-s22-plus"));
    assert_eq!((c.scale, c.corner_radius), (3, 34));
    assert!(c.session_mode == SessionMode::Hosted && !c.touch_exclusive);
    assert!(mode_finish(&rig, s22, &["--set", "session-mode=takeover"]).is_err());
    let mut c = Config::new();
    assert!(c.set("session-mode", "android").is_err() && c.set("session-mode", "").is_err());
    assert!(c.session_mode == SessionMode::Hosted && !c.given("session-mode"));

    // Flagship Snapdragon Galaxy rows default to takeover automatically (touchscreen grab on, side keys read).
    for (props, name) in [
        (&s24, "galaxy-s24-ultra"),
        (&s25u, "galaxy-s25-ultra"),
        (&s25, "galaxy-s25"),
        (&s25p, "galaxy-s25-plus"),
        (&s26, "galaxy-s26-ultra"),
        (&s26b, "galaxy-s26"),
        (&s23, "galaxy-s23"),
    ] {
        let c = mode_finish(&rig, props, &[]).unwrap();
        assert!(
            c.session_mode == SessionMode::Takeover && c.touch_exclusive && c.input && c.mode == Mode::Takeover,
            "{name}"
        );
        assert_eq!(c.host, find(name));
        assert!(c.reads_side_keys());
    }
    // Explicit session-mode=hosted cleanly overrides the device default back to hosted (no touchscreen grab).
    let hosted_s24 = mode_finish(&rig, &s24, &["--set", "session-mode=hosted"]).unwrap();
    assert!(hosted_s24.session_mode == SessionMode::Hosted && !hosted_s24.touch_exclusive);
    assert!(hosted_s24.takeover_line().is_none() && hosted_s24.exclusive_touch_text() == "off");
    let hosted_s25u = mode_finish(&rig, &s25u, &["--set", "session-mode=hosted"]).unwrap();
    assert!(hosted_s25u.session_mode == SessionMode::Hosted && !hosted_s25u.touch_exclusive);

    // Explicit session-mode=takeover on S24 Ultra and S26 Ultra matches default takeover lines.
    let takeover = ["--set", "session-mode=takeover"];
    let c = mode_finish(&rig, &s24, &takeover).unwrap();
    assert!(c.session_mode == SessionMode::Takeover && c.touch_exclusive && c.input && c.mode == Mode::Takeover);
    assert!(c.host == find("galaxy-s24-ultra"));
    // the side keys read, the lines of the mode
    assert!(c.reads_side_keys());
    assert_eq!(
        c.exclusive_touch_text(),
        "requested (session-mode=takeover: sec_touchscreen grab, the side keys read and never grabbed)"
    );
    assert_eq!(
        c.takeover_line().unwrap(),
        "session: Android takeover (session-mode=takeover; galaxy-s24-ultra allows it): the native touchscreen is grabbed for iOS; the side keys are read, never grabbed; Android's services stopped by the switch: takeover-stops=default; the switch's CPU cap, its stops and the way back are the OneOS fork's"
    );
    let c = mode_finish(&rig, &s26, &takeover).unwrap();
    assert!(c.touch_exclusive && c.host == find("galaxy-s26-ultra"));
    // touch-exclusive=0 given: kept off, with default takeover or before/after explicit session-mode=takeover.
    let c = mode_finish(&rig, &s24, &["--set", "touch-exclusive=0"]).unwrap();
    assert!(c.session_mode == SessionMode::Takeover && !c.touch_exclusive && c.exclusive_touch_text() == "off");
    let c = mode_finish(&rig, &s24, &["--set", "touch-exclusive=0", "--set", "session-mode=takeover"]).unwrap();
    assert!(c.session_mode == SessionMode::Takeover && !c.touch_exclusive && c.exclusive_touch_text() == "off");
    assert!(c.takeover_line().unwrap().contains("grabbed for iOS (not: touch-exclusive=0 was given); the side keys"));
    let c = mode_finish(&rig, &s24, &["--set", "session-mode=takeover", "--set", "touch-exclusive=0"]).unwrap();
    assert!(c.session_mode == SessionMode::Takeover && !c.touch_exclusive);
    // Refused: a phone whose row does not allow it, an unknown phone, detection off, explicit takeover in bench/no-input.
    let e = mode_finish(&rig, &a56, &takeover).unwrap_err();
    assert_eq!(
        e.to_string(),
        "session-mode=takeover is not supported on this phone (galaxy-a56): the host table (runtime/bridges/hw/host_device.rs) does not allow it; session-mode=hosted is the session as before"
    );
    let e = mode_finish(&rig, &mia3, &takeover).unwrap_err();
    assert!(e.to_string().contains("not supported on this phone (xiaomi-mi-a3)"));
    let e = mode_finish(&rig, &pixel, &takeover).unwrap_err();
    assert!(e.to_string().contains("not supported on this phone (no row of the host table)"));
    assert!(mode_finish(&rig, &s24, &["--set", "session-mode=takeover", "--set", "host-device=none"]).is_err());
    let forced = ["--set", "session-mode=takeover", "--set", "host-device=galaxy-s24-ultra"];
    assert!(mode_finish(&rig, &pixel, &forced).unwrap().touch_exclusive); // a forced row is that row
    let e = mode_finish(&rig, &s24, &["--set", "session-mode=takeover", "--mode", "bench"]).unwrap_err();
    assert_eq!(e.to_string(), "session-mode=takeover needs mode=takeover (the OneOS session)");
    let e = mode_finish(&rig, &s24, &["--set", "session-mode=takeover", "--no-input"]).unwrap_err();
    assert_eq!(e.to_string(), "session-mode=takeover needs input=1 (its touchscreen grab)");
    // Bench or --no-input without explicit session-mode=takeover stays hosted cleanly on takeover-default phones.
    let c = mode_finish(&rig, &s24, &["--mode", "bench"]).unwrap();
    assert!(c.session_mode == SessionMode::Hosted && !c.touch_exclusive);
    assert!(c.host_line.contains("session-mode=takeover not taken (needs mode=takeover and input=1)"));
    let c = mode_finish(&rig, &s24, &["--no-input"]).unwrap();
    assert!(c.session_mode == SessionMode::Hosted && !c.touch_exclusive);
    // hosted still refuses the grab in a session, as before session-mode existed (explicit hosted on S24, or default on Pixel).
    let e = mode_finish(&rig, &s24, &["--set", "session-mode=hosted", "--set", "touch-exclusive=1"]).unwrap_err();
    assert_eq!(
        e.to_string(),
        "touch-exclusive=1 requires session-mode=takeover, or mode=bench, display=shm, input=1, bridges=0"
    );
    let e = mode_finish(&rig, &pixel, &["--set", "touch-exclusive=1"]).unwrap_err();
    assert_eq!(
        e.to_string(),
        "touch-exclusive=1 requires session-mode=takeover, or mode=bench, display=shm, input=1, bridges=0"
    );
    // The bench preview: the grab, and the side keys left to Android.
    let bench = ["--mode", "bench", "--display", "shm", "--set", "bridges=0", "--set", "touch-exclusive=1"];
    let c = mode_finish(&rig, &s24, &bench).unwrap();
    assert!(c.touch_exclusive && !c.reads_side_keys() && c.takeover_line().is_none());
    assert_eq!(c.exclusive_touch_text(), "requested (bench+SHM sec_touchscreen grab)");

    // The image set's overlay/userland/xnuhost.conf may override session-mode= (including opting out to hosted);
    // the command line's session-mode= wins over both.
    let conf = Path::new(&image).join("overlay/userland");
    fs::create_dir_all(&conf).unwrap();
    let conf = conf.join("xnuhost.conf");
    write(&conf, "session-mode=hosted\n");
    let c = mode_finish(&rig, &s24, &[]).unwrap();
    assert!(c.session_mode == SessionMode::Hosted && !c.touch_exclusive);
    let c = mode_finish(&rig, &s24, &["--set", "session-mode=takeover"]).unwrap();
    assert!(c.session_mode == SessionMode::Takeover && c.touch_exclusive);
    write(&conf, "session-mode=takeover\n");
    let c = mode_finish(&rig, &s24, &[]).unwrap();
    assert!(c.session_mode == SessionMode::Takeover && c.touch_exclusive);
    let c = mode_finish(&rig, &s24, &["--set", "session-mode=hosted"]).unwrap();
    assert!(c.session_mode == SessionMode::Hosted && !c.touch_exclusive);
    assert!(mode_finish(&rig, &a56, &[]).is_err());
    fs::remove_file(&conf).unwrap();

    // takeover-stops=: the switch's stop list, checked here (default, none, or names of TAKEOVER_STOPPABLE, each once),
    // named in the takeover line, from the image set or the command line; hosted accepts it and does nothing with it.
    let mut c = Config::new();
    for ok in
        ["default", "none", "netd", "cameraserver,mediaextractor,mediametrics,media.tuner,perfmond,wificond,netd,media"]
    {
        assert!(c.set("takeover-stops", ok).is_ok() && c.takeover_stops == ok, "{ok}");
    }
    for bad in ["", "zygote", "netd,netd", "netd,", "vold", "surfaceflinger", "media,keystore2", "NETD"] {
        assert!(c.set("takeover-stops", bad).is_err(), "{bad}");
    }
    assert_eq!(c.takeover_stops, TAKEOVER_STOPPABLE.join(","));
    write(&conf, "session-mode=takeover\ntakeover-stops=cameraserver,netd\n");
    let c = mode_finish(&rig, &s24, &[]).unwrap();
    assert!(c
        .takeover_line()
        .unwrap()
        .contains("; Android's services stopped by the switch: takeover-stops=cameraserver,netd; "));
    let c = mode_finish(&rig, &s24, &["--set", "takeover-stops=none"]).unwrap();
    assert!(c.takeover_line().unwrap().contains("takeover-stops=none; "));
    write(&conf, "session-mode=hosted\ntakeover-stops=netd\n");
    let c = mode_finish(&rig, &s24, &[]).unwrap();
    assert!(c.session_mode == SessionMode::Hosted && c.takeover_line().is_none());
    write(&conf, "session-mode=takeover\ntakeover-stops=vold\n");
    assert!(mode_finish(&rig, &s24, &[]).is_err());

    // takeover-reclaim= and takeover-swappiness= (2026-11-23): the switch's memory steps, checked here, named in the
    // takeover line only when not the default (takeover-reclaim=1, keep); words xnuhost does not take are refused.
    let mut c = Config::new();
    assert!(c.takeover_reclaim && c.takeover_swappiness.is_none());
    assert!(!c.s25_case_cpu_cap);
    assert!(c.set("s25-case-cpu-cap", "1").is_ok() && c.s25_case_cpu_cap);
    assert!(c.set("s25-case-cpu-cap", "2").is_err());
    assert!(c.set("s25-case-cpu-cap", "0").is_ok() && !c.s25_case_cpu_cap);
    assert!(c.set("takeover-reclaim", "0").is_ok() && !c.takeover_reclaim);
    assert!(c.set("takeover-swappiness", "20").is_ok() && c.takeover_swappiness == Some(20));
    assert!(c.set("takeover-swappiness", "keep").is_ok() && c.takeover_swappiness.is_none());
    for bad in ["201", "-1", "", "low"] {
        assert!(c.set("takeover-swappiness", bad).is_err(), "{bad}");
    }
    assert!(c.set("takeover-reclaim", "2").is_err());
    write(&conf, "session-mode=takeover\ntakeover-reclaim=0\ntakeover-swappiness=10\n");
    let line = mode_finish(&rig, &s24, &[]).unwrap().takeover_line().unwrap();
    assert!(
        line.contains("takeover-stops=default; takeover-reclaim=0 (the switch drops no cache); takeover-swappiness=10 (vm.swappiness for the session, put back by the return); the switch's CPU cap"),
        "{line}"
    );
    let c = mode_finish(&rig, &s24, &["--set", "takeover-reclaim=1", "--set", "takeover-swappiness=keep"]).unwrap();
    assert!(c.takeover_line().unwrap().contains("takeover-stops=default; the switch's CPU cap"));
    write(&conf, "session-mode=takeover\ntakeover-swappiness=300\n");
    assert!(mode_finish(&rig, &s24, &[]).is_err());
    fs::remove_file(&conf).unwrap();

    // --host-info: one line, no image needed.
    assert_eq!(
        host_info_line(&rig, &s24, None),
        "host-info: device=galaxy-s24-ultra takeover=yes takeover-display=drm (matched by ro.product.model=SM-S928B)"
    );
    assert_eq!(
        host_info_line(&rig, &s26, None),
        "host-info: device=galaxy-s26-ultra takeover=yes clocks-top=oneui (matched by ro.product.model=SM-S948B)"
    );
    assert_eq!(
        host_info_line(&rig, &s25u, None),
        "host-info: device=galaxy-s25-ultra takeover=yes clocks-top=oneui (matched by ro.product.model=SM-S938B)"
    );
    assert_eq!(
        host_info_line(&rig, &s25, None),
        "host-info: device=galaxy-s25 takeover=yes clocks-top=oneui (matched by ro.product.model=SM-S931B)"
    );
    assert_eq!(
        host_info_line(&rig, &s25p, None),
        "host-info: device=galaxy-s25-plus takeover=yes (matched by ro.product.model=SM-S936B)"
    );
    assert_eq!(
        host_info_line(&rig, &s23, None),
        "host-info: device=galaxy-s23 takeover=yes (matched by ro.product.model=SM-S911B)"
    );
    assert_eq!(
        host_info_line(&rig, &a56, None),
        "host-info: device=galaxy-a56 takeover=no (matched by ro.product.model=SM-A566E)"
    );
    assert!(host_info_line(&rig, &pixel, None)
        .starts_with("host-info: device=none takeover=no (unknown phone; read: ro.product.model=Pixel 11 Pro "));
    assert!(host_info_line(&rig, &s24, Some("none"))
        .starts_with("host-info: device=none takeover=no (host-device=none: detection off; read: "));
    assert_eq!(
        host_info_line(&rig, &pixel, Some("galaxy-s26-ultra")),
        "host-info: device=galaxy-s26-ultra takeover=yes clocks-top=oneui (host-device=galaxy-s26-ultra (forced))"
    );
    assert_eq!(host_info_line(&rig, &s24, Some("pixel-11")), "refused");
    let missing = dir.join("no-such.props");
    assert_eq!(host_info_line(&rig, missing.to_str().unwrap(), None), "refused");
    let _ = fs::remove_dir_all(&dir);
}

/// The switches of docs/switches.md: each key's values, the image's xnuhost.conf (the command line wins), the line.
#[test]
fn the_switches() {
    let mut c = Config::default();
    assert!(c.switches_line().ends_with("all at their defaults"), "{}", c.switches_line());
    assert!(c.wifi_ring_wait && c.wifi_send_wait && c.wifi_buffers && c.wifi_joined_scan == WifiJoinedScan::Cache);
    assert!(c.encoder_10bit == Encoder10::Main10 && c.encoder_warmup && c.gpu_down == GpuDown::Governor);
    assert!(c.decoder == Decoder::Auto && c.decoder_codecs == 0xf);
    assert!(c.gpu_blob_entries == 65532 && c.stop_loop == StopLoop::Wait);
    assert!(!c.display_post_serial);
    assert!(!c.display_ack_send, "display-ack=done by default");
    assert!(c.timer_coalesce);
    assert!(c.memory_class == MemoryClass::Off && !c.brightness_hold_off && c.haptic_min_intensity == 0);
    for (k, v) in [
        ("wifi-ring-wait", "0"),
        ("wifi-send-wait", "0"),
        ("wifi-buffers", "0"),
        ("wifi-joined-scan", "plain"),
        ("encoder-10bit", "nv12"),
        ("encoder-warmup", "0"),
        ("decoder", "off"),
        ("decoder-codecs", "vp9,av1"),
        ("gpu-blob-entries", "16384"),
        ("gpu-down", "bottom"),
        ("gpu-kgsl-ui-rb", "1"),
        ("gpu-off-level", "0"),
        ("stop-loop", "poll"),
        ("uclamp-rule", "all"),
        ("display-post", "serial"),
        ("display-present", "window"),
        ("display-ack", "send"),
        ("timer-coalesce", "0"),
        ("astc", "0"),
        ("memory-class", "auto"),
        ("brightness-hold-off", "1"),
        ("haptic-min-intensity", "150"),
    ] {
        assert!(c.set(k, v).is_ok(), "{k}={v}");
    }
    assert!(c.display_post_serial && !c.display_present_ahb);
    assert!(c.display_ack_send);
    assert!(c.memory_class == MemoryClass::Auto && c.brightness_hold_off && c.haptic_min_intensity == 150);
    assert!(Config::default().display_present_ahb, "display-present=ahb by default");
    for (k, v) in [
        ("gpu-blob-entries", "65533"),
        ("gpu-blob-entries", "1024"),
        ("wifi-joined-scan", "on"),
        ("encoder-10bit", "10"),
        ("decoder", "on"),
        ("decoder-codecs", "vp8"),
        ("decoder-codecs", ""),
        ("gpu-down", "top"),
        ("gpu-kgsl-ui-rb", "on"),
        ("gpu-off-level", "off"),
        ("stop-loop", "sleep"),
        ("uclamp-rule", "some"),
        ("wifi-buffers", "off"),
        ("display-post", "1"),
        ("display-present", "1"),
        ("timer-coalesce", "sometimes"),
        ("display-ack", "later"),
        ("astc", "on"),
        ("memory-class", "5"),
        ("memory-class", ""),
        ("memory-class", " 6"),
        ("brightness-hold-off", "on"),
        ("clocks-top", "top"),
        ("haptic-min-intensity", "1001"),
        ("haptic-min-intensity", "-1"),
    ] {
        assert!(c.set(k, v).is_err(), "{k}={v} refused");
    }
    c.boot_args = "-v oneios-wifi-rssi=0 oneios-telemetry-jobs=1 oneios-pool-cut=0 oneios-pressure-big=0 \
                   oneios-disable-allowed=0 oneios-nested-exact=0 oneios-upgrade-flush=1 oneios-fill-fast-fault=0 \
                   oneios-audio-rt=0 oneios-audio-curve=0 oneios-codec-irq=0 oneios-idle-spares=0 oneios-bo-cache-idle=0 \
                   oneios-keep-room=0 oneios-dl-full=0 sheng-vsync-min=24 sheng-vsync-fixed=0 oneios-compile-s=0 oneios-snapshot-astc=1 \
                   oneios-camera-notify=0 oneios-m2v-shader-fix=0 oneios-dont-care=1 oneios-queue-priority=0 \
                   oneios-complete-on-post=1 oneios-audio-zero-step=12 oneios-gpu-role=1 oneios-display-trim-layers=1 \
                   oneios-screenrec=1 oneios-prewarm=1 oneios-prewarm-archive=1 oneios-client-cache=temp \
                   oneios-hid-lock-key-delay=150 oneios-awdl=0 oneios-protect-runs=1 oneios-errno-summary=1 oneios-cpu-diag=1"
        .into();
    let line = c.switches_line();
    assert!(line.contains(" wifi-joined-scan=plain ") && line.contains(" gpu-blob-entries=16384 "), "{line}");
    assert!(
        line.contains(
            " display-post=serial display-present=window display-ack=send decoder=off decoder-codecs=vp9,av1 astc=0 "
        ),
        "{line}"
    );
    assert!(
        line.contains(" memory-class=auto brightness-hold-off=1 clocks-top=hardware haptic-min-intensity=150 "),
        "{line}"
    );
    // Each kernel switch by its key (orumanayurpanjayat-ux/OneiOS 0f57b388): a new switch placed between two others
    // in the summary does not break this check; their order is still checked by the "not at the default" list below.
    for (key, value) in [
        ("oneios-wifi-rssi", "0"),
        ("oneios-telemetry-jobs", "1"),
        ("oneios-pool-cut", "0"),
        ("oneios-pressure-big", "0"),
        ("oneios-disable-allowed", "0"),
        ("oneios-nested-exact", "0"),
        ("oneios-upgrade-flush", "1"),
        ("oneios-fill-fast-fault", "0"),
        ("oneios-audio-rt", "0"),
        ("oneios-audio-curve", "0"),
        ("oneios-codec-irq", "0"),
        ("oneios-idle-spares", "0"),
        ("oneios-bo-cache-idle", "0"),
        ("oneios-keep-room", "0"),
        ("oneios-dl-full", "0"),
        ("sheng-vsync-min", "24"),
        ("sheng-vsync-fixed", "0"),
        ("oneios-compile-s", "0"),
        ("oneios-snapshot-astc", "1"),
        ("oneios-camera-notify", "0"),
        ("oneios-m2v-shader-fix", "0"),
        ("oneios-dont-care", "1"),
        ("oneios-queue-priority", "0"),
        ("oneios-complete-on-post", "1"),
        ("oneios-audio-zero-step", "12"),
        ("oneios-gpu-role", "1"),
        ("oneios-display-trim-layers", "1"),
        ("oneios-screenrec", "1"),
        ("oneios-prewarm", "1"),
        ("oneios-prewarm-archive", "1"),
        ("oneios-client-cache", "temp"),
        ("oneios-hid-lock-key-delay", "150"),
        ("oneios-awdl", "0"),
        ("oneios-protect-runs", "1"),
        ("oneios-errno-summary", "1"),
    ] {
        assert!(line.contains(&format!(" {key}={value} ")), "{key}={value}: {line}");
    }
    assert!(line.contains(" oneios-cpu-diag=1 (docs/switches.md)"), "{line}");
    assert!(
        line.ends_with(
            "not at the default: stop-loop timer-coalesce uclamp-rule gpu-down gpu-kgsl-ui-rb gpu-off-level gpu-blob-entries wifi-ring-wait wifi-send-wait \
             wifi-buffers wifi-joined-scan encoder-10bit encoder-warmup display-post display-present display-ack decoder decoder-codecs astc \
             memory-class brightness-hold-off haptic-min-intensity \
             oneios-wifi-rssi oneios-telemetry-jobs oneios-pool-cut oneios-pressure-big oneios-disable-allowed \
             oneios-nested-exact oneios-upgrade-flush oneios-fill-fast-fault oneios-audio-rt oneios-audio-curve \
             oneios-codec-irq oneios-idle-spares oneios-bo-cache-idle oneios-keep-room oneios-dl-full sheng-vsync-min sheng-vsync-fixed oneios-compile-s \
             oneios-snapshot-astc oneios-camera-notify oneios-m2v-shader-fix oneios-dont-care oneios-queue-priority \
             oneios-complete-on-post oneios-audio-zero-step oneios-gpu-role oneios-display-trim-layers oneios-screenrec \
             oneios-prewarm oneios-prewarm-archive oneios-client-cache oneios-hid-lock-key-delay oneios-awdl \
             oneios-protect-runs oneios-errno-summary oneios-cpu-diag"
        ),
        "{line}"
    );
    // sensors-als (2026-11-25): the hub's switches after decoder-codecs, then the opt-in conf switches, then the guest's two before oneios-wifi-rssi
    let mut s = Config::default();
    assert!(s.switches_line().contains(
        " decoder-codecs=h264,hevc,vp9,av1 astc=1 sensors=auto sensors-hz=50 sensors-light=auto product-id=auto memory-class=off brightness-hold-off=0 clocks-top=hardware haptic-min-intensity=0 oneios-motion=0 oneios-als-spu=0 oneios-wifi-rssi=1 "
    ));
    assert!(s.set("sensors", "ssc").is_ok() && s.set("sensors-light", "1").is_ok());
    s.boot_args = "oneios-motion=15 oneios-als-spu=1".into();
    let line = s.switches_line();
    assert!(
        line.contains(" sensors=ssc sensors-hz=50 sensors-light=1 product-id=auto memory-class=off brightness-hold-off=0 clocks-top=hardware haptic-min-intensity=0 oneios-motion=15 oneios-als-spu=1 "),
        "{line}"
    );
    assert!(line.ends_with("not at the default: sensors sensors-light oneios-motion oneios-als-spu"), "{line}");
    // sensors=off, the way to turn the hub off (no socket opened), is not the default
    assert!(s.set("sensors", "off").is_ok() && s.switches_line().contains(" sensors=off sensors-hz=50 "));
    // takeover-ram (2026-11-23): the takeover's memory steps and option C, in the line after stop-loop and ram-fit-terms.
    let mut m = Config::default();
    assert!(m.switches_line().contains(
        " stop-loop=wait takeover-reclaim=1 takeover-swappiness=keep \
         oneios-blur-render-pass=0 task-trim=1 timer-coalesce=1 ram-fit-terms=tasks ram-ondemand=0 "
    ));
    let blur = Config { boot_args: "oneios-blur-render-pass=1".into(), ..Config::default() };
    let line = blur.switches_line();
    assert!(line[..line.len().min(xh_core::log::LINE_MAX)].contains(" oneios-blur-render-pass=1 "));
    assert!(line.ends_with("not at the default: oneios-blur-render-pass"), "{line}");
    for (k, v) in [("takeover-reclaim", "0"), ("takeover-swappiness", "20"), ("ram-ondemand", "1")] {
        assert!(m.set(k, v).is_ok(), "{k}={v}");
    }
    let line = m.switches_line();
    assert!(
        line.contains(" takeover-reclaim=0 takeover-swappiness=20 ") && line.contains(" ram-ondemand=1 "),
        "{line}"
    );
    assert!(line.ends_with("not at the default: takeover-reclaim takeover-swappiness ram-ondemand"), "{line}");
    // From the image's xnuhost.conf, and the command line over it.
    let dir = testdir("switches");
    let image = image_set(&dir, "image");
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    7340032 kB\n");
    write(
        format!("{image}/xnuhost.conf"),
        &format!(
            "boot-args=-v\nwifi-joined-scan=low\ngpu-down=bottom\nencoder-10bit=8bit\ndecoder=off\ndecoder-codecs=h264\nwifi-send-wait=0\nmemory-class=6\nbrightness-hold-off=1\nhaptic-min-intensity=200\nram-meminfo={}\n",
            meminfo.display()
        ),
    );
    let c = run(&[
        "--image",
        &image,
        "--mode",
        "takeover",
        "--set",
        "wifi-joined-scan=cache",
        "--set",
        "memory-class=auto",
    ])
    .unwrap();
    assert!(c.wifi_joined_scan == WifiJoinedScan::Cache && c.gpu_down == GpuDown::Bottom);
    assert!(c.encoder_10bit == Encoder10::EightBit && !c.wifi_send_wait && c.wifi_ring_wait);
    assert!(c.decoder == Decoder::Off && c.decoder_codecs == 1, "decoder= and decoder-codecs= of the image");
    assert!(
        c.memory_class == MemoryClass::Auto && c.brightness_hold_off && c.haptic_min_intensity == 200,
        "opt-in conf switches from image and CLI override"
    );
    let _ = fs::remove_dir_all(&dir);
}

// ---- iOS 16.5 (20F66): the kernel switches xnuhost adds (kernel 0103-0105, docs/a56.md) -----------------------------

#[test]
fn ios16_boot_args_add_what_the_image_does_not_name() {
    // roottweak's 20F66 boot-args of 2026-11-23 (the A56 user's image): none of the 16.5 switches of 0103-0105
    let image = "debug=0x14e serial=3 -v vgpu-3d=1 oneios-gpu-metal=0 oneios-legacy-bootstrap-replies=1 \
oneios-legacy-registered-ports=1 oneios-mac-exec-skip=mediaserverd,TVRemoteConnectionService";
    let mut args = image.to_owned();
    let added = ios16_boot_args(&mut args, BOOT_ARGS_SIZE).unwrap();
    assert_eq!(added, "oneios-hid16 oneios-grant oneios-ls-keep oneios-disable-jobs");
    assert!(args.starts_with(image) && args.contains(" oneios-hid16=1 "));
    assert!(args.contains(" oneios-grant=configd:com.apple.networking.ionetworkstack.user-client "));
    assert!(args.contains(" oneios-ls-keep=3 ") && args.contains(",com.apple.tailspind"));
    // the kernel's list (0053) is a 256-byte buffer: the label list fits it
    let jobs = args.split(' ').find_map(|w| w.strip_prefix("oneios-disable-jobs=")).unwrap();
    assert!(jobs.len() < 256 && jobs.starts_with("com.apple.accessibility.axassetsd,com.apple.aonsensed,"));
    // a second pass adds nothing; what the image or the command line names wins
    let again = args.clone();
    assert_eq!(ios16_boot_args(&mut args, BOOT_ARGS_SIZE).unwrap(), "");
    assert_eq!(args, again);
    let mut args = format!("{image} oneios-ls-keep=1 oneios-disable-jobs=-");
    assert_eq!(ios16_boot_args(&mut args, BOOT_ARGS_SIZE).unwrap(), "oneios-hid16 oneios-grant");
    assert!(
        args.contains("oneios-ls-keep=1")
            && !args.contains("oneios-ls-keep=3")
            && args.contains("oneios-disable-jobs=-")
    );
    // no room: nothing is changed
    let mut short = image.to_owned();
    assert!(ios16_boot_args(&mut short, image.len() + 20).is_err());
    assert_eq!(short, image);
}

#[test]
fn ios16_boot_args_are_roottweaks_20f66_words() {
    // roottweak writes the same words into a new 20F66 image's boot-args (oneios-tweaks apply.rs): the two lists agree
    let apply = include_str!("../../../../tools/oneios-tool/crates/oneios-tweaks/src/apply.rs");
    let line =
        apply.lines().find(|l| l.contains("boot-args=debug=0x14e") && l.contains("oneios-legacy-bootstrap-replies=1"));
    let line = line.expect("roottweak's 20F66 boot-args line");
    assert!(line.contains(&format!(" {IOS16_BOOT_ARGS}\\n")), "{line}");
    // ... and that line carries oneios-legacy-registered-ports=1, which turns hosted 0107 and 0109 on for 20F66
    assert!(line.contains(" oneios-legacy-registered-ports=1 "), "{line}");
}

#[test]
fn ios16_fixups_only_for_20f66_once_and_switchable() {
    // the image's own (roottweak's keybagd and QuartzCore entries) stay first; CoreImage's GL fallback after them
    let mut list = TextFixups::default();
    list.push_within("keybagd,cf5c,600000b4,1f2003d5", TEXT_FIXUPS_SIZE);
    assert_eq!(ios16_fixups(Some("20F66"), &mut list), 1);
    let f = list.entries();
    assert!(f.len() == 2 && f[0] == "keybagd,cf5c,600000b4,1f2003d5");
    // +[CIContext internalGLContextWithOptions:] in 20F66's cache file .07 (0x1949bd62c - 0x19491c000 = 0xa162c):
    // mov x3, x2; adrp x8, ... -> mov x0, #0; ret
    assert_eq!(f[1], "dyld_shared_cache_arm64.07,a162c,e30302aa88512490,000080d2c0035fd6");
    assert_eq!(f[1].split(',').count(), 4);
    // once only (an image set or a command line that already names it), and never for another build
    assert_eq!(ios16_fixups(Some("20F66"), &mut list), 0);
    assert_eq!(list.entries().len(), 2);
    let mut other = TextFixups::default();
    for build in [Some("24A446"), Some("20H392"), None] {
        assert_eq!(ios16_fixups(build, &mut other), 0);
    }
    assert!(other.is_empty());
    // no room: nothing added
    let mut full = TextFixups::default();
    while full.push_within("f,0,00,00", TEXT_FIXUPS_SIZE) {}
    assert_eq!(ios16_fixups(Some("20F66"), &mut full), 0);
    // ios16-fixup=0 is the A/B switch (default on)
    let mut c = Config::default();
    assert!(c.ios16_fixup);
    c.set("ios16-fixup", "0").unwrap();
    assert!(!c.ios16_fixup);
    // the identity: 20 bytes (MobileGestalt's product-id length), a serial the loader's layout takes
    assert_eq!(IOS16_PRODUCT_ID.len(), 20);
    assert!(xnuloader::machine::serial_number_property(IOS16_SERIAL).is_some());
    // ios16-serial=: the default, the A55's, and the loader's rule (8 to 20 characters of A-Z and 0-9)
    assert_eq!(c.ios16_serial, IOS16_SERIAL);
    c.set("ios16-serial", "ONEIOS16A55").unwrap();
    assert_eq!(c.ios16_serial, "ONEIOS16A55");
    c.set("ios16-serial", "ONEIOS16A5").unwrap();
    assert_eq!(c.ios16_serial, "ONEIOS16A5");
    for bad in ["ONEIO16", "ONEIOS16A5560123456789", "oneios16a55", "ONEIOS-6A55", "ONEIOS 6A55"] {
        assert!(Config::default().set("ios16-serial", bad).is_err(), "{bad}");
    }
}

#[test]
fn ios16_coreimage_fixup_is_left_out_only_with_the_a56_gl_driver() {
    // the A56's OpenGL ES (docs/a56-gpu.md 4a): the first oneios-gpu-amd-gl= word decides, as PE_parse_boot_argn reads it
    assert!(amd_gl_on("oneios-gpu-amd=1 oneios-gpu-amd-gl=1"));
    assert!(!amd_gl_on("oneios-gpu-amd=1"));
    assert!(!amd_gl_on("oneios-gpu-amd-gl=0 oneios-gpu-amd-gl=1")); // the conf's =0 kept, xnuhost's =1 not added
    assert!(amd_gl_on("oneios-gpu-amd-gl=1 oneios-gpu-amd-gl=0"));
    assert!(!amd_gl_on("oneios-gpu-amd-gl=10") && !amd_gl_on("xoneios-gpu-amd-gl=1") && !amd_gl_on(""));
    // the fixup goes only when xnuhost found the bundle in this boot's gpuaddon AND the guest is told so
    assert!(ios16_gl_driver(true, "a oneios-gpu-amd=1 oneios-gpu-amd-gl=1"));
    assert!(!ios16_gl_driver(false, "oneios-gpu-amd-gl=1")); // a hand-written =1 without the bundle
    assert!(!ios16_gl_driver(true, "oneios-gpu-amd-gl=0")); // the bundle there, turned off in the conf
    assert!(!ios16_gl_driver(true, ""));
}

/// The switch catalog (oneios-switches, which oneios-tool's `switches` and `conf` and the OneOS app's Switches screen
/// read) agrees with this parser: every key the parser takes is in it; a switch's rule takes exactly the values the
/// parser takes; a key's rule takes none the parser refuses (it may be stricter, or loose for the keys named below);
/// every conf switch has its value for the line; the catalog's number readers are xh-core's.
#[test]
fn the_catalog() {
    use oneios_switches::{check, Place, KEYS, KEY_PREFIXES, SWITCHES};
    // every key of `apply`, read from its source
    let source = include_str!("../config.rs");
    let start = source.find("    fn apply(&mut self, key: &str, value: &str)").expect("apply");
    let body = &source[start..start + source[start..].find("\n    }\n").expect("apply's end")];
    let mut parsed: Vec<&str> = Vec::new();
    // (the match's own arms: 12 spaces in; an inner match's words, as ram-view's "off", are further in)
    let arm = |l: &&str| l.starts_with("            \"") && l.contains("=>");
    for line in body.lines().filter(arm).map(str::trim) {
        let names = line.split("=>").next().unwrap().split(" if ").next().unwrap();
        parsed.extend(names.split('|').map(|n| n.trim().trim_matches('"')));
    }
    assert!(parsed.len() > 100 && parsed.contains(&"astc") && parsed.contains(&"data-store"), "{parsed:?}");
    let conf_switches: Vec<&str> = SWITCHES.iter().filter(|s| s.place == Place::Conf).map(|s| s.name).collect();
    for name in &parsed {
        assert!(
            conf_switches.contains(name) || KEYS.iter().any(|k| k.name == *name),
            "{name}: the parser takes it, the catalog (runtime/switches) does not have it"
        );
    }
    for name in conf_switches.iter().chain(KEYS.iter().map(|k| &k.name)) {
        assert!(parsed.contains(name), "{name}: in the catalog, not a key of the parser");
    }
    assert!(source.contains(&format!("_ if key.starts_with(\"{}\")", KEY_PREFIXES[0])));
    assert!(Config::default().set("hw-backend", "samsung").is_ok());

    let long = "a".repeat(2000);
    let samples = |rule: &oneios_switches::Rule| -> Vec<String> {
        let mut v: Vec<String> = [
            "",
            "0",
            "1",
            "2",
            "3",
            "-1",
            "+1",
            " 1",
            "1 ",
            "yes",
            "no",
            "true",
            "false",
            "on",
            "off",
            "auto",
            "keep",
            "default",
            "none",
            "x",
            "1x",
            "5",
            "7",
            "8",
            "16384",
            "65532",
            "65533",
            "512M",
            "1G",
            "0x10",
            "08",
            "4096",
            "99999999999999999999",
            "h264",
            "vp9,av1",
            "vp9, av1",
            "h264,h264",
            "h264,",
            "netd,media",
            "netd,netd",
            "netd, media",
            "a b",
            "iPhone18,2",
            "1T",
            "1024G",
        ]
        .iter()
        .map(|s| s.to_string())
        .collect();
        v.extend(rule.values.iter().cloned());
        v.extend(rule.also.iter().cloned());
        v.push(rule.values.join(","));
        for n in [rule.min - 1, rule.min, rule.max, rule.max + 1] {
            v.push(n.to_string());
        }
        if rule.max_len > 0 {
            v.push("a".repeat(rule.max_len - 1));
            v.push("a".repeat(rule.max_len));
        }
        v.push(long.clone());
        v
    };
    // a switch: exactly the parser's values; its default and its value for the line
    let c = Config::default();
    for s in SWITCHES.iter().filter(|s| s.place == Place::Conf) {
        let rule = s.rule();
        for v in samples(&rule) {
            assert_eq!(
                check(&rule, &v).is_ok(),
                Config::default().set(s.name, &v).is_ok(),
                "{}={v:?}: the catalog and the parser differ",
                s.name
            );
        }
        assert_eq!(c.switch_value(s.name).as_deref(), Some(s.default), "{}: the default's value", s.name);
    }
    // a key: never a value the parser refuses (these are checked loosely: their rule is the length at most)
    const LOOSE: [&str; 16] = [
        "host-device",
        "panel-fallback",
        "text-fixup",
        "camera-model",
        "clusters",
        "disk",
        "disk-rw",
        "data-store",
        "ios16-serial",
        "keystore-tee-alias",
        // the device-identity profile: its own rules (oneios_switches::identity), not only a length
        "identity-serial",
        "identity-mlb",
        "identity-imei",
        "identity-model",
        "identity-ecid",
        "identity-udid-version",
    ];
    for k in KEYS {
        let rule = k.rule();
        for v in samples(&rule) {
            if check(&rule, &v).is_ok() && !LOOSE.contains(&k.name) {
                assert!(
                    Config::default().set(k.name, &v).is_ok(),
                    "{}={v:?}: the catalog takes it, the parser does not",
                    k.name
                );
            }
        }
    }
    assert!(
        Config::default().set("host-device", "auto").is_ok()
            && Config::default().set("text-fixup", "a,0,00,00").is_ok()
    );
    // a choice is the whole of its type's names
    let names = |all: Vec<&'static str>| all;
    for (name, all) in [
        ("wifi-joined-scan", names(WifiJoinedScan::ALL.iter().map(|v| v.as_str()).collect())),
        ("encoder-10bit", Encoder10::ALL.iter().map(|v| v.as_str()).collect()),
        ("decoder", Decoder::ALL.iter().map(|v| v.as_str()).collect()),
        ("gpu-down", GpuDown::ALL.iter().map(|v| v.as_str()).collect()),
        ("uclamp-rule", UclampRule::ALL.iter().map(|v| v.as_str()).collect()),
        ("stop-loop", StopLoop::ALL.iter().map(|v| v.as_str()).collect()),
        ("session-mode", SessionMode::ALL.iter().map(|v| v.as_str()).collect()),
        ("vm-backend", VmBackend::ALL.iter().map(|v| v.as_str()).collect()),
        ("sensors", Sensors::ALL.iter().map(|v| v.as_str()).collect()),
        ("display-format", DisplayFormat::ALL.iter().map(|v| v.as_str()).collect()),
        ("gpu", Gpu::ALL.iter().map(|v| v.as_str()).collect()),
        ("gpu-level", GpuLevel::ALL.iter().map(|v| v.as_str()).collect()),
        ("bluetooth", Bluetooth::ALL.iter().map(|v| v.as_str()).collect()),
        ("haptics", Haptics::ALL.iter().map(|v| v.as_str()).collect()),
        ("wifi", Wifi::ALL.iter().map(|v| v.as_str()).collect()),
        ("pen", Pen::ALL.iter().map(|v| v.as_str()).collect()),
        ("pen-rotate", PenRotate::ALL.iter().map(|v| v.as_str()).collect()),
        ("encoder", Encoder::ALL.iter().map(|v| v.as_str()).collect()),
        ("camera-vm", CameraVm::ALL.iter().map(|v| v.as_str()).collect()),
        ("non-pac-emu", NonPacEmu::ALL.iter().map(|v| v.as_str()).collect()),
        ("identity-production-fuses", ProductionFusesMode::ALL.iter().map(|v| v.as_str()).collect()),
    ] {
        let rule = oneios_switches::switch(name)
            .map(|s| s.rule())
            .or_else(|| oneios_switches::key_named(name).map(|k| k.rule()));
        let mut catalog = rule.expect(name).values;
        let mut all: Vec<String> = all.iter().map(|s| s.to_string()).collect();
        catalog.sort();
        all.sort();
        assert_eq!(catalog, all, "{name}: the catalog's words and the type's");
    }
    // the numbers as xh-core reads them
    for v in ["0", " -12", "+7", "12 ", "1x", "", "-", "99999999999999999999", "-99999999999999999999", "0x10", "010"] {
        let xh = xh_core::parse::strtol(v, 10).filter(|(_, rest)| rest.is_empty()).map(|(n, _)| n);
        assert_eq!(oneios_switches::strtol_whole(v), xh, "strtol {v:?}");
    }
    for v in [
        "0",
        "1",
        "512M",
        "512m",
        "1G",
        "4k",
        "0x10",
        "0x10K",
        "0x",
        "0xz",
        "010",
        "08",
        "0k",
        "+5",
        " 5",
        "-5",
        "5 ",
        "1T",
        "",
        "18446744073709551615",
        "18446744073709551616",
        "17179869184G",
    ] {
        assert_eq!(oneios_switches::size(v), parse_size(v), "size {v:?}");
    }
}

#[test]
fn timebase_boot_arg_and_scale() {
    // 19.2 MHz host (Snapdragon SM8650) -> 24.0 MHz guest (Apple): appends droidvm-timebase-hz=24000000 and scales 5/4.
    let mut b = String::from("-v debug=0x8");
    assert!(timebase_boot_arg(&mut b, 1024, 19_200_000).is_ok());
    assert_eq!(b, "-v debug=0x8 droidvm-timebase-hz=24000000");
    assert_eq!(timebase_scale(&b, 19_200_000), (5, 4, GUEST_TIMEBASE_HZ));
    assert_eq!(crate::cpu::scale_counter(4_000_000, 5, 4), 5_000_000);
    // Overflow-safe scaling near u64::MAX / 2.
    let big = 1_000_000_000_000_000_000u64; // 10^18 ticks (~1650 years at 19.2 MHz)
    assert_eq!(crate::cpu::scale_counter(big, 5, 4), 1_250_000_000_000_000_000u64);

    // 24 MHz host already matches Apple's rate: no boot-arg added, identity scale.
    let mut b = String::from("-v");
    assert!(timebase_boot_arg(&mut b, 1024, 24_000_000).is_ok());
    assert_eq!(b, "-v");
    assert_eq!(timebase_scale(&b, 24_000_000), (1, 1, 24_000_000));

    // Explicit droidvm-timebase-hz=0 opts out of virtual timebase scaling.
    let mut b = String::from("-v droidvm-timebase-hz=0");
    assert!(timebase_boot_arg(&mut b, 1024, 19_200_000).is_ok());
    assert_eq!(b, "-v droidvm-timebase-hz=0");
    assert_eq!(timebase_scale(&b, 19_200_000), (1, 1, 19_200_000));

    // Explicit custom droidvm-timebase-hz=N is respected and not overwritten.
    let mut b = String::from("droidvm-timebase-hz=24000000 -v");
    assert!(timebase_boot_arg(&mut b, 1024, 19_200_000).is_ok());
    assert_eq!(b, "droidvm-timebase-hz=24000000 -v");
    assert_eq!(timebase_scale(&b, 19_200_000), (5, 4, 24_000_000));

    // Non-coprime rates exceeding u16 after GCD fall back to identity (matches XNU's droidvm_virtual_timebase).
    assert_eq!(timebase_scale("droidvm-timebase-hz=24000000", 19_200_001), (1, 1, 19_200_001));
}

#[test]
fn separate_user_config_precedence_and_fallback() {
    let dir = testdir("separate-conf");
    let image = image_set(&dir, "image");
    let data = dir.join("data");
    fs::create_dir_all(&data).unwrap();
    let overlay = Path::new(&image).join("overlay/userland");
    fs::create_dir_all(&overlay).unwrap();
    let user_dir = dir.join("config");
    fs::create_dir_all(&user_dir).unwrap();
    let user_conf = user_dir.join("xnuhost.conf");
    let overlay_conf = overlay.join("xnuhost.conf");
    let image_conf = Path::new(&image).join("xnuhost.conf");

    // Stage layout resolves `<stage>/config/xnuhost.conf`; non-stage or `/tmp` does not.
    assert_eq!(separate_config_path(&image, data.to_str().unwrap()), Some(user_conf.to_string_lossy().into_owned()));
    assert_eq!(separate_config_path("/data/image", "/data/data").as_deref(), Some("/data/config/xnuhost.conf"));
    assert_eq!(separate_config_path("/tmp/image", "/tmp/data"), None);
    assert_eq!(separate_config_path("/var/tmp/image", ""), None);
    assert_eq!(separate_config_path("/tmp/xh-standalone-dir", ""), None);

    // Fallback: without `<stage>/config/xnuhost.conf`, legacy `overlay/userland/xnuhost.conf` overrides `image/xnuhost.conf`.
    write(&image_conf, "scale=2\npen=off\nencoder=off\ntouch-wake-gesture=1\n");
    write(&overlay_conf, "scale=3\npen=auto\n");
    let c = run(&["--image", &image, "--data", data.to_str().unwrap(), "--ram", "4G"]).unwrap();
    assert_eq!(c.scale, 3);
    assert_eq!(c.pen, Pen::Auto);
    assert_eq!(c.encoder, Encoder::Off);
    assert!(c.conf_warnings.is_empty());
    assert_eq!(c.thermal_cap_dwell_ms, 0);
    assert_eq!(c.thermal_cap_uclamp_max, None);

    // Separate `<stage>/config/xnuhost.conf` overrides BOTH `image/xnuhost.conf` and `overlay/userland/xnuhost.conf`,
    // while keeping untouched keys (like `scale=3`) from image defaults.
    write(
        &user_conf,
        "pen=off\nencoder=auto\ngpu-down=bottom\ncpu-ui-hold-ms=250\nframe-gap-probe=1\ntouch-wake-gesture=0\nthermal-cap-dwell-ms=120000\nthermal-cap-uclamp-max=448\n",
    );
    let c = run(&["--image", &image, "--data", data.to_str().unwrap(), "--ram", "4G"]).unwrap();
    assert_eq!(c.scale, 3);
    assert_eq!(c.pen, Pen::Off);
    assert_eq!(c.encoder, Encoder::Auto);
    assert_eq!(c.gpu_down, GpuDown::Bottom);
    assert_eq!(c.cpu_ui_hold_ms, 250);
    assert!(c.frame_gap_probe);
    assert!(!c.touch_wake_gesture);
    assert_eq!(c.thermal_cap_dwell_ms, 120_000);
    assert_eq!(c.thermal_cap_uclamp_max, Some(448));
    let switches = c.switches_line();
    assert!(switches[..switches.len().min(xh_core::log::LINE_MAX)].contains("cpu-ui-hold-ms=250 frame-gap-probe=1"));

    // CLI `--set` still wins over `<stage>/config/xnuhost.conf`.
    let c = run(&[
        "--image",
        &image,
        "--data",
        data.to_str().unwrap(),
        "--ram",
        "4G",
        "--set",
        "pen=auto",
        "--set",
        "gpu-down=governor",
        "--set",
        "cpu-ui-hold-ms=0",
        "--set",
        "frame-gap-probe=0",
        "--set",
        "touch-wake-gesture=1",
        "--set",
        "thermal-cap-dwell-ms=0",
        "--set",
        "thermal-cap-uclamp-max=0",
    ])
    .unwrap();
    assert_eq!(c.pen, Pen::Auto);
    assert_eq!(c.encoder, Encoder::Auto);
    assert_eq!(c.gpu_down, GpuDown::Governor);
    assert_eq!(c.cpu_ui_hold_ms, 0);
    assert!(!c.frame_gap_probe);
    assert!(c.touch_wake_gesture);
    assert_eq!(c.thermal_cap_dwell_ms, 0);
    assert_eq!(c.thermal_cap_uclamp_max, Some(0));

    // `ONEIOS_CONFIG` environment variable overrides `<stage>/config/xnuhost.conf`, and CLI wins over `ONEIOS_CONFIG`.
    let env_conf = dir.join("env.conf");
    write(&env_conf, "pen=auto\ngpu-down=governor\n");
    let mut c = Config::new();
    let env_path = env_conf.to_string_lossy().into_owned();
    let env = |name: &str| (name == "ONEIOS_CONFIG").then(|| env_path.clone());
    c.args_with_env(&argv(&["--image", &image, "--data", data.to_str().unwrap(), "--ram", "4G"]), env).unwrap();
    c.finish_with(&|| true).unwrap();
    assert_eq!(c.pen, Pen::Auto);
    assert_eq!(c.gpu_down, GpuDown::Governor);
    assert_eq!(c.encoder, Encoder::Auto);

    // Separate config works even when the image has NO `overlay/userland/xnuhost.conf` at all.
    fs::remove_file(&image_conf).unwrap();
    fs::remove_file(&overlay_conf).unwrap();
    let c = run(&["--image", &image, "--data", data.to_str().unwrap(), "--ram", "4G"]).unwrap();
    assert_eq!(c.pen, Pen::Off);
    assert_eq!(c.encoder, Encoder::Auto);
    assert_eq!(c.gpu_down, GpuDown::Bottom);

    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn config_hardening_warns_on_unknown_and_malformed_lines() {
    let dir = testdir("conf-harden");
    let image = image_set(&dir, "image");
    let user_dir = dir.join("config");
    fs::create_dir_all(&user_dir).unwrap();
    let user_conf = user_dir.join("xnuhost.conf");

    // Unknown keys, unknown hw-backend bridges, lines without '=', empty keys, and keys with spaces log clear
    // warnings instead of refusing to boot; valid keys around them still apply.
    write(
        &user_conf,
        "# comment\n\
         pen=auto\n\
         future-switch=1\n\
         hw-backend-toaster=treble\n\
         not a key value line\n\
         =empty-key\n\
         bad key=1\n\
         encoder=auto\n",
    );
    let c = run(&["--image", &image, "--ram", "4G"]).unwrap();
    assert_eq!(c.pen, Pen::Auto);
    assert_eq!(c.encoder, Encoder::Auto);
    assert_eq!(c.conf_warnings.len(), 5, "{:?}", c.conf_warnings);
    assert!(c.conf_warnings[0].contains(":3: ignoring unknown key future-switch"), "{}", c.conf_warnings[0]);
    assert!(c.conf_warnings[1].contains(":4: ignoring unknown key hw-backend-toaster"), "{}", c.conf_warnings[1]);
    assert!(c.conf_warnings[2].contains(":5: ignoring malformed line"), "{}", c.conf_warnings[2]);
    assert!(c.conf_warnings[3].contains(":6: ignoring malformed key"), "{}", c.conf_warnings[3]);
    assert!(c.conf_warnings[4].contains(":7: ignoring malformed key"), "{}", c.conf_warnings[4]);

    // Known keys with invalid values still fail fast (safety-critical settings are not silently dropped).
    write(&user_conf, "pen=auto\ncpus=99\n");
    let e = run(&["--image", &image, "--ram", "4G"]).unwrap_err();
    assert_eq!(e.lines, [format!("{}:2: bad setting cpus", user_conf.display())]);

    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn gunyah_switches_and_defaults() {
    // Defaults stay 100% standard xnuhost; all 5 Gunyah switches are opt-in and line: false (switches_line unchanged).
    let mut c = Config::default();
    let default_line = c.switches_line();
    assert_eq!(c.vm_backend, VmBackend::Xnuhost);
    assert_eq!(c.gunyah_mem_mib, 0);
    assert_eq!(c.gunyah_vcpus, 0);
    assert!(c.gunyah_crosvm.is_empty());
    assert!(!c.gunyah_force);
    for key in ["vm-backend", "gunyah-mem-mib", "gunyah-vcpus", "gunyah-crosvm", "gunyah-force"] {
        let s = oneios_switches::switch(key).expect(key);
        assert!(!s.line, "{key} must stay line: false so xnuhost's switches: line is unchanged");
        assert!(!default_line.contains(key), "{key} must not appear in switches_line: {default_line}");
    }

    // Valid values for all 5 keys (including boundary values and bool spellings).
    for (k, v) in [
        ("vm-backend", "gunyah"),
        ("vm-backend", "kvm"),
        ("vm-backend", "auto"),
        ("vm-backend", "xnuhost"),
        ("gunyah-mem-mib", "0"),
        ("gunyah-mem-mib", "4096"),
        ("gunyah-mem-mib", "65536"),
        ("gunyah-vcpus", "0"),
        ("gunyah-vcpus", "4"),
        ("gunyah-vcpus", "8"),
        ("gunyah-crosvm", ""),
        ("gunyah-crosvm", "/data/local/tmp/crosvm"),
        ("gunyah-force", "1"),
        ("gunyah-force", "true"),
        ("gunyah-force", "yes"),
        ("gunyah-force", "0"),
        ("gunyah-force", "false"),
        ("gunyah-force", "no"),
    ] {
        assert!(c.set(k, v).is_ok(), "{k}={v}");
    }
    assert!(c.set("vm-backend", "kvm").is_ok());
    assert_eq!(c.vm_backend, VmBackend::Kvm);
    assert!(c.set("vm-backend", "gunyah").is_ok());
    assert!(c.set("gunyah-mem-mib", "4096").is_ok());
    assert!(c.set("gunyah-vcpus", "6").is_ok());
    assert!(c.set("gunyah-crosvm", "/vendor/bin/crosvm").is_ok());
    assert!(c.set("gunyah-force", "1").is_ok());
    assert_eq!(c.vm_backend, VmBackend::Gunyah);
    assert_eq!(c.gunyah_mem_mib, 4096);
    assert_eq!(c.gunyah_vcpus, 6);
    assert_eq!(c.gunyah_crosvm, "/vendor/bin/crosvm");
    assert!(c.gunyah_force);
    // Even when changed, switches_line remains byte-for-byte identical.
    assert_eq!(c.switches_line(), default_line);

    // Invalid values are rejected cleanly with descriptive messages.
    let too_long = "a".repeat(512);
    for (k, v, hint) in [
        ("vm-backend", "qemu", "expected one of: xnuhost, auto, kvm, gunyah"),
        ("vm-backend", "", "expected one of: xnuhost, auto, kvm, gunyah"),
        ("gunyah-mem-mib", "-1", "expected a whole number in 0..=65536 MiB"),
        ("gunyah-mem-mib", "65537", "expected a whole number in 0..=65536 MiB"),
        ("gunyah-mem-mib", "4G", "expected a whole number in 0..=65536 MiB"),
        ("gunyah-vcpus", "-1", "expected a whole number in 0..=8"),
        ("gunyah-vcpus", "9", "expected a whole number in 0..=8"),
        ("gunyah-vcpus", "auto", "expected a whole number in 0..=8"),
        ("gunyah-crosvm", too_long.as_str(), "expected a path shorter than 512 bytes"),
        ("gunyah-force", "2", "expected 0, 1, no, yes, false, or true"),
        ("gunyah-force", "on", "expected 0, 1, no, yes, false, or true"),
    ] {
        assert!(Config::default().set(k, v).is_err(), "{k}={v} must be rejected");
        let e = args(&mut Config::new(), &["--set", &format!("{k}={v}")]).unwrap_err();
        assert!(e.lines[0].contains(hint), "{k}={v}: {:?}", e.lines);
    }

    // Precedence: user/image xnuhost.conf applies and CLI --set overrides it.
    let dir = testdir("gunyah-conf");
    let image = image_set(&dir, "image");
    let user_dir = dir.join("config");
    fs::create_dir_all(&user_dir).unwrap();
    let user_conf = user_dir.join("xnuhost.conf");
    write(
        &user_conf,
        "vm-backend=auto\ngunyah-mem-mib=3072\ngunyah-vcpus=4\ngunyah-crosvm=/data/local/tmp/crosvm\ngunyah-force=1\n",
    );
    let c = run(&["--image", &image, "--ram", "4G"]).unwrap();
    assert_eq!(c.vm_backend, VmBackend::Auto);
    assert_eq!(c.gunyah_mem_mib, 3072);
    assert_eq!(c.gunyah_vcpus, 4);
    assert_eq!(c.gunyah_crosvm, "/data/local/tmp/crosvm");
    assert!(c.gunyah_force);
    assert_eq!(c.switches_line(), default_line);

    let c = run(&[
        "--image",
        &image,
        "--ram",
        "4G",
        "--set",
        "vm-backend=xnuhost",
        "--set",
        "gunyah-vcpus=8",
        "--set",
        "gunyah-force=0",
    ])
    .unwrap();
    assert_eq!(c.vm_backend, VmBackend::Xnuhost);
    assert_eq!(c.gunyah_mem_mib, 3072);
    assert_eq!(c.gunyah_vcpus, 8);
    assert_eq!(c.gunyah_crosvm, "/data/local/tmp/crosvm");
    assert!(!c.gunyah_force);

    // Invalid value in xnuhost.conf fails fast with the helpful hint.
    write(&user_conf, "vm-backend=qemu\n");
    let e = run(&["--image", &image, "--ram", "4G"]).unwrap_err();
    assert!(e.lines[0].contains("expected one of: xnuhost, auto, kvm, gunyah"), "{:?}", e.lines);

    let _ = fs::remove_dir_all(&dir);
}

/// Regression check: S24 Ultra defaults are 100% unchanged; explicit `hw-backend=auto` selects Samsung on S24 Ultra
/// and Treble on non-Samsung Project Treble / GSI devices while respecting per-bridge overrides.
#[test]
fn hw_backend_auto_and_s24_ultra_default_invariance() {
    let dir = testdir("treble-auto");
    let image = image_set(&dir, "image");
    let s24_props = dir.join("s24.props");
    let pixel_props = dir.join("pixel.props");
    let mtk_props = dir.join("mtk.props");
    let empty_root = dir.join("empty");
    fs::create_dir_all(&empty_root).unwrap();
    write(
        &s24_props,
        "[ro.product.model]: [SM-S928B]\n[ro.product.device]: [e3q]\n[ro.board.platform]: [pineapple]\n\
         [ro.soc.model]: [SM8650]\n[ro.soc.manufacturer]: [QTI]\n",
    );
    write(
        &pixel_props,
        "[ro.product.model]: [Pixel 9 Pro]\n[ro.product.device]: [caiman]\n[ro.board.platform]: [zumapro]\n\
         [ro.soc.model]: [Tensor G4]\n[ro.soc.manufacturer]: [Google]\n",
    );
    write(
        &mtk_props,
        "[ro.product.model]: [RMX3151]\n[ro.product.device]: [spaced]\n[ro.board.platform]: [mt6781]\n\
         [ro.soc.model]: [MT6781]\n[ro.soc.manufacturer]: [MediaTek]\n",
    );

    // 1. S24 Ultra with no hw-backend set: 100% unchanged defaults (Samsung everywhere, pen=auto, encoder=auto, no fallback).
    let c = run(&[
        "--image",
        &image,
        "--ram",
        "4G",
        "--set",
        &format!("host-props={}", s24_props.display()),
        "--set",
        &format!("host-root={}", empty_root.display()),
    ])
    .unwrap();
    assert_eq!(c.host.map(|h| h.0.name), Some("galaxy-s24-ultra"));
    assert_eq!(c.hw, HwSettings::default());
    for b in Bridge::ALL {
        assert_eq!(c.hw.choose(b, Backend::Unset), (Backend::Samsung, "the default".to_owned()));
    }
    assert!(!c.hw.fallback_allowed());
    assert_eq!(c.pen, Pen::Auto);
    assert_eq!(c.encoder, Encoder::Auto);
    assert!(!c.ram_giveback && c.ram_prefault && c.ram_lock);

    // 2. S24 Ultra with explicit hw-backend=auto -> stays Samsung everywhere.
    let c = run(&[
        "--image",
        &image,
        "--ram",
        "4G",
        "--hw-backend",
        "auto",
        "--set",
        &format!("host-props={}", s24_props.display()),
        "--set",
        &format!("host-root={}", empty_root.display()),
    ])
    .unwrap();
    for b in Bridge::ALL {
        assert_eq!(c.hw.backend(b, Backend::Unset), Backend::Samsung);
    }

    // 3. Pixel / MediaTek with explicit hw-backend=auto -> resolves to Treble, honoring per-bridge overrides.
    for props in [&pixel_props, &mtk_props] {
        let c = run(&[
            "--image",
            &image,
            "--ram",
            "4G",
            "--hw-backend",
            "auto",
            "--hw-backend-backlight",
            "samsung",
            "--set",
            &format!("host-props={}", props.display()),
            "--set",
            &format!("host-root={}", empty_root.display()),
        ])
        .unwrap();
        assert_eq!(c.hw.backend(Bridge::Thermal, Backend::Unset), Backend::Treble);
        assert_eq!(c.hw.backend(Bridge::Battery, Backend::Unset), Backend::Treble);
        assert_eq!(c.hw.backend(Bridge::Display, Backend::Unset), Backend::Treble);
        assert_eq!(c.hw.backend(Bridge::Wifi, Backend::Unset), Backend::Treble);
        assert_eq!(c.hw.backend(Bridge::Backlight, Backend::Unset), Backend::Samsung);
    }

    // 4. Xiaomi Mi A3 (laurel_sprout, SM6125 / trinket, even with empty ro.soc.model):
    // matches xiaomi-mi-a3 and resolves to Treble defaults without altering S24 Ultra.
    let mia3_props = dir.join("mia3.props");
    write(
        &mia3_props,
        "[ro.product.model]: [Mi A3]\n[ro.product.device]: [laurel_sprout]\n[ro.board.platform]: [trinket]\n\
         [ro.soc.model]: []\n[ro.soc.manufacturer]: []\n",
    );
    let c = run(&[
        "--image",
        &image,
        "--ram",
        "4G",
        "--set",
        &format!("host-props={}", mia3_props.display()),
        "--set",
        &format!("host-root={}", empty_root.display()),
    ])
    .unwrap();
    assert_eq!(c.host.map(|h| h.0.name), Some("xiaomi-mi-a3"));
    assert_eq!(c.gpu, Gpu::Auto);
    assert_eq!(c.panel_fallback, Some(PanelMode { width: 720, height: 1560, hz: 60 }));
    assert!(c.width == 720 && c.height == 1560 && c.scale == 2 && c.hz == 60);
    assert_eq!(c.return_graceful_ms, 4000);
    assert!(!c.astc);
    assert!(c.hw.fallback_allowed());
    for b in Bridge::ALL {
        assert_eq!(c.hw.backend(b, Backend::Unset), Backend::Treble);
    }
    assert!(c.host_line.contains("ONEIOS_BRIGHT_MAX=2047"), "{}", c.host_line);

    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn non_pac_emu_switch_and_unchanged_switches_line() {
    let base_line = Config::default().switches_line();
    assert!(!base_line.contains("non-pac-emu"), "{base_line}");

    let mut c = Config::default();
    assert_eq!(c.non_pac_emu, NonPacEmu::Auto);
    assert_eq!(c.switch_value("non-pac-emu").as_deref(), Some("auto"));
    for (v, expect) in [("0", NonPacEmu::Off), ("1", NonPacEmu::On), ("auto", NonPacEmu::Auto)] {
        assert!(c.set("non-pac-emu", v).is_ok(), "{v}");
        assert_eq!(c.non_pac_emu, expect);
        assert_eq!(c.switch_value("non-pac-emu").as_deref(), Some(v));
        // `line: false`: `switches:` line remains byte-for-byte unchanged across all values.
        assert_eq!(c.switches_line(), base_line);
    }
    for bad in ["yes", "no", "on", "off", "2", ""] {
        assert!(c.set("non-pac-emu", bad).is_err(), "{bad} should be refused");
    }

    // Image xnuhost.conf sets non-pac-emu, and CLI --set overrides it.
    let dir = testdir("non-pac-emu");
    let image = image_set(&dir, "image");
    write(format!("{image}/xnuhost.conf"), "non-pac-emu=1\n");
    let c = run(&["--image", &image, "--ram", "4G"]).unwrap();
    assert_eq!(c.non_pac_emu, NonPacEmu::On);
    let c = run(&["--image", &image, "--ram", "4G", "--set", "non-pac-emu=0"]).unwrap();
    assert_eq!(c.non_pac_emu, NonPacEmu::Off);
    let _ = fs::remove_dir_all(&dir);
}

/// A 2D session (no renderer opened) turns the Adreno accelerator off with oneios-gpu-metal=0 unless the boot arguments
/// name oneios-gpu-metal already; droidvm-gpu-metal=1 of the defaults is outranked by it in the kernel
/// (OneiOSAdreno.cpp reads oneios-gpu-metal first).
#[test]
fn two_d_metal_off_adds_once_and_keeps_an_explicit_value() {
    let mut args = DEFAULT_BOOT_ARGS.to_string();
    assert_eq!(two_d_metal_off(&mut args, BOOT_ARGS_SIZE), Ok(Some("oneios-gpu-metal=0")));
    assert!(args.ends_with(" oneios-gpu-metal=0"), "{args}");
    assert!(args.contains("droidvm-gpu-metal=1"), "the default word stays; the kernel reads oneios-gpu-metal first");
    // A second call (or a later merge) adds nothing.
    let before = args.clone();
    assert_eq!(two_d_metal_off(&mut args, BOOT_ARGS_SIZE), Ok(None));
    assert_eq!(args, before);
    // The PC's test of the accelerator without a renderer: an explicit oneios-gpu-metal=1 wins.
    let mut test = format!("{DEFAULT_BOOT_ARGS} oneios-gpu-metal=1");
    assert_eq!(two_d_metal_off(&mut test, BOOT_ARGS_SIZE), Ok(None));
    assert!(!test.contains("oneios-gpu-metal=0"));
    // A name that only starts like it is not it.
    let mut other = "a=1 oneios-gpu-metalx=1".to_string();
    assert_eq!(two_d_metal_off(&mut other, BOOT_ARGS_SIZE), Ok(Some("oneios-gpu-metal=0")));
    // No room: Err, the text unchanged.
    let mut full = "x".repeat(BOOT_ARGS_SIZE - 4);
    let kept = full.clone();
    assert!(two_d_metal_off(&mut full, BOOT_ARGS_SIZE).is_err());
    assert_eq!(full, kept);
}

#[test]
fn a64_table_setting_and_precedence() {
    let mut c = Config::default();
    assert!(c.a64_table.is_empty());
    assert!(c.set("a64-table", "/data/local/tmp/oneios/config/a64-patch-table.bin").is_ok());
    assert_eq!(c.a64_table, "/data/local/tmp/oneios/config/a64-patch-table.bin");
    assert!(c.given("a64-table"));
    // Path >= 512 bytes is refused without mutating state.
    let too_long = "a".repeat(512);
    assert!(c.set("a64-table", &too_long).is_err());
    assert_eq!(c.a64_table, "/data/local/tmp/oneios/config/a64-patch-table.bin");

    // Image xnuhost.conf sets a64-table, and CLI --set overrides it.
    let dir = testdir("a64-table");
    let image = image_set(&dir, "image");
    write(format!("{image}/xnuhost.conf"), "a64-table=/img/table.bin\n");
    let c = run(&["--image", &image, "--ram", "4G"]).unwrap();
    assert_eq!(c.a64_table, "/img/table.bin");
    let c = run(&["--image", &image, "--ram", "4G", "--set", "a64-table=/cli/table.bin"]).unwrap();
    assert_eq!(c.a64_table, "/cli/table.bin");
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn ram_fit_device_table_overrides_and_s24u_invariance() {
    for key in ["ram-gpu-reserve", "ram-tasks", "ram-tasks-awake", "ram-task-cost", "ram-session-reserve"] {
        assert!(device_key(key), "{key} must be accepted by device_key()");
    }
    let dir = testdir("ram-device-layer");
    let meminfo_path = dir.join("meminfo");
    write(&meminfo_path, "MemTotal: 4194304 kB\nMemAvailable: 2621440 kB\n");
    let meminfo_str = meminfo_path.to_string_lossy().into_owned();

    // Synthetic device layer overriding all 5 RAM fit keys (simulating a 4 GiB phone like Mi A3).
    let mut device = Config::new();
    device.set("ram-gpu-reserve", "0").unwrap();
    device.set("ram-tasks", "240").unwrap();
    device.set("ram-tasks-awake", "80").unwrap();
    device.set("ram-task-cost", "2M").unwrap();
    device.set("ram-session-reserve", "640M").unwrap();

    // 1. Device layer beats built-in defaults when neither CLI nor image sets the keys.
    let mut c = Config::new();
    c.set("ram-meminfo", &meminfo_str).unwrap();
    let image = Config::new();
    c.finish_ram(&image, &device, &|| true).unwrap();
    assert_eq!(c.ram_gpu_reserve, 0);
    assert_eq!(c.ram_tasks, 240);
    assert_eq!(c.ram_tasks_awake, 80);
    assert_eq!(c.ram_task_cost, 2 << 20);
    assert_eq!(c.ram_session_reserve, 640 << 20);
    assert!(c.ram_bytes >= (1 << 30), "4 GiB phone with tuned fit terms fits >= 1 GiB locked RAM");

    // 2. Image conf beats device layer, and CLI beats image conf.
    let mut image2 = Config::new();
    image2.set("ram-gpu-reserve", "64M").unwrap();
    image2.set("ram-tasks", "300").unwrap();
    image2.set("ram-session-reserve", "768M").unwrap();
    let mut c2 = Config::new();
    c2.set("ram-meminfo", &meminfo_str).unwrap();
    c2.set("ram-tasks", "200").unwrap();
    c2.set("ram-task-cost", "3M").unwrap();
    assert!(c2.given_above(&image2, &HwSettings::default(), "ram-tasks", "240"));
    assert!(c2.given_above(&image2, &HwSettings::default(), "ram-gpu-reserve", "0"));
    assert!(!c2.given_above(&image2, &HwSettings::default(), "ram-tasks-awake", "80"));
    c2.finish_ram(&image2, &device, &|| true).unwrap();
    assert_eq!(c2.ram_gpu_reserve, 64 << 20);
    assert_eq!(c2.ram_tasks, 200);
    assert_eq!(c2.ram_tasks_awake, 80);
    assert_eq!(c2.ram_task_cost, 3 << 20);
    assert_eq!(c2.ram_session_reserve, 768 << 20);

    // 3. Valve safety floor still applies to device-supplied ram-session-reserve when locked.
    let mut low_device = Config::new();
    low_device.set("ram-session-reserve", "256M").unwrap();
    let mut c3 = Config::new();
    c3.set("ram", "2G").unwrap();
    c3.set("ram-meminfo", &meminfo_str).unwrap();
    c3.finish_ram(&Config::new(), &low_device, &|| true).unwrap();
    assert_eq!(c3.ram_session_reserve, RAM_UNLOCK_BELOW + RAM_VALVE_MARGIN);

    // 4. Galaxy S24 Ultra host row uses its 2048M session reserve (Boot 15k/15l); other RAM constants stay unchanged.
    let img = image_set(&dir, "image");
    let root = dir.join("root");
    fs::create_dir_all(&root).unwrap();
    let mut s24 = Config::new();
    args(
        &mut s24,
        &[
            "--image",
            &img,
            "--ram",
            "4G",
            "--set",
            &format!("ram-meminfo={meminfo_str}"),
            "--set",
            &format!("host-root={}", root.display()),
            "--set",
            "host-device=galaxy-s24-ultra",
        ],
    )
    .unwrap();
    s24.finish_with(&|| true).unwrap();
    assert_eq!(s24.ram_gpu_reserve, RAM_GPU_RESERVE);
    assert_eq!(s24.ram_tasks, RAM_TASKS);
    assert_eq!(s24.ram_tasks_awake, RAM_TASKS_AWAKE);
    assert_eq!(s24.ram_task_cost, RAM_TASK_COST);
    assert_eq!(s24.ram_session_reserve, 2048 << 20);

    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn input_script_merged_from_user_config_and_cli_override() {
    let dir = testdir("input-script-conf");
    let image = image_set(&dir, "image");
    let data = dir.join("data");
    fs::create_dir_all(&data).unwrap();
    let user_dir = dir.join("config");
    fs::create_dir_all(&user_dir).unwrap();
    let user_conf = user_dir.join("xnuhost.conf");

    // 1. `<stage>/config/xnuhost.conf` sets `input-script=`, which must merge into `Config::input_script`.
    write(&user_conf, "input-script=/data/local/tmp/oneios/config/bench.script\n");
    let c = run(&["--image", &image, "--data", data.to_str().unwrap(), "--ram", "4G"]).unwrap();
    assert_eq!(c.input_script, "/data/local/tmp/oneios/config/bench.script");

    // 2. CLI `--input-script` overrides `<stage>/config/xnuhost.conf`.
    let c = run(&[
        "--image",
        &image,
        "--data",
        data.to_str().unwrap(),
        "--ram",
        "4G",
        "--input-script",
        "/cli/override.script",
    ])
    .unwrap();
    assert_eq!(c.input_script, "/cli/override.script");

    // 3. CLI `--set input-script=...` also overrides `<stage>/config/xnuhost.conf`.
    let c = run(&[
        "--image",
        &image,
        "--data",
        data.to_str().unwrap(),
        "--ram",
        "4G",
        "--set",
        "input-script=/cli/set.script",
    ])
    .unwrap();
    assert_eq!(c.input_script, "/cli/set.script");

    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn keystore_tee_opt_in_owns_the_guest_argument() {
    let dir = testdir("keystore-tee");
    let image = image_set(&dir, "image");
    let base = ["--image", &image];
    let c = run(&base).unwrap();
    assert!(c.keystore_tee_alias.is_none());
    assert!(!boot_arg_named(&c.boot_args, "oneios-keystore-tee"));

    let alias = "oneios.wrap.v1.0123456789abcdef0123456789abcdef";
    let opt = format!("keystore-tee-alias={alias}");
    let on = ["--image", &image, "--set", "bridges=1", "--set", &opt];
    let c = run(&on).unwrap();
    assert_eq!(c.keystore_tee_alias.as_deref(), Some(alias));
    assert!(words(&c.boot_args).any(|word| word == "oneios-keystore-tee=1"));
    assert!(!c.switches_line().contains(alias));

    for bad in [
        "bridges=0",
        "vm-backend=kvm",
        "boot-args-add=oneios-keystore-tee=0",
        "boot-args-add=oneios-bridge=0",
        "boot-args-add=oneios-keystore=0",
        "keystore-tee-alias=invalid",
    ] {
        assert!(run(&[on.as_slice(), &["--set", bad]].concat()).is_err(), "{bad}");
    }
    assert!(run(&[base.as_slice(), &["--boot-args", "-v\toneios-keystore-tee=1"]].concat()).is_err());
    assert!(!boot_arg_named(
        &run(&[on.as_slice(), &["--set", "keystore-tee-alias=off"]].concat()).unwrap().boot_args,
        "oneios-keystore-tee"
    ));
    fs::remove_dir_all(dir).unwrap();
}

#[test]
fn identity_profile_from_the_session_config() {
    let dir = testdir("identity-profile");
    let image = image_set(&dir, "image");
    let data = dir.join("data");
    fs::create_dir_all(&data).unwrap();
    fs::create_dir_all(dir.join("config")).unwrap();
    let base = ["--image", image.as_str(), "--data", data.to_str().unwrap(), "--ram", "4G"];
    // Unset (the default): nothing, so the device tree is the one of before.
    let c = run(&base).unwrap();
    assert!(c.identity_serial.is_none() && c.identity_mlb.is_none() && c.identity_imei.is_none());
    assert!(c.identity_ecid.is_none() && c.identity_udid_version.is_none());
    // From `<stage>/config/xnuhost.conf` (oneios-tool phone identity writes it there).
    write(
        dir.join("config/xnuhost.conf"),
        "identity-serial=BCDFGH2345\nidentity-mlb=BCDFGHJKLMNPQRSTV\nidentity-imei=352099001761481\n\
         identity-ecid=0x1A2B3C4D5E6F\nidentity-model=MXYZ3HN/A\nidentity-udid-version=2\n",
    );
    let c = run(&base).unwrap();
    assert_eq!(c.identity_serial.as_deref(), Some("BCDFGH2345"));
    assert_eq!(c.identity_mlb.as_deref(), Some("BCDFGHJKLMNPQRSTV"));
    assert_eq!(c.identity_imei.as_deref(), Some("352099001761481"));
    assert_eq!(c.identity_ecid, Some(0x1a2b_3c4d_5e6f));
    assert_eq!(c.identity_model.as_deref(), Some("MXYZ3HN/A"));
    assert_eq!(c.identity_udid_version, Some(2));
    assert!(c.conf_warnings.is_empty(), "{:?}", c.conf_warnings);
    // The command line wins, and off is unset.
    let c =
        run(&[&base[..], &["--set", "identity-imei=off", "--set", "identity-serial=ONEIOS16A56"]].concat()).unwrap();
    assert!(c.identity_imei.is_none());
    assert_eq!(c.identity_serial.as_deref(), Some("ONEIOS16A56"));
    // Each rule refuses what the device tree cannot carry, or an IMEI whose check digit is wrong.
    for bad in [
        "identity-serial=short",
        "identity-serial=bcdfgh2345",
        "identity-serial=BCDF-GH2345",
        "identity-mlb=BCDFGH2345",
        "identity-model=XYZ3HN/A",
        "identity-model=MXYZ3HN",
        "identity-imei=352099001761482",
        "identity-imei=35209900176148",
        "identity-ecid=0",
        "identity-ecid=xyz",
        "identity-udid-version=1",
    ] {
        let (k, v) = bad.split_once('=').unwrap();
        assert!(Config::default().set(k, v).is_err(), "{bad}");
    }
    // The line xnuhost logs masks the values to their last four characters.
    let c = run(&base).unwrap();
    let line = c.identity_line(Some(xnuloader::machine::ChipId { unique: 0x1a2b, chip: 0x8150 }));
    assert!(line.contains("imei ***********1481") && !line.contains("352099"), "{line}");
    assert!(line.contains("serial ******2345") && line.contains("ecid identity-ecid"), "{line}");
    assert!(line.contains("model MXYZ3HN/A"), "{line}");
    assert!(line.contains("udid-version 2 (UDID *********************1A2B)"), "{line}");
    assert!(line.contains("production-fuses auto"), "{line}");
    assert!(!line.contains("production-fuses 1"), "{line}");
    assert_eq!(c.identity_production_fuses, ProductionFusesMode::Auto);

    // Explicit identity-production-fuses=1 from session config, overridden by CLI --set identity-production-fuses=0.
    write(dir.join("config/xnuhost.conf"), "identity-serial=BCDFGH2345\nidentity-production-fuses=1\n");
    let c = run(&base).unwrap();
    assert_eq!(c.identity_production_fuses, ProductionFusesMode::On);
    let line = c.identity_line(None);
    assert!(line.contains("production-fuses 1"), "{line}");
    let c = run(&[&base[..], &["--set", "identity-production-fuses=0"]].concat()).unwrap();
    assert_eq!(c.identity_production_fuses, ProductionFusesMode::Off);
    let line = c.identity_line(None);
    assert!(line.contains("production-fuses 0"), "{line}");

    // Legacy boolean spellings remain accepted alongside auto/0/1.
    for (raw, want) in [
        ("auto", ProductionFusesMode::Auto),
        ("0", ProductionFusesMode::Off),
        ("no", ProductionFusesMode::Off),
        ("false", ProductionFusesMode::Off),
        ("off", ProductionFusesMode::Off),
        ("1", ProductionFusesMode::On),
        ("yes", ProductionFusesMode::On),
        ("true", ProductionFusesMode::On),
        ("on", ProductionFusesMode::On),
    ] {
        let mut cfg = Config::default();
        assert!(cfg.set("identity-production-fuses", raw).is_ok(), "{raw}");
        assert_eq!(cfg.identity_production_fuses, want, "{raw}");
    }
    assert!(Config::default().set("identity-production-fuses", "maybe").is_err());
    assert!(Config::default().set("identity-production-fuses", "2").is_err());
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn resolve_production_fuses_guards_activation() {
    let default_args = "-v debug=0x8";

    // Off: always dev-fused, no warning regardless of addon/kernel/boot-args.
    for (has_shim, has_kern, args) in
        [(true, true, default_args), (false, false, "sheng-gpu-addon=0 oneios-appleid-compat=0")]
    {
        let d = resolve_production_fuses(ProductionFusesMode::Off, has_shim, has_kern, args);
        assert!(!d.enabled && !d.missing_shim_warning, "{d:?}");
        assert!(d.reason.contains("identity-production-fuses=0"), "{d:?}");
    }

    // Auto: enabled only when all 4 safety gates pass.
    let d = resolve_production_fuses(ProductionFusesMode::Auto, true, true, default_args);
    assert!(d.enabled && !d.missing_shim_warning, "{d:?}");
    assert!(d.reason.contains("liboneios-activation.dylib"), "{d:?}");

    // Auto: sheng-gpu-addon=0 disables boot addon mount -> stay dev-fused.
    let d = resolve_production_fuses(ProductionFusesMode::Auto, true, true, "-v sheng-gpu-addon=0 debug=0x8");
    assert!(!d.enabled && !d.missing_shim_warning, "{d:?}");
    assert!(d.reason.contains("sheng-gpu-addon=0"), "{d:?}");

    // Auto: oneios-appleid-compat=0 disables injection -> stay dev-fused.
    let d = resolve_production_fuses(ProductionFusesMode::Auto, true, true, "-v oneios-appleid-compat=0");
    assert!(!d.enabled && !d.missing_shim_warning, "{d:?}");
    assert!(d.reason.contains("oneios-appleid-compat=0"), "{d:?}");

    // Repeated boot-args: last occurrence wins; non-matching prefixes do not trigger.
    let d = resolve_production_fuses(
        ProductionFusesMode::Auto,
        true,
        true,
        "oneios-appleid-compat=0 oneios-appleid-compat=1",
    );
    assert!(d.enabled && !d.missing_shim_warning, "{d:?}");
    let d = resolve_production_fuses(
        ProductionFusesMode::Auto,
        true,
        true,
        "oneios-appleid-compat=1\toneios-appleid-compat=0",
    );
    assert!(!d.enabled && !d.missing_shim_warning, "{d:?}");
    let d = resolve_production_fuses(ProductionFusesMode::Auto, true, true, "sheng-gpu-addon=0 sheng-gpu-addon=1");
    assert!(d.enabled && !d.missing_shim_warning, "{d:?}");
    let d = resolve_production_fuses(ProductionFusesMode::Auto, true, true, "sheng-gpu-addon=1 sheng-gpu-addon=0");
    assert!(!d.enabled && !d.missing_shim_warning, "{d:?}");
    let d = resolve_production_fuses(
        ProductionFusesMode::Auto,
        true,
        true,
        "not-sheng-gpu-addon=0 not-oneios-appleid-compat=0",
    );
    assert!(d.enabled && !d.missing_shim_warning, "{d:?}");

    // Auto: old kernel without hosted 0124 -> stay dev-fused.
    let d = resolve_production_fuses(ProductionFusesMode::Auto, true, false, default_args);
    assert!(!d.enabled && !d.missing_shim_warning, "{d:?}");
    assert!(d.reason.contains("0124"), "{d:?}");

    // Auto: boot addon missing addons/liboneios-activation.dylib -> stay dev-fused (issue #109 guard).
    let d = resolve_production_fuses(ProductionFusesMode::Auto, false, true, default_args);
    assert!(!d.enabled && !d.missing_shim_warning, "{d:?}");
    assert!(d.reason.contains("liboneios-activation.dylib"), "{d:?}");

    // On: forced production fuses; warns iff any of the 4 prerequisites is missing.
    let d = resolve_production_fuses(ProductionFusesMode::On, true, true, default_args);
    assert!(d.enabled && !d.missing_shim_warning, "{d:?}");
    for (has_shim, has_kern, args) in [
        (false, true, default_args),
        (true, false, default_args),
        (true, true, "sheng-gpu-addon=0"),
        (true, true, "oneios-appleid-compat=0"),
    ] {
        let d = resolve_production_fuses(ProductionFusesMode::On, has_shim, has_kern, args);
        assert!(d.enabled && d.missing_shim_warning, "{has_shim} {has_kern} {args:?}: {d:?}");
    }
}

#[test]
fn wifi_and_gpu_level_device_defaults() {
    for key in ["wifi", "gpu-level"] {
        assert!(device_key(key), "{key} must be accepted by device_key()");
    }
    // Synthetic device layer supplying wifi=cell and gpu-level=hold.
    let mut device = Config::new();
    device.set("wifi", "cell").unwrap();
    device.set("gpu-level", "hold").unwrap();

    // 1. Device defaults apply when neither CLI nor image gives them.
    let mut c = Config::new();
    let empty_image = Config::new();
    assert!(!c.given_above(&empty_image, &HwSettings::default(), "wifi", "cell"));
    assert!(!c.given_above(&empty_image, &HwSettings::default(), "gpu-level", "hold"));
    c.apply_device_wifi_gpu_level(&empty_image, &device);
    assert_eq!(c.wifi, Wifi::Cell);
    assert_eq!(c.gpu_level, GpuLevel::Hold);

    // 2. Image conf overrides device defaults.
    let mut image = Config::new();
    image.set("wifi", "tap").unwrap();
    image.set("gpu-level", "deadline").unwrap();
    let mut c = Config::new();
    c.wifi = image.wifi;
    c.gpu_level = image.gpu_level;
    assert!(c.given_above(&image, &HwSettings::default(), "wifi", "cell"));
    assert!(c.given_above(&image, &HwSettings::default(), "gpu-level", "hold"));
    c.apply_device_wifi_gpu_level(&image, &device);
    assert_eq!(c.wifi, Wifi::Tap);
    assert_eq!(c.gpu_level, GpuLevel::Deadline);

    // 3. CLI overrides both image conf and device defaults.
    let mut c = Config::new();
    c.set("wifi", "off").unwrap();
    c.set("gpu-level", "deadline").unwrap();
    assert!(c.given_above(&empty_image, &HwSettings::default(), "wifi", "cell"));
    assert!(c.given_above(&empty_image, &HwSettings::default(), "gpu-level", "hold"));
    c.apply_device_wifi_gpu_level(&empty_image, &device);
    assert_eq!(c.wifi, Wifi::Off);
    assert_eq!(c.gpu_level, GpuLevel::Deadline);

    // 4. Galaxy S24 Ultra Takeover keeps Wifi::Auto and defaults to Hold; CLI can override to Deadline.
    let dir = testdir("wifi-gpu-level-s24u");
    let img = image_set(&dir, "image");
    let root = dir.join("root");
    fs::create_dir_all(&root).unwrap();
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    9000000 kB\n");
    let rig = HostRig { image: img, meminfo: meminfo.to_str().unwrap().into(), root: root.to_str().unwrap().into() };
    let props = host_props(&dir, "s24u", "SM-S928B", "SM8650");
    let s24 = rig.finish(Some(&props), None, None).unwrap();
    assert_eq!(s24.wifi, Wifi::Auto);
    assert_eq!(s24.gpu_level, GpuLevel::Hold);
    let s24_deadline = rig.finish(Some(&props), None, Some("gpu-level=deadline")).unwrap();
    assert_eq!(s24_deadline.gpu_level, GpuLevel::Deadline);
    let _ = fs::remove_dir_all(&dir);
}

#[test]
fn s24_takeover_drm_performance_defaults_are_scoped_and_overridable() {
    let dir = testdir("s24-performance");
    let image = image_set(&dir, "image");
    let root = dir.join("root");
    fs::create_dir_all(&root).unwrap();
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal: 11746000 kB\nMemAvailable: 9000000 kB\n");
    let rig = HostRig {
        image: image.clone(),
        meminfo: meminfo.to_str().unwrap().into(),
        root: root.to_str().unwrap().into(),
    };
    for model in ["SM-S928B", "SM-S928U1"] {
        let props = host_props(&dir, model, model, "SM8650");
        let drm = rig.finish(Some(&props), None, Some("display=drm")).unwrap();
        assert!(drm.display_drm_gpu_blit && drm.gpu_kgsl_ui_rb);
        assert_eq!((drm.gpu_level, drm.gpu_anim_hold_ms, drm.cpu_ui_hold_ms), (GpuLevel::Hold, 1200, 250));
        let old_switch = rig.finish(Some(&props), None, None).unwrap();
        assert_eq!(old_switch.display, DisplayBackend::Shm);
        assert!(!old_switch.display_drm_gpu_blit && !old_switch.gpu_kgsl_ui_rb);
        let overrides = rig
            .finish_sets(
                Some(&props),
                None,
                &["display=drm", "gpu-kgsl-ui-rb=0", "display-drm-gpu-blit=0", "display-hz=60", "gpu-level=deadline"],
            )
            .unwrap();
        assert!(!overrides.display_drm_gpu_blit && !overrides.gpu_kgsl_ui_rb);
        assert_eq!((overrides.hz, overrides.gpu_level), (60, GpuLevel::Deadline));
        write(
            PathBuf::from(&image).join("xnuhost.conf"),
            "display=drm\ndisplay-drm-gpu-blit=0\ngpu-kgsl-ui-rb=0\ncpu-ui-hold-ms=175\n",
        );
        let image_override = rig.finish(Some(&props), None, None).unwrap();
        assert!(!image_override.display_drm_gpu_blit && !image_override.gpu_kgsl_ui_rb);
        assert_eq!(image_override.cpu_ui_hold_ms, 175);
        fs::remove_file(PathBuf::from(&image).join("xnuhost.conf")).unwrap();
    }
    let s25 = host_props(&dir, "s25", "SM-S938B", "SM8750");
    let other = rig.finish(Some(&s25), None, Some("display=drm")).unwrap();
    assert!(!other.display_drm_gpu_blit && !other.gpu_kgsl_ui_rb);
    let _ = fs::remove_dir_all(&dir);
}

// Kernel patch 0130 (2026-12-08): a kernel without it takes 1023 bytes; labels go from the end of the last
// oneios-disable-jobs-add= list until the line fits, then the word; a line that still does not fit is refused.
#[test]
fn old_kernel_line() {
    assert_eq!(BOOT_ARGS_SIZE, 4 * BOOT_ARGS_SIZE_OLD_KERNEL);
    let mut short = "-v oneios-disable-jobs-add=a,b".to_string();
    assert_eq!(fit_old_kernel(&mut short, 1024), Ok(vec![]));
    assert_eq!(short, "-v oneios-disable-jobs-add=a,b");
    // 34 bytes: "-v oneios-disable-jobs-add=aa,bb x"
    let mut args = "-v oneios-disable-jobs-add=aa,bb x".to_string();
    assert_eq!(fit_old_kernel(&mut args, 34), Ok(vec!["bb".to_string()]));
    assert_eq!(args, "-v oneios-disable-jobs-add=aa x");
    let mut args = "-v oneios-disable-jobs-add=aa,bb x".to_string();
    assert_eq!(fit_old_kernel(&mut args, 30), Ok(vec!["aa".to_string(), "bb".to_string()]));
    assert_eq!(args, "-v x");
    let mut args = "-v oneios-disable-jobs-add=aa,bb x".to_string();
    assert_eq!(fit_old_kernel(&mut args, 4), Err(NoRoom));
    let mut none = "x".repeat(1024);
    assert_eq!(fit_old_kernel(&mut none, 1024), Err(NoRoom));
    // the S25 Ultra's row on an older kernel: its added jobs go first, never another switch
    let mut s25u = format!("{} oneios-disable-jobs-add=com.apple.PerfPowerServices,com.apple.biomed", "y".repeat(990));
    let dropped = fit_old_kernel(&mut s25u, 1024).unwrap();
    assert_eq!(dropped, ["com.apple.PerfPowerServices", "com.apple.biomed"]);
    assert_eq!(s25u, "y".repeat(990));
}

#[test]
fn s26_gpu_experiments_are_explicit() {
    let mut c = Config::new();
    assert!(!c.s26_gpu_refresh_budget && !c.s26_gpu_blob_prep);
    c.set("s26-gpu-refresh-budget", "1").unwrap();
    assert!(c.s26_gpu_refresh_budget && !c.s26_gpu_blob_prep);
    c.set("s26-gpu-blob-prep", "1").unwrap();
    assert!(c.s26_gpu_refresh_budget && c.s26_gpu_blob_prep);
    c.set("s26-gpu-refresh-budget", "0").unwrap();
    assert!(!c.s26_gpu_refresh_budget && c.s26_gpu_blob_prep);
}

#[test]
fn s25_ultra_perf_defaults_are_scoped_and_reversible() {
    let dir = testdir("s25u-performance");
    let image = image_set(&dir, "host-image");
    let meminfo = dir.join("meminfo");
    write(&meminfo, "MemTotal:       11746000 kB\nMemAvailable:    9000000 kB\n");
    let rig = HostRig { image, meminfo: meminfo.to_str().unwrap().into(), root: dir.to_str().unwrap().into() };
    let s25u = host_props(&dir, "s25u", "SM-S938U", "SM8750");
    let cfg = rig.finish(Some(&s25u), None, None).unwrap();
    assert!(cfg.gpu_frame_offload && cfg.task_trim_pacing);
    let cfg = rig.finish_sets(Some(&s25u), None, &["gpu-frame-offload=0", "task-trim-pacing=0"]).unwrap();
    assert!(!cfg.gpu_frame_offload && !cfg.task_trim_pacing);
    for (name, model, soc) in [
        ("s24u", "SM-S928B", "SM8650"),
        ("s25", "SM-S931B", "SM8750"),
        ("s25p", "SM-S936B", "SM8750"),
        ("s26u", "SM-S948B", "SM8850"),
        ("soc-only", "", "SM8750"),
    ] {
        let other = host_props(&dir, name, model, soc);
        let cfg = rig
            .finish_sets(Some(&other), Some("galaxy-s25-ultra"), &["gpu-frame-offload=1", "task-trim-pacing=1"])
            .unwrap();
        assert!(!cfg.gpu_frame_offload && !cfg.task_trim_pacing);
    }
    fs::remove_dir_all(dir).ok();
}
