//! Hardware checks catalog and output classifier (`oneios-tool checks`), moving tool-specific stdout parsing
//! out of the OneOS app into OneiOS (the owner of `bridgectl`, `gpuctl`, `displayctl`, `brightctl`, `camctl`).
//!
//! - `oneios-tool checks --json`: prints `lib/checks.json` (packed into every runtime package).
//! - `oneios-tool checks classify <id> [--exit N | --missing TOOL | --timeout SEC] [--kv]`: reads the tool's stdout
//!   from stdin and prints either JSON (`{"outcome":"pass|fail|skipped","line":"...","hint":null|"..."}`) or `--kv`
//!   lines (`verdict <outcome> <line>` and optional `hint <hint>`) for `oneios_root.sh`.

use clap::{Args, Subcommand};
use serde_json::{json, Value};
use std::io::{self, Read};

#[derive(Args)]
pub struct ChecksCli {
    /// Print the checks catalog as JSON (`lib/checks.json`)
    #[arg(long)]
    pub json: bool,
    #[command(subcommand)]
    pub command: Option<ChecksCommand>,
}

#[derive(Subcommand)]
pub enum ChecksCommand {
    /// Classify a check run from stdin output
    Classify {
        /// Check id (cpu, gpu, display, haptic, haptic-pattern, audio, bt, brightness, levels, als, camera-list, camera, camera-hal-list, camera-hal)
        id: String,
        /// Tool exit status
        #[arg(long)]
        exit: Option<i32>,
        /// Missing binary name under runtime/bin/
        #[arg(long)]
        missing: Option<String>,
        /// Timeout in seconds when killed at limit
        #[arg(long)]
        timeout: Option<u64>,
        /// Print `verdict <outcome> <line>` (+ optional `hint <hint>`) lines instead of JSON
        #[arg(long)]
        kv: bool,
    },
}

pub struct CheckSpec {
    pub id: &'static str,
    pub title: &'static str,
    pub tool: &'static str,
    pub args: &'static str,
    pub limit_seconds: u32,
    pub notice: Option<&'static str>,
    pub experimental: bool,
    pub picture: bool,
}

pub const ALL: &[CheckSpec] = &[
    CheckSpec { id: "cpu", title: "CPU layout", tool: "bridgectl", args: "cpu", limit_seconds: 15, notice: None, experimental: false, picture: false },
    CheckSpec { id: "gpu", title: "GPU", tool: "gpuctl", args: "", limit_seconds: 120, notice: None, experimental: false, picture: false },
    CheckSpec {
        id: "display",
        title: "Display layer",
        tool: "displayctl",
        args: "test",
        limit_seconds: 30,
        notice: Some("Colour bars with a moving white square cover the whole screen for 5 seconds, then One UI is back."),
        experimental: false,
        picture: false,
    },
    CheckSpec { id: "haptic", title: "Haptics", tool: "bridgectl", args: "haptic 200 1000", limit_seconds: 10, notice: Some("The phone buzzes once."), experimental: false, picture: false },
    CheckSpec { id: "haptic-pattern", title: "Haptics pattern", tool: "bridgectl", args: "haptic-pattern", limit_seconds: 15, notice: Some("The phone buzzes: three taps, then a ramp."), experimental: false, picture: false },
    CheckSpec { id: "audio", title: "Audio", tool: "bridgectl", args: "audio @BIN@/oneios-audio", limit_seconds: 20, notice: Some("A 440 Hz tone plays for 2 seconds at the media volume."), experimental: false, picture: false },
    CheckSpec {
        id: "bt",
        title: "Bluetooth",
        tool: "bridgectl",
        args: "bt",
        limit_seconds: 45,
        notice: Some("Bluetooth has to be off in One UI: the check takes the controller, and One UI's Bluetooth would lose it."),
        experimental: false,
        picture: false,
    },
    CheckSpec { id: "brightness", title: "Brightness", tool: "brightctl", args: "info", limit_seconds: 10, notice: None, experimental: false, picture: false },
    CheckSpec {
        id: "levels",
        title: "Brightness steps",
        tool: "brightctl",
        args: "levels",
        limit_seconds: 30,
        notice: Some("Adaptive brightness has to be off in One UI. The screen steps from very dim to full and back for 12 seconds, then returns to where it was."),
        experimental: false,
        picture: false,
    },
    CheckSpec {
        id: "als",
        title: "Light sensor",
        tool: "brightctl",
        args: "als 10",
        limit_seconds: 25,
        notice: Some("It reads the sensor on the back for 10 seconds: cover the back, then point it at a light."),
        experimental: false,
        picture: false,
    },
    CheckSpec { id: "camera-list", title: "Cameras", tool: "camctl", args: "--backend ndk list", limit_seconds: 30, notice: None, experimental: false, picture: false },
    CheckSpec {
        id: "camera",
        title: "Camera",
        tool: "camctl",
        args: "--backend ndk --camera wide --frames 90 --out @OUT@/camera.png capture",
        limit_seconds: 45,
        notice: Some("The wide camera is used for a few seconds and one picture is kept on this phone. Close One UI's Camera app first."),
        experimental: false,
        picture: true,
    },
    CheckSpec { id: "camera-hal-list", title: "Cameras by the HAL (experimental)", tool: "camctl", args: "--backend hal list", limit_seconds: 30, notice: None, experimental: true, picture: false },
    CheckSpec {
        id: "camera-hal",
        title: "Camera by the HAL (experimental)",
        tool: "camctl",
        args: "-v --backend hal --camera wide --frames 90 --out @OUT@/camera-hal.png capture",
        limit_seconds: 45,
        notice: Some("The wide camera is opened through Samsung's camera HAL directly, which has never been tried on this phone, and one picture is kept. Close One UI's Camera app first."),
        experimental: true,
        picture: true,
    },
];

pub fn by_id(id: &str) -> Option<&'static CheckSpec> {
    ALL.iter().find(|c| c.id == id)
}

pub fn catalog_json() -> Value {
    let list: Vec<Value> = ALL
        .iter()
        .map(|c| {
            json!({
                "id": c.id,
                "title": c.title,
                "tool": c.tool,
                "args": c.args,
                "limit_seconds": c.limit_seconds,
                "notice": c.notice,
                "experimental": c.experimental,
                "picture": c.picture,
            })
        })
        .collect();
    json!({ "version": 1, "checks": list })
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Verdict {
    pub outcome: &'static str, // "pass" | "fail" | "skipped"
    pub line: String,
    pub hint: Option<String>,
}

fn truncate(s: &str, max: usize) -> String {
    s.chars().take(max).collect()
}

fn camera_hint(out: &[&str], hal: bool) -> Option<&'static str> {
    let has = |parts: &[&str]| out.iter().any(|l| parts.iter().all(|p| l.contains(p)));
    if has(&["status -10013"]) {
        Some("cameraserver could not ask system_server: expected in a session, not with One UI running.")
    } else if has(&["hal: no service"]) {
        Some("The camera provider has another instance name on this build (service list | grep camera.provider).")
    } else if has(&["exception -8", "camera status 2"]) {
        Some("The camera is in use (One UI's Camera app, face unlock). Close it and run the check again.")
    } else if has(&["configureStreams", "status 1"]) {
        Some("The HAL refused the stream (size, usage or session parameters). Send the full output.")
    } else if hal && has(&["no frame arrived"]) {
        Some("The HAL's calls back into camctl are refused (dmesg | grep avc).")
    } else if has(&["(black"]) {
        Some("The lens is covered, or the stream is not what it says.")
    } else {
        None
    }
}

fn parse_frames(line: &str) -> Option<(u64, u64)> {
    let rest = line.strip_prefix("frames: ")?;
    let (read_s, after) = rest.split_once(" read, ")?;
    let missed_s = after.split(" missed").next()?;
    Some((read_s.parse().ok()?, missed_s.parse().ok()?))
}

fn parse_cameras(line: &str) -> Option<u64> {
    let rest = line.strip_prefix("back end: ")?;
    let (be, after) = rest.split_once(", ")?;
    if be.is_empty() || !be.bytes().all(|b| b.is_ascii_lowercase()) {
        return None;
    }
    let count_s = after.strip_suffix(" cameras")?;
    count_s.parse().ok()
}

pub fn classify(
    check: &CheckSpec,
    exit: Option<i32>,
    missing: Option<&str>,
    timeout: Option<u64>,
    raw_output: &str,
) -> Verdict {
    let out: Vec<&str> = raw_output.lines().map(|l| l.trim_end()).filter(|l| !l.trim().is_empty()).collect();
    let last = out.last().copied().unwrap_or("");
    let pass = |line: String| Verdict { outcome: "pass", line: truncate(&line, 300), hint: None };
    let fail = |line: String, hint: Option<&str>| Verdict {
        outcome: "fail",
        line: truncate(&line, 300),
        hint: hint.map(str::to_string),
    };
    let first = |prefix: &str| out.iter().copied().find(|l| l.starts_with(prefix));

    if let Some(tool) = missing {
        return Verdict { outcome: "skipped", line: format!("Not in this runtime: bin/{tool}"), hint: None };
    }
    if let Some(s) = timeout {
        let line = if last.is_empty() {
            format!("Ended after {s} s: the tool did not finish")
        } else {
            format!("Ended after {s} s: the tool did not finish (last line: {last})")
        };
        return fail(line, Some("What it changed was put back."));
    }
    let Some(exit) = exit else {
        return fail("No result from root".into(), None);
    };
    if exit == 2 && check.tool != "displayctl" {
        return fail(
            if last.is_empty() { "exit 2".into() } else { last.into() },
            Some(&format!("This runtime's {} does not take this command: stage a newer runtime.", check.tool)),
        );
    }
    if exit > 128 {
        let sig = exit - 128;
        let line = if last.is_empty() {
            format!("{} was ended by signal {sig}", check.tool)
        } else {
            format!("{} was ended by signal {sig} (last line: {last})", check.tool)
        };
        return fail(line, None);
    }

    match check.tool {
        "bridgectl" => {
            if exit == 0 && last == "ok" {
                let line = match check.id {
                    "cpu" => {
                        let parts: Vec<&str> = [first("host: "), first("plan: ")].into_iter().flatten().collect();
                        if parts.is_empty() {
                            "ok".into()
                        } else {
                            parts.join("; ")
                        }
                    }
                    "bt" => {
                        let n = out.iter().filter(|l| l.trim_start().starts_with("<- type")).count();
                        match first("address file: ") {
                            Some(af) => format!("ok: {n} HCI events, {af}"),
                            None => format!("ok: {n} HCI events"),
                        }
                    }
                    _ => "ok".into(),
                };
                pass(line)
            } else {
                let why = if out.len() >= 2 { Some(out[out.len() - 2].trim()) } else { None };
                let line = if last == "failed" {
                    why.map(|w| format!("failed: {w}")).unwrap_or_else(|| "failed".into())
                } else if last.is_empty() {
                    format!("exit {exit}")
                } else {
                    last.into()
                };
                let hint = (check.id == "bt").then_some(
                    "Is Bluetooth off in One UI's settings? The check cannot take a controller One UI holds.",
                );
                fail(line, hint)
            }
        }
        "gpuctl" => {
            if exit == 0 && last == "ok" {
                let line = match first("submit: ").map(|s| s.split(';').next().unwrap_or(s)) {
                    Some(s) if s.len() + 4 <= 200 => format!("{s}: ok"),
                    _ => "ok".into(),
                };
                pass(line)
            } else {
                let line = out
                    .iter()
                    .rev()
                    .copied()
                    .find(|l| l.starts_with("FAILED at:"))
                    .unwrap_or(if last.is_empty() { "" } else { last });
                fail(if line.is_empty() { format!("exit {exit}") } else { line.into() }, None)
            }
        }
        "displayctl" => {
            if exit == 0 && last == "displayctl: ok" {
                let line = out
                    .iter()
                    .rev()
                    .copied()
                    .find(|l| l.starts_with("displayctl: ") && l.contains(" frames in "))
                    .and_then(|l| l.strip_prefix("displayctl: "))
                    .map(|s| format!("ok: {s}"))
                    .unwrap_or_else(|| "ok".into());
                pass(line)
            } else {
                let line = out
                    .iter()
                    .rev()
                    .copied()
                    .find(|l| l.starts_with("displayctl: ") && *l != "displayctl: FAILED")
                    .unwrap_or(if last.is_empty() { "" } else { last });
                fail(if line.is_empty() { format!("exit {exit}") } else { line.into() }, None)
            }
        }
        "brightctl" => {
            let ok = exit == 0 && last == "brightctl: ok";
            let failure = out
                .iter()
                .rev()
                .copied()
                .find(|l| l.starts_with("brightctl: failed"))
                .unwrap_or(if last.is_empty() { "" } else { last });
            let failure_s = if failure.is_empty() { format!("exit {exit}") } else { failure.into() };
            match check.id {
                "brightness" => match first("panel: ") {
                    Some(panel) if ok && panel != "panel: no backlight device" => pass(panel.into()),
                    Some(panel) if ok => fail(panel.into(), Some("The tool found no backlight device it can write.")),
                    None if ok => {
                        fail("no panel line".into(), Some("The tool found no backlight device it can write."))
                    }
                    _ => fail(failure_s, None),
                },
                "levels" => {
                    let restored = first("restored ");
                    let steps = out.iter().filter(|l| l.starts_with("slider ")).count();
                    if ok && restored.is_some() && steps > 0 {
                        pass(format!("ok: {steps} steps, {}", restored.unwrap()))
                    } else if last == "brightctl: stopped" {
                        fail(
                            match restored {
                                Some(r) => format!("stopped before the last step, {r}"),
                                None => "stopped before the last step".into(),
                            },
                            None,
                        )
                    } else if ok {
                        fail("no step was written".into(), None)
                    } else {
                        fail(failure_s, None)
                    }
                }
                _ => {
                    let readings = out.iter().rev().copied().find(|l| l.contains(" readings in "));
                    if ok {
                        let mut parts = vec!["ok"];
                        if let Some(r) = readings {
                            parts.push(r);
                        }
                        if let Some(s) = first("light sensor: ") {
                            parts.push(s);
                        }
                        pass(parts.join(": "))
                    } else {
                        fail(failure_s, readings.map(|_| "The sensor is there and sent nothing."))
                    }
                }
            }
        }
        "camctl" => {
            let hal = check.id.contains("hal");
            let hint = camera_hint(&out, hal);
            if check.picture {
                let frames = out.iter().find_map(|l| parse_frames(l));
                let read = frames.map(|f| f.0).unwrap_or(0);
                let wrote = out.iter().any(|l| l.starts_with("wrote ") && l.ends_with(".png"));
                let picture = first("picture: ");
                if exit == 0 && read > 0 && wrote && picture.is_some_and(|p| p.contains("(black")) {
                    fail(format!("the picture is black: {}", picture.unwrap()), hint)
                } else if exit == 0 && read > 0 && wrote {
                    let mut parts = vec![format!("frames: {read} read, {} missed", frames.unwrap().1)];
                    if let Some(fps) = first("fps: ").and_then(|f| f.split(',').next()) {
                        parts.push(fps.to_string());
                    }
                    if let Some(pic) = picture.and_then(|p| p.strip_prefix("picture: ")) {
                        parts.push(pic.to_string());
                    }
                    pass(parts.join("; "))
                } else {
                    let line = out.iter().rev().copied().find(|l| !l.starts_with("system_server:")).unwrap_or("");
                    fail(if line.is_empty() { format!("exit {exit}") } else { line.into() }, hint)
                }
            } else {
                let cam_line = out.iter().copied().find(|l| parse_cameras(l).is_some());
                let count = cam_line.and_then(parse_cameras).unwrap_or(0);
                if exit == 0 && count > 0 {
                    pass(cam_line.unwrap().into())
                } else if let Some(line) = cam_line {
                    fail(line.into(), Some(hint.unwrap_or("The back end answered with no camera.")))
                } else {
                    let line = out.iter().rev().copied().find(|l| !l.starts_with("system_server:")).unwrap_or("");
                    fail(if line.is_empty() { format!("exit {exit}") } else { line.into() }, hint)
                }
            }
        }
        _ => {
            if exit == 0 {
                pass(if last.is_empty() { "ok".into() } else { last.into() })
            } else {
                fail(if last.is_empty() { format!("exit {exit}") } else { last.into() }, None)
            }
        }
    }
}

pub fn checks_main(cli: ChecksCli) -> i32 {
    match cli.command {
        Some(ChecksCommand::Classify { id, exit, missing, timeout, kv }) => {
            let Some(spec) = by_id(&id) else {
                eprintln!("checks: unknown check '{id}'");
                return 2;
            };
            let mut input = String::new();
            let _ = io::stdin().read_to_string(&mut input);
            let v = classify(spec, exit, missing.as_deref(), timeout, &input);
            if kv {
                println!("verdict {} {}", v.outcome, v.line.replace(['\r', '\n'], " "));
                if let Some(h) = v.hint {
                    println!("hint {}", h.replace(['\r', '\n'], " "));
                }
            } else {
                println!("{}", json!({ "outcome": v.outcome, "line": v.line, "hint": v.hint }));
            }
            0
        }
        None => {
            if cli.json {
                println!("{}", serde_json::to_string_pretty(&catalog_json()).unwrap_or_default());
            } else {
                for c in ALL {
                    println!("{:<16} {:<12} {}", c.id, c.tool, c.title);
                }
            }
            0
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn catalog_has_all_fourteen_checks() {
        let v = catalog_json();
        assert_eq!(v["version"], 1);
        assert_eq!(v["checks"].as_array().unwrap().len(), 14);
        assert!(by_id("camera").unwrap().picture);
        assert!(by_id("camera-hal").unwrap().experimental);
    }

    #[test]
    fn classifies_bridgectl_gpuctl_displayctl_brightctl_camctl() {
        let cpu = classify(by_id("cpu").unwrap(), Some(0), None, None, "host: sm8650\nplan: 8 cores\nok\n");
        assert_eq!(cpu.outcome, "pass");
        assert_eq!(cpu.line, "host: sm8650; plan: 8 cores");

        let gpu_fail = classify(by_id("gpu").unwrap(), Some(1), None, None, "FAILED at: submit: EIO\n");
        assert_eq!(gpu_fail.outcome, "fail");
        assert_eq!(gpu_fail.line, "FAILED at: submit: EIO");

        let disp = classify(
            by_id("display").unwrap(),
            Some(0),
            None,
            None,
            "displayctl: 300 frames in 5.0 s\ndisplayctl: ok\n",
        );
        assert_eq!(disp.outcome, "pass");
        assert_eq!(disp.line, "ok: 300 frames in 5.0 s");

        let levels = classify(
            by_id("levels").unwrap(),
            Some(0),
            None,
            None,
            "slider 10\nslider 20\nrestored 128\nbrightctl: ok\n",
        );
        assert_eq!(levels.outcome, "pass");
        assert_eq!(levels.line, "ok: 2 steps, restored 128");

        let cam_black = classify(
            by_id("camera").unwrap(),
            Some(0),
            None,
            None,
            "frames: 90 read, 0 missed\npicture: 4000x3000 (black)\nwrote /tmp/camera.png\n",
        );
        assert_eq!(cam_black.outcome, "fail");
        assert!(cam_black.hint.unwrap().contains("lens is covered"));

        let cam_ok = classify(
            by_id("camera").unwrap(),
            Some(0),
            None,
            None,
            "frames: 90 read, 0 missed\nfps: 30.0, steady\npicture: 4000x3000 ok\nwrote /tmp/camera.png\n",
        );
        assert_eq!(cam_ok.outcome, "pass");
        assert_eq!(cam_ok.line, "frames: 90 read, 0 missed; fps: 30.0; 4000x3000 ok");

        let missing = classify(by_id("gpu").unwrap(), None, Some("gpuctl"), None, "");
        assert_eq!(missing.outcome, "skipped");
        assert_eq!(missing.line, "Not in this runtime: bin/gpuctl");

        let timeout = classify(by_id("als").unwrap(), None, None, Some(25), "reading...\n");
        assert_eq!(timeout.outcome, "fail");
        assert!(timeout.line.contains("Ended after 25 s"));
    }
}
