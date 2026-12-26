use crate::paths::RepoPaths;
use crate::runner::CommandSpec;

fn oneios_tool_cmd(paths: &RepoPaths, extra_args: Vec<String>, label: impl Into<String>) -> CommandSpec {
    let (program, mut args) = paths.oneios_tool.invocation();
    args.extend(extra_args);
    CommandSpec::new(program, args, label).with_cwd(paths.root.clone())
}

fn push_serial_flag(args: &mut Vec<String>, serial: Option<&str>) {
    if let Some(ser) = serial.filter(|s| !s.trim().is_empty()) {
        args.push("-s".to_string());
        args.push(ser.trim().to_string());
    }
}

fn shell_single_quote(s: &str) -> String {
    format!("'{}'", s.replace('\'', "'\\''"))
}

// ============================================================================
// Samsung / OneOS commands
// ============================================================================

pub fn phone_status(paths: &RepoPaths, serial: Option<&str>) -> CommandSpec {
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.push("status".to_string());
    oneios_tool_cmd(paths, args, "Phone Status")
}

pub fn phone_system_apps(paths: &RepoPaths, serial: Option<&str>, action: &str, label: &str) -> CommandSpec {
    let mut args = vec!["phone".to_owned()];
    push_serial_flag(&mut args, serial);
    args.extend(["system-apps".to_owned(), action.to_owned()]);
    oneios_tool_cmd(paths, args, label)
}

pub fn phone_switch(paths: &RepoPaths, serial: Option<&str>, version_code: Option<&str>) -> CommandSpec {
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.push("switch".to_string());
    if let Some(vc) = version_code.filter(|s| !s.trim().is_empty()) {
        args.push("--version-code".to_string());
        args.push(vc.trim().to_string());
    }
    oneios_tool_cmd(paths, args, "Switch to iOS")
}

pub fn phone_return(paths: &RepoPaths, serial: Option<&str>) -> CommandSpec {
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.push("return".to_string());
    oneios_tool_cmd(paths, args, "Return to One UI")
}

pub fn phone_sums(paths: &RepoPaths, serial: Option<&str>) -> CommandSpec {
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.push("sums".to_string());
    oneios_tool_cmd(paths, args, "Check Staged Checksums")
}

pub fn phone_image_check(paths: &RepoPaths, serial: Option<&str>) -> CommandSpec {
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.push("image-check".to_string());
    oneios_tool_cmd(paths, args, "Verify Staged Image")
}

pub fn phone_display_restart(paths: &RepoPaths, serial: Option<&str>) -> CommandSpec {
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.push("display-restart".to_string());
    oneios_tool_cmd(paths, args, "Restart Display Helper")
}

pub fn phone_stage(paths: &RepoPaths, serial: Option<&str>, kind: &str, dir: &str) -> Result<CommandSpec, String> {
    let trimmed = dir.trim();
    if trimmed.is_empty() {
        return Err("Staging directory path cannot be empty.".to_string());
    }
    if !matches!(kind, "runtime" | "runtime-asis" | "image") {
        return Err(format!("Unsupported stage kind: {kind}"));
    }
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.push("stage".to_string());
    args.push(kind.to_string());
    args.push(trimmed.to_string());
    Ok(oneios_tool_cmd(paths, args, format!("Stage {kind}")))
}

pub fn phone_manifest_stage(paths: &RepoPaths, serial: Option<&str>, dir: &str) -> Result<CommandSpec, String> {
    let trimmed = dir.trim();
    if trimmed.is_empty() {
        return Err("Image/kernel directory path cannot be empty.".to_string());
    }
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.push("manifest".to_string());
    args.push(trimmed.to_string());
    args.push("--stage".to_string());
    Ok(oneios_tool_cmd(paths, args, "Stage & Update Manifest"))
}

pub fn phone_pull_log(paths: &RepoPaths, serial: Option<&str>, out_dir: &str) -> Result<CommandSpec, String> {
    let trimmed = out_dir.trim();
    if trimmed.is_empty() {
        return Err("Output directory for pulled iOS logs cannot be empty.".to_string());
    }
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.push("pull-log".to_string());
    args.push(trimmed.to_string());
    Ok(oneios_tool_cmd(paths, args, "Pull iOS Unified Log"))
}

pub fn phone_conf_show(paths: &RepoPaths, serial: Option<&str>) -> CommandSpec {
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.extend(["conf".to_string(), "show".to_string()]);
    oneios_tool_cmd(paths, args, "Read xnuhost.conf")
}

pub fn phone_conf_set(paths: &RepoPaths, serial: Option<&str>, key: &str, value: &str) -> Result<CommandSpec, String> {
    let k = key.trim();
    let v = value.trim();
    if k.is_empty() || k.contains('=') || k.contains(char::is_whitespace) {
        return Err("Invalid config key name.".to_string());
    }
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.extend(["conf".to_string(), "set".to_string(), format!("{k}={v}")]);
    Ok(oneios_tool_cmd(paths, args, format!("Set {k}={v}")))
}

pub fn phone_conf_unset(paths: &RepoPaths, serial: Option<&str>, key: &str) -> Result<CommandSpec, String> {
    let k = key.trim();
    if k.is_empty() {
        return Err("Config key cannot be empty.".to_string());
    }
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.extend(["conf".to_string(), "unset".to_string(), k.to_string()]);
    Ok(oneios_tool_cmd(paths, args, format!("Unset {k}")))
}

pub fn phone_conf_clear(paths: &RepoPaths, serial: Option<&str>) -> CommandSpec {
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.extend(["conf".to_string(), "clear".to_string()]);
    oneios_tool_cmd(paths, args, "Clear xnuhost.conf")
}

pub fn switches_json(paths: &RepoPaths) -> CommandSpec {
    oneios_tool_cmd(paths, vec!["switches".to_string(), "--json".to_string()], "Load Switch Catalog")
}

pub fn app_cmd(paths: &RepoPaths, serial: Option<&str>, sub: &str, extra: Option<&str>) -> CommandSpec {
    let mut args = vec!["app".to_string()];
    push_serial_flag(&mut args, serial);
    args.push(sub.to_string());
    if let Some(arg) = extra.filter(|s| !s.trim().is_empty()) {
        args.push(arg.trim().to_string());
    }
    oneios_tool_cmd(paths, args, format!("OneOS App: {sub}"))
}

// ============================================================================
// Project Treble / Android One commands
// ============================================================================

pub fn phone_hw_probe(paths: &RepoPaths, serial: Option<&str>, out_dir: &str) -> Result<CommandSpec, String> {
    let trimmed = out_dir.trim();
    if trimmed.is_empty() {
        return Err("Hardware probe output directory cannot be empty.".to_string());
    }
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.extend(["hw".to_string(), trimmed.to_string()]);
    Ok(oneios_tool_cmd(paths, args, "Hardware Readiness Probe (phone hw)"))
}

pub fn bridgectl_treble_probe(paths: &RepoPaths, serial: Option<&str>) -> CommandSpec {
    let mut args = Vec::new();
    push_serial_flag(&mut args, serial);
    args.push("shell".to_string());
    args.push(
        "if [ \"$(id -u)\" = 0 ]; then /data/local/tmp/oneios/runtime/bin/bridgectl treble; else su -c '/data/local/tmp/oneios/runtime/bin/bridgectl treble'; fi".to_string(),
    );
    CommandSpec::new("adb", args, "Treble HAL Probe (bridgectl treble)").with_cwd(paths.root.clone())
}

pub fn treble_live_telemetry(paths: &RepoPaths, serial: Option<&str>) -> CommandSpec {
    let mut args = Vec::new();
    push_serial_flag(&mut args, serial);
    args.push("shell".to_string());
    args.push(concat!(
        "echo '=== Treble Boot Status ==='; ",
        "echo \"slot:       $(getprop ro.boot.slot_suffix)\"; ",
        "echo \"standalone: $(getprop ro.oneios.treble.standalone)\"; ",
        "echo \"model:      $(getprop ro.product.model) ($(getprop ro.product.device))\"; ",
        "echo \"uid:        $(id -u)\"; ",
        "echo \"xnuhost:    $(pidof xnuhost || echo not-running)\"; ",
        "echo '=== Live Logs ==='; ",
        "ls -lh /data/local/tmp/oneios/logs/*.log /data/local/tmp/oneios/session/*.log 2>/dev/null || true; ",
        "echo '=== Recent Boot Milestones ==='; ",
        "grep -E 'guest ready|first frame|frame:|metal2vulkan|kgsl|panic\\(|fatal|SIGILL|oneios-cpu:' /data/local/tmp/oneios/logs/xnuhost.log 2>/dev/null | tail -n 15 || true"
    ).to_string());
    CommandSpec::new("adb", args, "Treble Boot Live Telemetry").with_cwd(paths.root.clone())
}

pub fn a64_selftest(paths: &RepoPaths) -> CommandSpec {
    oneios_tool_cmd(paths, vec!["a64".to_string(), "selftest".to_string()], "A64 Non-PAC Lowering Selftest")
}

pub fn a64_lower_runtime_table(paths: &RepoPaths, cache_path: &str, table_out: &str) -> Result<CommandSpec, String> {
    let cache = cache_path.trim();
    let out = table_out.trim();
    if cache.is_empty() {
        return Err("dyld shared cache path (--cache) is required.".to_string());
    }
    if out.is_empty() {
        return Err("Output a64-patch-table.bin path (--runtime-table) is required.".to_string());
    }
    Ok(oneios_tool_cmd(
        paths,
        vec![
            "a64".to_string(),
            "lower".to_string(),
            "--cache".to_string(),
            cache.to_string(),
            "--runtime-table".to_string(),
            out.to_string(),
        ],
        "Generate a64-patch-table.bin",
    ))
}

pub fn stage_a64_table(paths: &RepoPaths, serial: Option<&str>, local_table: &str) -> Result<CommandSpec, String> {
    let table = local_table.trim();
    if table.is_empty() {
        return Err("Local a64-patch-table.bin path cannot be empty.".to_string());
    }
    let mut args = Vec::new();
    push_serial_flag(&mut args, serial);
    args.extend([
        "push".to_string(),
        table.to_string(),
        "/data/local/tmp/oneios/config/a64-patch-table.bin".to_string(),
    ]);
    Ok(CommandSpec::new("adb", args, "Stage a64-patch-table.bin").with_cwd(paths.root.clone()))
}

pub fn treble_standalone(
    paths: &RepoPaths,
    serial: Option<&str>,
    action: &str,
    cpus: Option<&str>,
    ram: Option<&str>,
    table: Option<&str>,
) -> Result<CommandSpec, String> {
    if !matches!(action, "start" | "stop" | "status") {
        return Err(format!("Unknown standalone action: {action}"));
    }
    let script = paths.script("scripts/phone/treble-standalone.sh");
    let mut args = vec![script.display().to_string()];
    if let Some(ser) = serial.filter(|s| !s.trim().is_empty()) {
        args.push("--serial".to_string());
        args.push(ser.trim().to_string());
    }
    args.push(action.to_string());
    if action == "start" {
        if let Some(c) = cpus.filter(|s| !s.trim().is_empty()) {
            args.push("--cpus".to_string());
            args.push(c.trim().to_string());
        }
        if let Some(r) = ram.filter(|s| !s.trim().is_empty()) {
            args.push("--ram".to_string());
            args.push(r.trim().to_string());
        }
        if let Some(t) = table.filter(|s| !s.trim().is_empty()) {
            args.push("--table".to_string());
            args.push(t.trim().to_string());
        }
    }
    Ok(CommandSpec::new("sh", args, format!("Treble Standalone: {action}")).with_cwd(paths.root.clone()))
}

pub fn treble_gsi(
    paths: &RepoPaths,
    serial: Option<&str>,
    action: &str,
    reboot: bool,
    export_out: Option<&str>,
) -> Result<CommandSpec, String> {
    if !matches!(action, "install-slot-b" | "switch-ios" | "switch-android" | "mark-good" | "export-img") {
        return Err(format!("Unknown GSI action: {action}"));
    }
    let script = paths.script("scripts/treble/build-gsi.sh");
    let mut args = vec![script.display().to_string()];
    if let Some(ser) = serial.filter(|s| !s.trim().is_empty()) {
        args.push("--serial".to_string());
        args.push(ser.trim().to_string());
    }
    if reboot && matches!(action, "install-slot-b" | "switch-ios" | "switch-android") {
        args.push("--reboot".to_string());
    }
    args.push(action.to_string());
    if action == "export-img" {
        let out = export_out
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .ok_or_else(|| "export-img requires an output .img path.".to_string())?;
        args.push(out.to_string());
    }
    Ok(CommandSpec::new("sh", args, format!("Treble GSI: {action}")).with_cwd(paths.root.clone()))
}

// ============================================================================
// Build Studio commands
// ============================================================================

pub fn build_oneios_tool(paths: &RepoPaths) -> CommandSpec {
    CommandSpec::new(
        "cargo",
        vec![
            "build".to_string(),
            "--release".to_string(),
            "--manifest-path".to_string(),
            paths.oneios_tool_manifest().display().to_string(),
        ],
        "Build oneios-tool (Release)",
    )
    .with_cwd(paths.root.clone())
}

/// Build every hosted-iOS dependency and the final image with one progress stream.
pub fn build_everything(paths: &RepoPaths) -> CommandSpec {
    oneios_tool_cmd(
        paths,
        ["build", "--progress", "json", "all", "--profile", "24B156"].map(str::to_owned).to_vec(),
        "Build Complete iOS 27.2.1 Runtime and Image",
    )
}

pub fn build_runtime(paths: &RepoPaths, stage_dir: &str) -> Result<CommandSpec, String> {
    let stage = stage_dir.trim();
    if stage.is_empty() {
        return Err("Runtime stage directory cannot be empty.".to_string());
    }
    Ok(oneios_tool_cmd(
        paths,
        ["build", "--progress", "json", "runtime", stage].map(str::to_owned).to_vec(),
        "Build Android Runtime",
    ))
}

/// Validates `HOSTED_OUT` so `kernel/build-hosted.sh` NEVER uses the default shared build tree.
pub fn validate_hosted_out(name: &str) -> Result<String, String> {
    let trimmed = name.trim();
    if trimmed.is_empty() {
        return Err("HOSTED_OUT is required (never build into the default kernel tree).".to_string());
    }
    if matches!(trimmed, "default" | "current-hosted" | "." | "..") {
        return Err(format!("HOSTED_OUT='{trimmed}' is reserved; choose a distinct build name (e.g. 'gui-test')."));
    }
    if !trimmed.chars().all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_' || c == '.') {
        return Err("HOSTED_OUT must contain only ASCII letters, digits, '-', '_', or '.'.".to_string());
    }
    Ok(trimmed.to_string())
}

pub fn build_hosted_kernel(paths: &RepoPaths, hosted_out: &str) -> Result<CommandSpec, String> {
    let valid_out = validate_hosted_out(hosted_out)?;
    Ok(oneios_tool_cmd(
        paths,
        ["build", "--progress", "json", "kernel", "--no-prelink", "--out", &valid_out].map(str::to_owned).to_vec(),
        "Build Hosted XNU",
    ))
}

pub fn build_prelink(paths: &RepoPaths, kernel_macho: &str) -> Result<CommandSpec, String> {
    let kernel = kernel_macho.trim();
    if kernel.is_empty() {
        return Err("Path to hosted xnu.macho is required for prelink.".to_string());
    }
    let record = paths.root.join(format!("{kernel}.build.json"));
    let profile = match std::fs::read(&record) {
        Ok(bytes) => {
            let metadata: serde_json::Value =
                serde_json::from_slice(&bytes).map_err(|e| format!("{}: {e}", record.display()))?;
            metadata
                .get("profile")
                .and_then(serde_json::Value::as_str)
                .ok_or_else(|| format!("{} is missing its kernel profile", record.display()))?
                .to_owned()
        }
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => "24B156".to_owned(),
        Err(e) => return Err(format!("{}: {e}", record.display())),
    };
    Ok(oneios_tool_cmd(
        paths,
        ["build", "--progress", "json", "kernel", "--kernel", kernel, "--profile", &profile, "--out", "gui-prelink"]
            .map(str::to_owned)
            .to_vec(),
        "Build Prelinked Kernel (kernel.kc)",
    ))
}

pub fn build_image(paths: &RepoPaths, profile: &str, kernel_kc: &str) -> Result<CommandSpec, String> {
    let prof = profile.trim();
    if prof.is_empty() {
        return Err("Image profile TOML path is required.".to_string());
    }
    let mut args = ["build", "--progress", "json", "image", prof, "--repo", ".", "--no-fetch", "--pack"]
        .map(str::to_owned)
        .to_vec();
    let kc = kernel_kc.trim();
    if kc.is_empty() {
        args.push("--no-kernel".to_string());
    } else {
        args.push("--kernel-kc".to_string());
        args.push(kc.to_string());
    }
    Ok(oneios_tool_cmd(paths, args, "Build iOS Image Set"))
}

pub fn test_runtime_host(paths: &RepoPaths) -> CommandSpec {
    let script = paths.script("runtime/host-tests.sh");
    CommandSpec::new("sh", vec![script.display().to_string()], "Runtime Fast Host Tests (no QEMU)")
        .with_cwd(paths.root.clone())
}

pub fn test_kernel_host(paths: &RepoPaths) -> CommandSpec {
    let script = paths.script("kernel/tests/host.sh");
    CommandSpec::new("sh", vec![script.display().to_string()], "Kernel Fast Host Tests").with_cwd(paths.root.clone())
}

pub fn test_oneios_tool(paths: &RepoPaths) -> CommandSpec {
    CommandSpec::new(
        "cargo",
        vec![
            "test".to_string(),
            "--release".to_string(),
            "--manifest-path".to_string(),
            paths.oneios_tool_manifest().display().to_string(),
        ],
        "Test oneios-tool",
    )
    .with_cwd(paths.root.clone())
}

// ============================================================================
// Live & Historical Logs & Diagnostics commands
// ============================================================================

/// Stream a specific absolute log path on the phone in real time (`tail -n N -F`),
/// transparently handling both `adb root` (uid=0, e.g. Treble Boot) and `su -c` (OneOS).
pub fn phone_log_follow_path(
    paths: &RepoPaths,
    serial: Option<&str>,
    remote_path: &str,
    tail_lines: usize,
) -> CommandSpec {
    let q = shell_single_quote(remote_path);
    let inner = format!(
        "if [ ! -f {q} ]; then echo \"oneios-gui: log file not found on phone: {remote_path}\" >&2; exit 2; fi; \
         tail -n {tail_lines} -F {q}"
    );
    let shell_cmd = format!("if [ \"$(id -u)\" = 0 ]; then {inner}; else su -c {}; fi", shell_single_quote(&inner));
    let mut args = Vec::new();
    push_serial_flag(&mut args, serial);
    args.push("shell".to_string());
    args.push(shell_cmd);
    let short_name = remote_path.rsplit('/').next().unwrap_or(remote_path);
    CommandSpec::new("adb", args, format!("Follow Live: {short_name}")).with_cwd(paths.root.clone())
}

/// Smart live log follower: routes named logs (`xnuhost`, `treble-init`, `display`, `switch`, etc.)
/// through `oneios-tool phone log --follow` (which resolves both OneOS `session/` and Treble `logs/`
/// and automatically reconnects across adb drops / log rotations), while supporting direct absolute
/// remote paths and live `dmesg`.
pub fn phone_log_follow(paths: &RepoPaths, serial: Option<&str>, file_name: &str, tail_lines: usize) -> CommandSpec {
    if file_name == "dmesg" {
        return phone_dmesg_follow(paths, serial, tail_lines);
    }
    if let Some(rel) = file_name.strip_prefix("/data/local/tmp/oneios/")
        && matches!(
            rel,
            "session/xnuhost.log"
                | "session/ioslog.log"
                | "logs/xnuhost.log"
                | "logs/xnuhost.prev.log"
                | "logs/xnuhost-prev.log"
                | "logs/ioslog.log"
                | "logs/ioslog.prev.log"
                | "logs/treble-init.log"
                | "logs/display.log"
                | "logs/display-prev.log"
                | "control/display.log"
                | "switch.log"
                | "return.log"
        )
    {
        let file_arg = match rel {
            "session/xnuhost.log" => "xnuhost",
            "session/ioslog.log" => "ioslog",
            "logs/treble-init.log" => "treble-init",
            "control/display.log" => "display",
            "switch.log" => "switch",
            "return.log" => "return",
            other => other,
        };
        let mut args = vec!["phone".to_string()];
        push_serial_flag(&mut args, serial);
        args.extend([
            "log".to_string(),
            "--file".to_string(),
            file_arg.to_string(),
            "--tail".to_string(),
            tail_lines.to_string(),
            "--follow".to_string(),
        ]);
        return oneios_tool_cmd(paths, args, format!("Follow Live: {file_arg}"));
    }
    if file_name.starts_with('/') {
        return phone_log_follow_path(paths, serial, file_name, tail_lines);
    }

    let clean = file_name.trim().trim_end_matches(".log");
    let target_name = if clean.is_empty() { "xnuhost" } else { clean };
    let mut args = vec!["phone".to_string()];
    push_serial_flag(&mut args, serial);
    args.extend([
        "log".to_string(),
        "--file".to_string(),
        target_name.to_string(),
        "--tail".to_string(),
        tail_lines.to_string(),
        "--follow".to_string(),
    ]);
    oneios_tool_cmd(paths, args, format!("Follow Phone Log ({target_name})"))
}

/// Stream Linux kernel `dmesg` live from the connected device.
pub fn phone_dmesg_follow(paths: &RepoPaths, serial: Option<&str>, tail_lines: usize) -> CommandSpec {
    let inner = format!("dmesg | tail -n {tail_lines}; dmesg -w 2>/dev/null || true");
    let shell_cmd = format!("if [ \"$(id -u)\" = 0 ]; then {inner}; else su -c {}; fi", shell_single_quote(&inner));
    let mut args = Vec::new();
    push_serial_flag(&mut args, serial);
    args.push("shell".to_string());
    args.push(shell_cmd);
    CommandSpec::new("adb", args, "Follow Kernel dmesg").with_cwd(paths.root.clone())
}

pub fn log_analyze(paths: &RepoPaths, subcommand: &str, log_path: &str) -> Result<CommandSpec, String> {
    if !matches!(subcommand, "summary" | "timeline" | "gpu" | "cpu" | "display" | "perf" | "stacks" | "panic" | "pen") {
        return Err(format!("Unsupported log analyzer: {subcommand}"));
    }
    let path = log_path.trim();
    if path.is_empty() {
        return Err("Select or pull a log file before running an analyzer.".to_string());
    }
    Ok(oneios_tool_cmd(
        paths,
        vec!["log".to_string(), subcommand.to_string(), path.to_string()],
        format!("Analyze Log: {subcommand}"),
    ))
}

pub fn ioslog_analyze(paths: &RepoPaths, subcommand: &str, source_path: &str) -> Result<CommandSpec, String> {
    if !matches!(subcommand, "health" | "keyboard" | "haptics" | "boots") {
        return Err(format!("Unsupported ioslog subcommand: {subcommand}"));
    }
    let path = source_path.trim();
    if path.is_empty() {
        return Err("Provide a data.img, .logarchive, or pulled ioslog path.".to_string());
    }
    Ok(oneios_tool_cmd(
        paths,
        vec!["ioslog".to_string(), subcommand.to_string(), path.to_string()],
        format!("iOS Unified Log: {subcommand}"),
    ))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::PathBuf;

    fn dummy_paths() -> RepoPaths {
        RepoPaths {
            root: PathBuf::from("/repo"),
            oneios_tool: crate::paths::OneiosToolBin::Binary(PathBuf::from("/repo/bin/oneios-tool")),
        }
    }

    #[test]
    fn complete_build_uses_one_progress_stream() {
        let command = build_everything(&dummy_paths());
        assert_eq!(command.args, ["build", "--progress", "json", "all", "--profile", "24B156"]);
    }

    #[test]
    fn enforces_non_empty_non_default_hosted_out() {
        let paths = dummy_paths();
        assert!(build_hosted_kernel(&paths, "").is_err());
        assert!(build_hosted_kernel(&paths, "   ").is_err());
        assert!(build_hosted_kernel(&paths, "default").is_err());
        assert!(build_hosted_kernel(&paths, "current-hosted").is_err());
        assert!(build_hosted_kernel(&paths, "bad/name").is_err());

        let ok = build_hosted_kernel(&paths, "gui-24A446").unwrap();
        assert_eq!(ok.args, ["build", "--progress", "json", "kernel", "--no-prelink", "--out", "gui-24A446"]);
    }

    #[test]
    fn builds_treble_gsi_and_standalone_commands() {
        let paths = dummy_paths();
        let gsi = treble_gsi(&paths, Some("abc123"), "install-slot-b", false, None).unwrap();
        assert_eq!(gsi.args, vec!["/repo/scripts/treble/build-gsi.sh", "--serial", "abc123", "install-slot-b"]);

        let gsi_reboot = treble_gsi(&paths, Some("abc123"), "switch-ios", true, None).unwrap();
        assert!(gsi_reboot.args.contains(&"--reboot".to_string()));

        let standalone = treble_standalone(
            &paths,
            Some("abc123"),
            "start",
            Some("8"),
            Some("2560M"),
            Some("/data/local/tmp/oneios/config/a64-patch-table.bin"),
        )
        .unwrap();
        assert!(standalone.args.contains(&"--cpus".to_string()));
        assert!(standalone.args.contains(&"--ram".to_string()));
        assert!(standalone.args.contains(&"--table".to_string()));
    }

    #[test]
    fn builds_samsung_and_conf_commands() {
        let paths = dummy_paths();
        let sw = phone_switch(&paths, Some("R5C1"), Some("580"));
        assert_eq!(sw.args, vec!["phone", "-s", "R5C1", "switch", "--version-code", "580"]);

        let set = phone_conf_set(&paths, Some("R5C1"), "wifi", "auto").unwrap();
        assert_eq!(set.args, vec!["phone", "-s", "R5C1", "conf", "set", "wifi=auto"]);
        assert!(phone_conf_set(&paths, None, "bad=key", "1").is_err());
    }

    #[test]
    fn smart_live_log_follow_routes_through_oneios_tool_and_keeps_direct_fallback() {
        let paths = dummy_paths();
        let follow = phone_log_follow(&paths, Some("514dc63dc64d"), "xnuhost", 400);
        assert_eq!(follow.program, "/repo/bin/oneios-tool");
        assert_eq!(
            follow.args,
            vec!["phone", "-s", "514dc63dc64d", "log", "--file", "xnuhost", "--tail", "400", "--follow"]
        );

        let treble_init =
            phone_log_follow(&paths, Some("514dc63dc64d"), "/data/local/tmp/oneios/logs/treble-init.log", 200);
        assert_eq!(treble_init.program, "/repo/bin/oneios-tool");
        assert!(treble_init.args.contains(&"treble-init".to_string()));
        assert!(treble_init.args.contains(&"--follow".to_string()));

        let ioslog_session = phone_log_follow(&paths, Some("R5C1"), "/data/local/tmp/oneios/session/ioslog.log", 300);
        assert_eq!(ioslog_session.program, "/repo/bin/oneios-tool");
        assert_eq!(
            ioslog_session.args,
            vec!["phone", "-s", "R5C1", "log", "--file", "ioslog", "--tail", "300", "--follow"]
        );

        let ioslog_treble =
            phone_log_follow(&paths, Some("514dc63dc64d"), "/data/local/tmp/oneios/logs/ioslog.log", 250);
        assert_eq!(ioslog_treble.program, "/repo/bin/oneios-tool");
        assert!(ioslog_treble.args.contains(&"logs/ioslog.log".to_string()));
        assert!(ioslog_treble.args.contains(&"--follow".to_string()));

        let ioslog_prev =
            phone_log_follow(&paths, Some("514dc63dc64d"), "/data/local/tmp/oneios/logs/ioslog.prev.log", 250);
        assert_eq!(ioslog_prev.program, "/repo/bin/oneios-tool");
        assert!(ioslog_prev.args.contains(&"logs/ioslog.prev.log".to_string()));

        let ioslog_kind = phone_log_follow(&paths, Some("R5C1"), "ioslog", 400);
        assert_eq!(
            ioslog_kind.args,
            vec!["phone", "-s", "R5C1", "log", "--file", "ioslog", "--tail", "400", "--follow"]
        );

        let arbitrary = phone_log_follow(&paths, Some("514dc63dc64d"), "/data/local/tmp/custom.log", 100);
        assert_eq!(arbitrary.program, "adb");
        assert!(arbitrary.args[3].contains("/data/local/tmp/custom.log"));
        assert!(arbitrary.args[3].contains("tail -n 100 -F"));
    }
}
