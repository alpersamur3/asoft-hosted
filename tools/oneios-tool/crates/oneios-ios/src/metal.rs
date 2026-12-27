//! The Metal plug-in build's own steps (userland/metal/build.sh), which were inline Python until 2026-11-21:
//! `stage-edit` (the staged copy's changes against upstream, each said), `record` (NativeAdrenoMetal.build.json)
//! and `gpuaddon` (the bundle as the kernel.kc.gpuaddon sidecar). The kernel base's build scripts that build.sh
//! runs (Droid-VM-UniXNU's build-turnip-darwin.py, build-adreno-metal-bridge.py, build-adreno-metal-plugin.py)
//! are that project's Python, not ours.

use anyhow::{anyhow, bail, Context, Result};
use oneios_json::{Map, Value};
use std::path::Path;

use crate::addon as boot_addon;

/// Replace the one `old` of `path` (under `root`) by `new`, for each pair, and say why.
fn edit(root: &Path, path: &str, pairs: &[(&str, String, &str)]) -> Result<()> {
    let file = root.join(path);
    let mut text = std::fs::read_to_string(&file).with_context(|| file.display().to_string())?;
    for (old, new, why) in pairs {
        if text.matches(old).count() != 1 {
            bail!("{path} no longer has exactly one {old:?}");
        }
        text = text.replacen(old, new, 1);
        println!("metal: staged {path}: {why}");
    }
    std::fs::write(&file, text)?;
    Ok(())
}

fn is_hex(c: char) -> bool {
    c.is_ascii_hexdigit()
}

/// Every `from` of `text` that no hex digit follows, replaced by `to` (Python's `re.subn(re.escape(from) +
/// r'(?![0-9a-fA-F])', to, text)`). Returns the text and the count.
pub fn replace_address(text: &str, from: &str, to: &str) -> (String, usize) {
    let mut out = String::with_capacity(text.len());
    let (mut rest, mut n) = (text, 0);
    while let Some(i) = rest.find(from) {
        let after = &rest[i + from.len()..];
        out.push_str(&rest[..i]);
        if after.chars().next().is_some_and(is_hex) {
            out.push_str(from);
        } else {
            out.push_str(to);
            n += 1;
        }
        rest = after;
    }
    out.push_str(rest);
    (out, n)
}

fn s<'a>(v: &'a serde_json::Value, key: &str) -> Result<&'a str> {
    v.get(key).and_then(|x| x.as_str()).ok_or_else(|| anyhow!("the hooks file: no string {key:?} in {v}"))
}

/// The line of build-turnip-darwin.py that writes the meson cross file's compile and link arguments.
const TURNIP_CROSS_ARGS: &str =
    r"''.join('%s = %r\n' % (k, flags) for k in ('c_args', 'cpp_args', 'objc_args', 'c_link_args',";
/// The same line with `-D_DARWIN_C_SOURCE` in the three compile arguments (not the link ones).
const TURNIP_CROSS_ARGS_DARWIN: &str = r"''.join('%s = %r\n' % (k, flags + ([] if 'link' in k else ['-D_DARWIN_C_SOURCE'])) for k in ('c_args', 'cpp_args', 'objc_args', 'c_link_args',";
/// Why. flex 2.6.10 (Arch, 2026-11) writes `#define _POSIX_C_SOURCE 1` into every scanner it makes (for
/// fileno()); flex 2.6.4 (macOS's /usr/bin/flex, and the laptop's until 2026-11) does not. With _POSIX_C_SOURCE and
/// no _DARWIN_C_SOURCE, Darwin's sys/cdefs.h lowers __DARWIN_C_LEVEL, and dlfcn.h hides Dl_info and dladdr, which
/// Mesa's disk_cache.h (included by ir3_lexer.c) uses. _DARWIN_C_SOURCE keeps the full Darwin level: what every
/// file that defines no POSIX level gets anyway, so the other files compile as before.
const TURNIP_CROSS_ARGS_WHY: &str =
    "Mesa's cross c/cpp/objc args get -D_DARWIN_C_SOURCE (flex 2.6.10's scanners define _POSIX_C_SOURCE, which hides Darwin's Dl_info from ir3_lexer.c)";

/// OneiOS-owned additions applied after the public UniXNU pin's patch list, in order.
/// Used for both Rust staging and the generated compiler manifest.
pub const MESA_PATCHES: &[&str] = &[
    "trace-turnip-init.patch",
    // userland/metal/turnip-idle-bo-cache.patch: the idle trim of Turnip's BO cache, applied after the trace patch.
    "turnip-idle-bo-cache.patch",
    // userland/metal/turnip-submit-split.patch (Droid-VM/UniXNU fb9fb47): a kernel submission ends only where a
    // command buffer begins, after the idle one.
    "turnip-submit-split.patch",
    // userland/metal/turnip-clear-unused-sp-xs-bases.patch (Mesa 78fd465c, CHIP >= A8XX): clear unused SP_xS_BASEs.
    "turnip-clear-unused-sp-xs-bases.patch",
    // userland/metal/turnip-a8xx-no-fs-tex-prefetch.patch (CHIP.A8XX): disable has_fs_tex_prefetch on a8xx_base (Adreno 830).
    "turnip-a8xx-no-fs-tex-prefetch.patch",
    // userland/metal/turnip-a8xx-bindless-invalidate.patch (CHIP >= A8XX): emit SP_{GFX,CS}_BINDLESS_INVALIDATE on descriptor bind / init / r3d.
    "turnip-a8xx-bindless-invalidate.patch",
    // userland/metal/turnip-a830-double-pvtmem.patch (Mesa 791d6d0f, QCTDD10982019, a8xx gen1 only): double per-SP size of per-wave private memory layout.
    "turnip-a830-double-pvtmem.patch",
    // userland/metal/turnip-gmem-mutable-swap.patch: GMEM swap fixup, linear view->is_mutable, unpadded attachments, lazy BO GMEM preference.
    "turnip-gmem-mutable-swap.patch",
    // userland/metal/turnip-darwin-lazy-mappable-and-ro.patch: lazy BLOB_FLAG_MAPPABLE on BoAlloc, "map"/"idl"/"act" GEM_SET_NAME hints, MSM_BO_GPU_READONLY propagation.
    "turnip-darwin-lazy-mappable-and-ro.patch",
    // userland/metal/turnip-descriptor-set-align.patch (Mesa cd38201d): 64-byte bindless descriptor-set alignment + alloc_high=false on reset.
    "turnip-descriptor-set-align.patch",
    // userland/metal/turnip-dynamic-feedback-gmem.patch: prevent tu6_draw_common early exit skipping dynamic feedback-loop disable_gmem on Adreno 750.
    "turnip-dynamic-feedback-gmem.patch",
    // userland/metal/turnip-a750-sysmem-clear-coherency.patch: Adreno 750 has_generic_clear SYSMEM CCU flush + conditional BLIT cache clean.
    "turnip-a750-sysmem-clear-coherency.patch",
    // userland/metal/turnip-a750-sysmem-prim-mode.patch: Adreno 750 dynamic FLUSH_PER_OVERLAP override on dynamic feedback / input-attachment draws.
    "turnip-a750-sysmem-prim-mode.patch",
    // emiliauh/OneiOS fa97c5b76: bind each client to the address range returned by its live connection.
    "turnip-darwin-device-va-refresh.patch",
    "turnip-darwin-live-va-diagnostic.patch",
    // userland/metal/turnip-adreno-ids.patch (issue #1056): Adreno 710 (0x07010000), 720 (0x43020000) and 825 (0x44030000)
    // in the device table, and fd_dev_info_raw falls back to the same core/major/minor when KGSL's id has the patch byte cleared.
    "turnip-adreno-ids.patch",
    // userland/metal/turnip-darwin-wait-any.patch: the any-wait over emulated timeline semaphores (WAIT_FENCE_ANY / WAKE), applied last.
    "turnip-darwin-wait-any.patch",
    // userland/metal/ir3-spill-boundary-distances.patch: the spiller's next-use distances only for the values live across a block
    // boundary (951 -> 285 MB for QuartzCore's shader with the camera's planes). The code it makes is the same, bit for bit, so
    // stage_edit leaves ir3_spill.c out of the pipeline cache's identity; a patch that changes the spiller's output must undo that.
    "ir3-spill-boundary-distances.patch",
];

/// `ios metal-stage-edit ROOT HOOKS JOBS KNOWS [--rt]`: what build.sh's `stage` changes in the staged copy ROOT. With `rt`, the
/// plug-in script links the bridge on metal2vulkan-rt (userland/metal/rt/build.sh ios builds it into the place the script
/// reads) instead of building the old one.
pub fn stage_edit(root: &Path, hooks: &Path, jobs: &str, knows: bool, rt: bool) -> Result<()> {
    let hooks: serde_json::Value =
        serde_json::from_str(&std::fs::read_to_string(hooks).with_context(|| hooks.display().to_string())?)
            .with_context(|| hooks.display().to_string())?;
    let pins = root.join("scripts/data/adreno-compiler-inputs.json");
    let mut source = oneios_json::read(&pins.to_string_lossy())?;
    match &mut source {
        Value::Object(m) => match m.get_mut("patches") {
            Some(Value::Array(a)) => {
                for name in MESA_PATCHES {
                    let path = format!("patches/mesa/{name}");
                    if !a.iter().any(|entry| matches!(entry, Value::String(existing) if existing == &path)) {
                        a.push(Value::String(path));
                    }
                }
            }
            _ => bail!("{}: no list \"patches\"", pins.display()),
        },
        _ => bail!("{}: not an object", pins.display()),
    }
    std::fs::write(&pins, oneios_json::to_pretty(&source) + "\n")?;

    edit(
        root,
        "scripts/build-turnip-darwin.py",
        &[
            (
                "env.update(CC=find('clang'), CXX=find('clang++'), CFLAGS='', CXXFLAGS='', CPPFLAGS='', LDFLAGS='')",
                "env.update(CC='clang', CXX='clang++', CFLAGS='', CXXFLAGS='', CPPFLAGS='', LDFLAGS='')".into(),
                "meson's build-machine compiler is the host's clang (on a Mac xcrun's clang is both)",
            ),
            ("'-j6'", format!("'-j{jobs}'"), "ninja jobs"),
            (TURNIP_CROSS_ARGS, TURNIP_CROSS_ARGS_DARWIN.into(), TURNIP_CROSS_ARGS_WHY),
            (
                "                                          extra_sources=source_extras), sort_keys=True).encode()).hexdigest()[:40]\n",
                "                                          extra_sources=source_extras), sort_keys=True).encode()).hexdigest()[:40]\n# ir3-spill-boundary-distances.patch makes the same code: the pipelines made without it stay good.\nbuild_id = hashlib.sha256(json.dumps(dict(mesa_revision=pins['mesa']['commit'], source_diff_sha256=hashlib.sha256(subprocess.check_output(\n    ['git', '-C', SOURCE, 'diff', 'HEAD', '--binary', '--', '.', ':(exclude)src/freedreno/ir3/ir3_spill.c'])).hexdigest(),\n                                          extra_sources=source_extras), sort_keys=True).encode()).hexdigest()[:40]\n".into(),
                "the pipeline cache's identity without the spiller's memory patch, whose output is bit for bit the same",
            ),
            (
                "options += ['-Dtu-build-id=' + build_id]\n",
                "options += ['-Dtu-build-id=' + build_id]\n(OUT / 'oneios-tu-build-id.txt').write_text(build_id + '\\n')\n(ROOT / 'drivers/AdrenoMetal/OneiOSTurnipBuild.h').write_text('#define ONEIOS_TURNIP_BUILD \"%s\"\\n' % build_id)\n".into(),
                "write oneios-tu-build-id.txt and OneiOSTurnipBuild.h from Turnip's -Dtu-build-id so PrimeShaders.h and shader-cache telemetry key by compiler source instead of dylib LC_UUID",
            ),
        ],
    )?;
    edit(
        root,
        "scripts/build-adreno-metal-bridge.py",
        &[
            ("timeout=1800)", "timeout=10800)".into(), "a longer limit for the fat-LTO Rust build"),
            (
                "\n\ndef git_tree(*steps):",
                "\n\nPATCHES.append(ROOT / 'patches/metal2vulkan/trace-metal-vulkan-init.patch')\nPATCHES.append(ROOT / 'patches/metal2vulkan/m2v-spare-command-pools.patch')\nPATCHES.append(ROOT / 'patches/metal2vulkan/m2v-idle-memory.patch')\nPATCHES.append(ROOT / 'patches/metal2vulkan/90101-large-indexed-constants-to-blob.patch')\nPATCHES.append(ROOT / 'patches/metal2vulkan/90102-blob-constant-gep-pointers.patch')\nPATCHES.append(ROOT / 'patches/metal2vulkan/90110-shader-fix-switch.patch')\nPATCHES.append(ROOT / 'patches/metal2vulkan/m2v-compile-deadline.patch')\n\n\ndef git_tree(*steps):".into(),
                "record Vulkan initialization diagnostics in the translator patch stack; spare command pools follow their recent use (m2v-spare-command-pools.patch); the idle trim ages the spare image blocks, the memory census (m2v-idle-memory.patch); the Adreno shader fixes 0101 and 0102 behind their switch, on unless oneios-m2v-shader-fix=0 (90110-shader-fix-switch.patch); the compile deadline per process (m2v-compile-deadline.patch)",
            ),
        ],
    )?;
    let mut plugin_pairs: Vec<(&str, String, &str)> = vec![
        (
            "subprocess.run(['python3', ROOT / 'scripts/gen-turnip-replay.py'], check=True)\n",
            String::new(),
            "no TurnipReplay.h: it is recorded on a Mac's host simulation, and NativeAdrenoUserTest.h includes it only when it exists",
        ),
        (
            "staged_frontend.write_text(frontend)\n",
            "staged_frontend.write_text(frontend)\nsubprocess.run(['patch', '-s', '-F', '0', '-d', OUT, '-p1', '-i', ROOT / 'patches/trace-metal-surfaces.patch'], check=True)\n".into(),
            "instrument the frontend after the upstream replacements",
        ),
    ];
    if rt {
        plugin_pairs.push((
            "subprocess.run(['python3', ROOT / 'scripts/build-adreno-metal-bridge.py', '--target', BRIDGE_TARGET], check=True)\n",
            String::new(),
            "the bridge is metal2vulkan-rt's (userland/metal/rt/build.sh ios put it in build/adreno-metal-bridge/ios27); the old one is not built",
        ));
    }
    if knows {
        plugin_pairs.push((
            "'-Wall', '-Wextra', '-Werror',",
            "'-Wall', '-Wextra', '-Werror', '-Wno-error=unused-but-set-global',".into(),
            "clang 23's -Wunused-but-set-global (gZeroRest), which Xcode's clang does not have, is not an error",
        ));
    }
    edit(root, "scripts/build-adreno-metal-plugin.py", &plugin_pairs)?;

    // The frontend at b0d6a07 has the caller-by-framework answer of supportsFamily: for RenderBox and WebGPU; the
    // base's plug-in script inserts its own, newer one (ANGLE too) before installAnswers and the two collide. The
    // frontend's goes, the script's is inserted.
    let frontend = root.join("drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm");
    let text = std::fs::read_to_string(&frontend).with_context(|| frontend.display().to_string())?;
    let (begin, end) =
        ("static BOOL (*gFamilyAnswer)(id,SEL,NSInteger);\n", "static void installAnswers(Class cls) {\n");
    if text.matches(begin).count() != 1 || text.matches(end).count() != 1 || text.find(begin) > text.find(end) {
        bail!("NativeBridgeMetalFrontend.mm: the supportsFamily: caller block is not where it was");
    }
    let (b, e) = (text.find(begin).unwrap_or(0), text.find(end).unwrap_or(0));
    std::fs::write(&frontend, format!("{}{}", &text[..b], &text[e..]))?;
    println!("metal: staged NativeBridgeMetalFrontend.mm: its supportsFamily: caller block removed; build-adreno-metal-plugin.py inserts the base's (RenderBox, WebGPU, ANGLE)");
    edit(root, "drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm", &frontend_camera_edits())?;
    edit(root, "drivers/AdrenoMetal/PrimeShaders.h", &prime_shaders_edits())?;
    edit(root, "drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm", &pool_row_edits())?;
    edit(root, "drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm", &client_cache_edits())?;

    // The plug-in's shared cache addresses: upstream's are the iPad17,3 24A446 cache's.
    let plugin = root.join("drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm");
    let text = std::fs::read_to_string(&plugin).with_context(|| plugin.display().to_string())?;
    // the bool debug options' numbers first: they follow the upstream address, which the list below then replaces
    let (mut text, said) = hook_options(&text, &hooks)?;
    for line in said {
        println!("metal: staged NativeAdrenoMetalPlugin.mm: {line}");
    }
    let anchor = hooks.get("anchor").ok_or_else(|| anyhow!("the hooks file has no anchor"))?;
    let branch = hooks.get("branch").ok_or_else(|| anyhow!("the hooks file has no branch"))?;
    let list = |k: &str| hooks.get(k).and_then(|v| v.as_array()).cloned().unwrap_or_default();
    let mut items = vec![anchor.clone()];
    items.extend(list("replace"));
    for item in &items {
        let (up, value) = (s(item, "upstream")?, s(item, "value")?);
        let (new, n) = replace_address(&text, up, value);
        if n == 0 {
            bail!("NativeAdrenoMetalPlugin.mm has no {up}: the hooks file is for another revision");
        }
        text = new;
        if up != value {
            let what = item.get("what").or_else(|| item.get("symbol")).and_then(|v| v.as_str()).unwrap_or("None");
            println!("metal: staged NativeAdrenoMetalPlugin.mm: {up} -> {value} ({n} places): {what}");
        }
    }
    for fixed in [s(branch, "address")?.to_string(), format!("word != {}", s(branch, "word")?)] {
        if !text.contains(&fixed) {
            bail!("NativeAdrenoMetalPlugin.mm has no {fixed:?}");
        }
    }
    // Every address the arm64e code uses must now be one the hooks file names.
    let mut known = std::collections::BTreeSet::new();
    for item in list("replace").iter().chain(list("same").iter()).chain([anchor]) {
        known.insert(s(item, "value")?.to_string());
    }
    let cut = |from: &str, to: &str, after: usize| -> Result<(usize, usize)> {
        let a = text.find(from).ok_or_else(|| anyhow!("NativeAdrenoMetalPlugin.mm has no {from:?}"))?;
        let b = a.max(after);
        let z = text[b..]
            .find(to)
            .map(|i| i + b)
            .ok_or_else(|| anyhow!("NativeAdrenoMetalPlugin.mm has no {to:?} after {from:?}"))?;
        Ok((a, z))
    };
    let (a1, z1) = cut("setenv(\"CA_DISABLE_FRAMEBUFFER_COMPRESSION\"", "#endif", 0)?;
    let a2 = text
        .find("static unsigned patchFramebufferBranch")
        .ok_or_else(|| anyhow!("NativeAdrenoMetalPlugin.mm has no patchFramebufferBranch"))?;
    let z2 =
        text.find("static unsigned gReports").ok_or_else(|| anyhow!("NativeAdrenoMetalPlugin.mm has no gReports"))?;
    let arm64e_only = format!("{}{}", &text[a1..z1], text.get(a2..z2).unwrap_or(""));
    let re = regex::Regex::new(r"0x1[0-9a-f]{8}\b").expect("the pattern");
    let unknown: std::collections::BTreeSet<&str> =
        re.find_iter(&arm64e_only).map(|m| m.as_str()).filter(|a| !known.contains(*a)).collect();
    if !unknown.is_empty() {
        bail!(
            "shared cache addresses in the arm64e code that the hooks file does not name: {}",
            unknown.into_iter().collect::<Vec<_>>().join(", ")
        );
    }
    // at the top, so that the plug-in's own code and the OneiOS files appended to it (DisplayWide.inc) both see them
    let defines = hook_defines(&hooks)?;
    let text = format!("{defines}{text}");
    println!(
        "metal: staged NativeAdrenoMetalPlugin.mm: this target's QuartzCore constants at the top, for the OneiOS files appended after it ({} defines)",
        defines.matches("#define").count()
    );
    std::fs::write(&plugin, text)?;
    Ok(())
}

/// The hooks file's QuartzCore bool debug options (`"options"`: `base`, the upstream address of `_ca_debug_options`,
/// and `bool`, a list of `name`, `upstream`, `value`): init_debug stores option N at `_ca_debug_options + N`, and the
/// numbers move between builds (24A446: CA_FORCE_FP16_FRAMEBUFFER 128, CA_ALLOW_EDR_MIRRORING 156; 24B156: 129 and
/// 159; read in each build's init_debug table, docs/gpu.md section 7). Every `BASE + N` of the plug-in's text gets the
/// target's number in one pass; an N the file does not name, or a named one the text never has, is refused. The
/// address itself is the `replace` list's (`stage_edit` replaces it after this). A hooks file with no `options`
/// leaves the text as it is. The text, and a line for each number that changed.
pub fn hook_options(text: &str, hooks: &serde_json::Value) -> Result<(String, Vec<String>)> {
    let Some(options) = hooks.get("options") else { return Ok((text.to_string(), Vec::new())) };
    let base = s(options, "base")?;
    let mut map: Vec<(u64, u64, String)> = Vec::new();
    let list = options
        .get("bool")
        .and_then(|v| v.as_array())
        .ok_or_else(|| anyhow!("the hooks file: \"options\" has no list \"bool\""))?;
    for o in list {
        let n = |k: &str| {
            o.get(k).and_then(|v| v.as_u64()).ok_or_else(|| anyhow!("the hooks file: option {o} has no number {k:?}"))
        };
        map.push((n("upstream")?, n("value")?, s(o, "name")?.to_string()));
    }
    let lead = format!("{base} + ");
    let (mut out, mut rest) = (String::with_capacity(text.len()), text);
    let mut seen = vec![0usize; map.len()];
    while let Some(i) = rest.find(&lead) {
        let after = &rest[i + lead.len()..];
        let digits = after.chars().take_while(char::is_ascii_digit).count();
        out.push_str(&rest[..i + lead.len()]);
        let number: u64 = after[..digits]
            .parse()
            .map_err(|_| anyhow!("NativeAdrenoMetalPlugin.mm: {lead}is not followed by a number"))?;
        let k = map.iter().position(|(up, _, _)| *up == number).ok_or_else(|| {
            anyhow!("NativeAdrenoMetalPlugin.mm has {lead}{number}, an option the hooks file does not name")
        })?;
        seen[k] += 1;
        out.push_str(&map[k].1.to_string());
        rest = &after[digits..];
    }
    out.push_str(rest);
    let mut said = Vec::new();
    for (k, (up, value, name)) in map.iter().enumerate() {
        if seen[k] == 0 {
            bail!("NativeAdrenoMetalPlugin.mm has no {lead}{up} ({name}): the hooks file is for another revision");
        }
        if up != value {
            said.push(format!("{lead}{up} -> {lead}{value} ({} places): {name}, this build's number", seen[k]));
        }
    }
    Ok((out, said))
}

/// The C defines of this target's QuartzCore constants that the OneiOS files appended to the plug-in use
/// (userland/metal/DisplayWide.inc, userland/metal/ScreenRecord.inc), from the hooks file: `ONEIOS_HOOKS_TARGET`,
/// `ONEIOS_CA_RENDER_SERVER_START` (the anchor), `ONEIOS_CA_DEBUG_OPTIONS` (the `replace` value of `options.base`),
/// `ONEIOS_CA_OPTION_<NAME>` for each bool option, and `ONEIOS_CA_SCALER_TOKEN` / `ONEIOS_CA_SCALER_VALUE` /
/// `ONEIOS_CA_SCALER_CHECKS` for `CA::ScalerUtil::get_io_service()` when `"scaler"` is present (0ull otherwise so
/// `ScreenRecord.inc` skips cleanly).
pub fn hook_defines(hooks: &serde_json::Value) -> Result<String> {
    let anchor = hooks.get("anchor").ok_or_else(|| anyhow!("the hooks file has no anchor"))?;
    let mut out = format!(
        "// OneiOS (oneios-tool ios metal-stage-edit): this target's QuartzCore constants (userland/metal/hooks), for the\n// OneiOS files appended to this one.\n#define ONEIOS_HOOKS_TARGET \"{}\"\n#define ONEIOS_CA_RENDER_SERVER_START {}ull\n",
        s(hooks, "target")?,
        s(anchor, "value")?
    );
    if let Some(options) = hooks.get("options") {
        let base = s(options, "base")?;
        let replace = hooks.get("replace").and_then(|v| v.as_array()).cloned().unwrap_or_default();
        let item = replace
            .iter()
            .find(|i| i.get("upstream").and_then(|u| u.as_str()) == Some(base))
            .ok_or_else(|| anyhow!("the hooks file: options.base {base} is not in \"replace\""))?;
        out.push_str(&format!("#define ONEIOS_CA_DEBUG_OPTIONS {}ull\n", s(item, "value")?));
        for o in options.get("bool").and_then(|v| v.as_array()).cloned().unwrap_or_default() {
            let name = s(&o, "name")?;
            if name.is_empty() || !name.bytes().all(|b| b.is_ascii_uppercase() || b.is_ascii_digit() || b == b'_') {
                bail!("the hooks file: option name {name:?} is not a C name");
            }
            let value = o
                .get("value")
                .and_then(|v| v.as_u64())
                .ok_or_else(|| anyhow!("the hooks file: option {name} has no number \"value\""))?;
            out.push_str(&format!("#define ONEIOS_CA_OPTION_{name} {value}\n"));
        }
    }
    if let Some(scaler) = hooks.get("scaler") {
        let token = s(scaler, "token")?;
        let value = s(scaler, "value")?;
        let checks = scaler
            .get("checks")
            .and_then(|v| v.as_array())
            .ok_or_else(|| anyhow!("the hooks file: \"scaler\" has no list \"checks\""))?;
        if checks.is_empty() {
            bail!("the hooks file: \"scaler\" \"checks\" is empty");
        }
        let mut pairs = Vec::with_capacity(checks.len());
        for c in checks {
            pairs.push(format!("{{{}ull, {}u}}", s(c, "address")?, s(c, "word")?));
        }
        out.push_str(&format!("#define ONEIOS_CA_SCALER_TOKEN {token}ull\n"));
        out.push_str(&format!("#define ONEIOS_CA_SCALER_VALUE {value}ull\n"));
        out.push_str(&format!("#define ONEIOS_CA_SCALER_CHECKS {}\n", pairs.join(", ")));
    } else {
        out.push_str("#define ONEIOS_CA_SCALER_TOKEN 0ull\n#define ONEIOS_CA_SCALER_VALUE 0ull\n");
    }
    out.push('\n');
    Ok(out)
}

/// What the camera's pipeline (cameracaptured: CMCapture, CMImaging) needs of the frontend at b0d6a07, as text edits of
/// the staged copy (fix-camera-preview-stream, 2026-11-23; docs/gpu.md, "What the camera needs"):
/// - MTLResourceOptions bits that are neither Metal's three fields (bits 0-9) nor its private bit 24 are taken off
///   before the runtime sees them, once said per set of bits: metal2vulkan refuses such a word whole (UndefinedValue)
///   and FigMetalAllocator's heaps set bits 21 and 22 (0x600200, "native-metal: heap refused", then
///   `Fig assert: "_heap"` and cameracaptured's SIGSEGV two seconds later, phone 2026-11-23);
/// - NBLibrary answers newFunctionWithName:constantValues:pipelineLibrary:error: (and its completionHandler: form):
///   CMImaging's -[FigMetalContext computePipelineStateFor:constants:additionalPipelineOptions:reflection:] asks it,
///   and the unknown selector's nil was `Fig assert: "function" ... function is nil` (FigMetalContext.m:565).
/// NativeMetal b0d6a07's choice of the encode thread's scheduling: round-robin at a fixed priority (54) in the render
/// server, or in any process with /private/var/ngpu/debug/encode-priority.
const ENCODE_PRIORITY_UPSTREAM: &str = concat!(
    "static bool encodePriorityWanted() {\n",
    " if(access(\"/private/var/ngpu/debug/no-encode-priority\",F_OK)==0)return false;\n",
    " return access(\"/private/var/ngpu/debug/encode-priority\",F_OK)==0 || isRenderServer();\n",
    "}\n"
);

/// Ours: the fixed priority only where the file asks for it. v0.1.49 (iOS's log): "thread
/// native-metal-encode [B5E] in process backboardd [63] triggered fail-safe by spinning for at least 1000000us at fixed
/// priority" (policy 2, SCHED_RR, priority 54): a long batch (a shader compile, a heavy frame) at a fixed priority above
/// every app thread ran 1 s without a block, and XNU demoted it. At QOS_CLASS_USER_INTERACTIVE (SCHED_OTHER, decayed
/// and shared) a long batch takes its share and no fail-safe fires.
const ENCODE_PRIORITY_ONEIOS: &str = concat!(
    "// OneiOS (oneios-tool ios metal-stage-edit): not the render server by default. backboardd's encode thread at SCHED_RR 54\n",
    "// ran a long batch (a shader compile, a heavy frame) past 1 s without blocking and XNU's fixed-priority fail-safe fired\n",
    "// (v0.1.49: \"native-metal-encode ... in process backboardd ... spinning for at least 1000000us at fixed priority\"). The\n",
    "// user-interactive QoS everywhere; /private/var/ngpu/debug/encode-priority still asks the fixed priority (its number).\n",
    "static bool encodePriorityWanted() {\n",
    " if(access(\"/private/var/ngpu/debug/no-encode-priority\",F_OK)==0)return false;\n",
    " return access(\"/private/var/ngpu/debug/encode-priority\",F_OK)==0;\n",
    "}\n"
);

fn frontend_camera_edits() -> Vec<(&'static str, String, &'static str)> {
    vec![
        (
            "static NSString *lastError() {return [NSString stringWithUTF8String:nmb_last_error()];}\n",
            concat!(
                "static NSString *lastError() {return [NSString stringWithUTF8String:nmb_last_error()];}\n",
                "// OneiOS (oneios-tool ios metal-stage-edit): MTLResourceOptions bits outside Metal's three fields (CPU cache 0-3, storage\n",
                "// 4-7, hazard tracking 8-9) and its private bit 24 are taken off: the runtime refuses such a word whole, and CMCapture's\n",
                "// FigMetalAllocator sets bits 21 and 22 on its heaps (0x600200, iOS 27 24A446). Each new set of bits is said once.\n",
                "static uint64_t nbKnownOptions(uint64_t raw,const char *what) {\n",
                " const uint64_t known=0x3ffull|(1ull<<24),extra=raw&~known;\n",
                " if(extra) {\n",
                "  static std::atomic<uint64_t> told{0};\n",
                "  if((told.fetch_or(extra)&extra)!=extra)\n",
                "   NBLOG(@\"native-metal: %s options 0x%llx: bits 0x%llx are not Metal's known ones; made without them\",what,(unsigned long long)raw,\n",
                "         (unsigned long long)extra);\n",
                " }\n",
                " return raw&known;\n",
                "}\n"
            )
            .into(),
            "unknown MTLResourceOptions bits taken off (nbKnownOptions): FigMetalAllocator's heaps (0x600200)",
        ),
        (
            "(uint64_t)d.usage,(uint64_t)d.resourceOptions,",
            "(uint64_t)d.usage,nbKnownOptions((uint64_t)d.resourceOptions,\"texture\"),".into(),
            "a texture descriptor's options through nbKnownOptions",
        ),
        (
            " NmbHeap *handle=nmb_heap_new(gDevice,d.type,d.size,(uint64_t)d.resourceOptions);\n",
            " const uint64_t heapOptions=nbKnownOptions((uint64_t)d.resourceOptions,\"heap\");\n NmbHeap *handle=nmb_heap_new(gDevice,d.type,d.size,heapOptions);\n".into(),
            "a heap's options through nbKnownOptions",
        ),
        ("heap.options=d.resourceOptions;", "heap.options=(MTLResourceOptions)heapOptions;".into(), "the heap reports the options it was made with"),
        (
            " NmbBuffer *handle=nmb_heap_new_buffer(_handle,length,options,offset);\n",
            " options=(MTLResourceOptions)nbKnownOptions(options,\"heap buffer\");\n NmbBuffer *handle=nmb_heap_new_buffer(_handle,length,options,offset);\n".into(),
            "a heap buffer's options through nbKnownOptions",
        ),
        (
            " NmbBuffer *handle=nmb_buffer_new(gDevice,length,options,nullptr);\n",
            " options=(MTLResourceOptions)nbKnownOptions(options,\"buffer\");\n NmbBuffer *handle=nmb_buffer_new(gDevice,length,options,nullptr);\n".into(),
            "a buffer's options through nbKnownOptions",
        ),
        (
            " NmbBuffer *handle=nmb_buffer_new(gDevice,length,options,bytes);\n",
            " options=(MTLResourceOptions)nbKnownOptions(options,\"buffer\");\n NmbBuffer *handle=nmb_buffer_new(gDevice,length,options,bytes);\n".into(),
            "a buffer of bytes: its options through nbKnownOptions",
        ),
        (
            "nmb_buffer_new_no_copy_releasing(gDevice,pointer,length,options,",
            "nmb_buffer_new_no_copy_releasing(gDevice,pointer,length,nbKnownOptions(options,\"no-copy buffer\"),".into(),
            "a no-copy buffer's options through nbKnownOptions",
        ),
        (
            "nmb_device_heap_buffer_size_and_align(gDevice,length,(uint64_t)options,answer)",
            "nmb_device_heap_buffer_size_and_align(gDevice,length,nbKnownOptions((uint64_t)options,\"heap buffer size\"),answer)".into(),
            "heapBufferSizeAndAlignWithLength:options: through nbKnownOptions",
        ),
        (
            concat!(
                "- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {\n",
                " return [self nb_newFunctionWithName:name constantValues:values zeroRest:NO error:error];\n",
                "}\n"
            ),
            concat!(
                "- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {\n",
                " return [self nb_newFunctionWithName:name constantValues:values zeroRest:NO error:error];\n",
                "}\n",
                "// OneiOS (oneios-tool ios metal-stage-edit): the form with a pipeline library, which CMImaging's FigMetalContext asks for\n",
                "// every camera pipeline (unanswered: \"function is nil\"). The library holds compiled pipelines; this runtime compiles its\n",
                "// own, so the function is the one without it.\n",
                "- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values pipelineLibrary:(id)library\n",
                "                                 error:(NSError **)error {\n",
                " (void)library;return [self newFunctionWithName:name constantValues:values error:error];\n",
                "}\n",
                "- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values pipelineLibrary:(id)library\n",
                "          completionHandler:(void (^)(id<MTLFunction>,NSError *))handler {\n",
                " (void)library;NSError *error=nil;id<MTLFunction> function=[self newFunctionWithName:name constantValues:values error:&error];\n",
                " if(handler)handler(function,error);\n",
                "}\n"
            )
            .into(),
            "NBLibrary answers newFunctionWithName:constantValues:pipelineLibrary:error: (CMImaging's FigMetalContext)",
        ),
        (
            "// The entry records the surface object the import itself retains, never the caller's: a hit may come with another object for the same\n",
            concat!(
                "// OneiOS (oneios-tool ios metal-stage-edit): who keeps a process's surfaces. Each time a process holds twice as many imports\n",
                "// as at the last report (24, 48, 96, ...), iOS's log gets one line for each kind of surface held: its size and format, how\n",
                "// many, how many of them another holder counts in use, their retain counts (this import's own one included), their name; and\n",
                "// the callers of the import that crossed the mark. cameracaptured's previews grew by 24 a 10 s (S25, 2026-12-24).\n",
                "// Under gSurfaceImportLock.\n",
                "static void reportHeldImports() {\n",
                " static size_t next=24;\n",
                " if(gHeldImports.size()<next)return;\n",
                " next*=2;\n",
                " struct Kind {unsigned count,used;CFIndex least,most;};\n",
                " std::map<std::string,Kind> kinds;\n",
                " for(const auto &entry:gHeldImports) {\n",
                "  const IOSurfaceRef held=entry.second.surface;\n",
                "  const uint32_t f=IOSurfaceGetPixelFormat(held);\n",
                "  CFTypeRef name=IOSurfaceCopyValue(held,CFSTR(\"IOSurfaceName\"));\n",
                "  char text[160];\n",
                "  snprintf(text,sizeof text,\"%zux%zu %c%c%c%c %zu KiB %s\",IOSurfaceGetWidth(held),IOSurfaceGetHeight(held),(char)(f>>24),(char)(f>>16),\n",
                "   (char)(f>>8),(char)f,IOSurfaceGetAllocSize(held)>>10,name?[[(__bridge id)name description] UTF8String]:\"-\");\n",
                "  if(name)CFRelease(name);\n",
                "  const CFIndex owners=CFGetRetainCount(held);\n",
                "  Kind &kind=kinds.try_emplace(text,Kind{0,0,owners,owners}).first->second;\n",
                "  kind.count++;kind.used+=IOSurfaceIsInUse(held)?1:0;kind.least=std::min(kind.least,owners);kind.most=std::max(kind.most,owners);\n",
                " }\n",
                " NBLOG(@\"native-metal: %zu surface imports held (CFGetRetainCount at %p)\",gHeldImports.size(),(void *)CFGetRetainCount);\n",
                " for(const auto &kind:kinds)NBLOG(@\"native-metal: held %u, %u in use, retained %ld-%ld: %s\",kind.second.count,kind.second.used,\n",
                "  (long)kind.second.least,(long)kind.second.most,kind.first.c_str());\n",
                " unsigned depth=0;\n",
                " for(NSString *caller in [NSThread callStackSymbols]) {\n",
                "  if(depth++>=22)break;\n",
                "  NBLOG(@\"native-metal: held by way of %@\",caller);\n",
                " }\n",
                "}\n",
                "// The entry records the surface object the import itself retains, never the caller's: a hit may come with another object for the same\n"
            )
            .into(),
            "a process's held surfaces are reported as they double (reportHeldImports)",
        ),
        (
            "  [gSurfaceImports setObject:buffer forKey:key];\n  holdImport(value.identity,value.address,value.bytes,buffer,gone);\n",
            "  [gSurfaceImports setObject:buffer forKey:key];\n  holdImport(value.identity,value.address,value.bytes,buffer,gone);\n  reportHeldImports();\n".into(),
            "the report runs as an import is held",
        ),
        (
            concat!(
                " // Metal builds a kernel that reads a constant nobody set; the runtime refuses it: once more with those constants zero.\n",
                " if(!handle) {\n",
                "  NBFunction *rebuilt=zeroRestFunction((NBFunction *)d.computeFunction);\n"
            ),
            concat!(
                " // Metal builds a kernel that reads a constant nobody set; the runtime refuses it: once more with those constants zero.\n",
                " // OneiOS (oneios-tool ios metal-stage-edit; Droid-VM/NativeMetal 3c46b5e, MIT): the rebuilt function lives to the end of\n",
                " // the call, as the reflection below reads its handle: held in the block alone, ARC freed it with the block and the\n",
                " // reflection read a released function (cameracaptured's CCPortrait kernels: SIGSEGV at 0 in\n",
                " // nmb_compute_pipeline_reflection during its precompilation, every boot).\n",
                " NBFunction *rebuilt=nil;\n",
                " if(!handle) {\n",
                "  rebuilt=zeroRestFunction((NBFunction *)d.computeFunction);\n"
            )
            .into(),
            "a compute pipeline rebuilt with its unset constants zero keeps its function until the reflection is read (NativeMetal 3c46b5e: cameracaptured's crash)",
        ),
        (
            "- (void)memoryBarrierWithScope:(MTLBarrierScope)s {(void)s;}\n@end\n",
            concat!(
                "// OneiOS (oneios-tool ios metal-stage-edit): forward intra-encoder memory barriers to the rt bridge\n",
                "// (weak so the 624bab3 bridge still links unchanged). Without this, compute dispatches and render-pass\n",
                "// attachment feedback reads after the first feedback_moves never called memory_barrier().\n",
                "extern \"C\" bool nmb_encoder_memory_barrier(NmbEncoder *) __attribute__((weak));\n",
                "- (void)memoryBarrierWithScope:(MTLBarrierScope)s {(void)s;if(nmb_encoder_memory_barrier)ENCODE([self check:nmb_encoder_memory_barrier(self.handle) what:\"memoryBarrier\"]);}\n",
                "- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n {(void)r;(void)n;if(nmb_encoder_memory_barrier)ENCODE([self check:nmb_encoder_memory_barrier(self.handle) what:\"memoryBarrierWithResources\"]);}\n",
                "- (uint64_t)globalTraceObjectID {return (uint64_t)(uintptr_t)self;}\n",
                "@end\n"
            )
            .into(),
            "NBComputeEncoder forwards memoryBarrierWithScope:/memoryBarrierWithResources:count: to rt and answers globalTraceObjectID",
        ),
        (
            "- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {[self fence:fence stages:stages update:true];}\n- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {[self fence:fence stages:stages update:false];}\n@end\n",
            concat!(
                "- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {[self fence:fence stages:stages update:true];}\n",
                "- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {[self fence:fence stages:stages update:false];}\n",
                "// OneiOS (oneios-tool ios metal-stage-edit): a barrier on the render targets alone (textureBarrier, or a scope of\n",
                "// MTLBarrierScopeRenderTargets only: 1 << 2, the enum is not in iOS's SDK) is the rt bridge's texture barrier (attachment\n",
                "// writes before later reads in the pass), not the full memory barrier; weak, and the full one where the bridge has none\n",
                "// (the 624bab3 bridge and an rt bridge before it). An empty scope is no barrier. A scope with buffers or textures, and\n",
                "// memoryBarrierWithResources: (its resources may be buffers or textures), stay the full memory barrier.\n",
                "extern \"C\" bool nmb_encoder_texture_barrier(NmbEncoder *) __attribute__((weak));\n",
                "static bool (*nbRenderTargetBarrier())(NmbEncoder *) {return nmb_encoder_texture_barrier?nmb_encoder_texture_barrier:nmb_encoder_memory_barrier;}\n",
                "- (void)memoryBarrierWithScope:(MTLBarrierScope)s afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b {(void)a;(void)b;if(!s)return;",
                "if((s&~(MTLBarrierScope)4)==0){bool (*f)(NmbEncoder *)=nbRenderTargetBarrier();if(f)ENCODE([self check:f(self.handle) what:\"memoryBarrier(renderTargets)\"]);return;}",
                "if(nmb_encoder_memory_barrier)ENCODE([self check:nmb_encoder_memory_barrier(self.handle) what:\"memoryBarrier\"]);}\n",
                "- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b {(void)r;(void)n;(void)a;(void)b;if(nmb_encoder_memory_barrier)ENCODE([self check:nmb_encoder_memory_barrier(self.handle) what:\"memoryBarrierWithResources\"]);}\n",
                "- (void)textureBarrier {bool (*f)(NmbEncoder *)=nbRenderTargetBarrier();if(f)ENCODE([self check:f(self.handle) what:\"textureBarrier\"]);}\n",
                "@end\n"
            )
            .into(),
            "NBRenderEncoder forwards memoryBarrierWithScope:, memoryBarrierWithResources:count:, and textureBarrier to rt (render targets alone: nmb_encoder_texture_barrier, weak, else the full barrier)",
        ),
        (
            ENCODE_PRIORITY_UPSTREAM,
            ENCODE_PRIORITY_ONEIOS.into(),
            "the encode thread keeps the user-interactive QoS in the render server too (fixed priority only with /private/var/ngpu/debug/encode-priority): backboardd's at SCHED_RR 54 hit XNU's 1 s fixed-priority spin fail-safe",
        ),
        (
            "  dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));\n",
            "  // OneiOS (NativeMetal 0002): retain the idle memory trim timer statically so ARC does not cancel it when dispatch_once returns.\n  static dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_UTILITY,0));\n".into(),
            "watchIdleMemory keeps its dispatch timer alive under ARC (idle trim runs instead of cancelling immediately)",
        ),
        (
            "static bool textureDescriptor(MTLTextureDescriptor *d,NmbTextureDescriptor *out) {\n",
            concat!(
                "// OneiOS (NativeMetal 0003, Droid-VM/macOS-DroidVM 4f77b11 / NativeMetal 43f78ae): two-plane YCbCr video/camera surfaces\n",
                "// in backboardd are counted in use only while a command buffer reads them (commit -> finish) instead of for the texture's life.\n",
                "static bool dvmBlockFormat(MTLPixelFormat format, NSUInteger &bytes, NSUInteger &width, NSUInteger &height);\n",
                "// OneiOS: weak rt bridge entry points forwarding MTLTextureDescriptor.swizzle (RenderBox sets swizzle on icons, masks,\n",
                "// glyphs, and ASTC assets). Weak so the legacy 624bab3 bridge still links unchanged.\n",
                "extern \"C\" NmbTexture *nmb_texture_new_swizzle(NmbDevice *,const struct NmbTextureDescriptor *,uint32_t) __attribute__((weak));\n",
                "extern \"C\" NmbTexture *nmb_texture_new_on_buffer_swizzle(NmbBuffer *,const struct NmbTextureDescriptor *,uint64_t,uint64_t,bool,uint32_t) __attribute__((weak));\n",
                "extern \"C\" NmbTexture *nmb_texture_new_on_surface_swizzle(NmbBuffer *,const struct NmbTextureDescriptor *,uint64_t,uint64_t,uint32_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint32_t) __attribute__((weak));\n",
                "extern \"C\" NmbTexture *nmb_texture_new_linear_swizzle(NmbBuffer *,const struct NmbTextureDescriptor *,uint64_t,uint64_t,uint64_t,uint32_t) __attribute__((weak));\n",
                "extern \"C\" NmbTexture *nmb_heap_new_texture_swizzle(const NmbHeap *,const struct NmbTextureDescriptor *,uint64_t,uint32_t) __attribute__((weak));\n",
                "static uint32_t nbSwizzleWord(MTLTextureDescriptor *d) {\n",
                " if(!d)return 0;\n",
                " const MTLTextureSwizzleChannels s=d.swizzle;\n",
                " if(s.red==MTLTextureSwizzleRed && s.green==MTLTextureSwizzleGreen && s.blue==MTLTextureSwizzleBlue && s.alpha==MTLTextureSwizzleAlpha)return 0;\n",
                " return (uint32_t)s.red|((uint32_t)s.green<<8)|((uint32_t)s.blue<<16)|((uint32_t)s.alpha<<24);\n",
                "}\n",
                "static uint64_t nbRegionRows(uint64_t format,NSUInteger height) {\n",
                " NSUInteger b=0,bw=1,bh=1;\n",
                " if(dvmBlockFormat((MTLPixelFormat)format,b,bw,bh) && bh>1)return ((uint64_t)height+bh-1)/bh;\n",
                " return (uint64_t)height;\n",
                "}\n",
                "@interface NBTexture ()\n",
                "@property(nonatomic) BOOL commandUse;\n",
                "@end\n",
                "static int surfaceUseMode() {\n",
                " static const int mode=[]{\n",
                "  const char *v=getenv(\"ONEIOS_SURFACE_USE\");\n",
                "  if(v && !strcmp(v,\"life\"))return 0;\n",
                "  if(v && !strcmp(v,\"all\"))return 2;\n",
                "  return 1;\n",
                " }();\n",
                " return mode;\n",
                "}\n",
                "static bool surfaceUseByCommand(IOSurfaceRef surface) {\n",
                " if(!surface || !gCountsSurfaceUse)return false;\n",
                " switch(surfaceUseMode()) {\n",
                "  case 0:return false;\n",
                "  case 2:return true;\n",
                " }\n",
                " if(IOSurfaceGetPlaneCount(surface)!=2)return false;\n",
                " const size_t luma=IOSurfaceGetBytesPerElementOfPlane(surface,0),chroma=IOSurfaceGetBytesPerElementOfPlane(surface,1);\n",
                " return (luma==1 || luma==2) && chroma==2*luma;\n",
                "}\n",
                "static std::atomic<uint64_t> gSurfacesByCommand;\n",
                "static bool textureDescriptor(MTLTextureDescriptor *d,NmbTextureDescriptor *out) {\n"
            )
            .into(),
            "NBTexture commandUse helpers, MTLTextureDescriptor.swizzle weak forwarding, and block-row region helper",
        ),
        (
            "- (BOOL)isFramebufferOnly {return _descriptor.framebuffer_only!=0;}\n",
            concat!(
                "- (BOOL)isFramebufferOnly {return _descriptor.framebuffer_only!=0;}\n",
                "- (BOOL)isCompressed {NSUInteger b=0,w=0,h=0;return _pvrtc!=0 || dvmBlockFormat((MTLPixelFormat)_descriptor.format,b,w,h);}\n"
            )
            .into(),
            "NBTexture answers isCompressed (cameracaptured)",
        ),
        (
            " if(_surface){view.surface=(IOSurfaceRef)CFRetain(_surface);[view countUse];}\n",
            " if(_surface && _commandUse){view.surface=(IOSurfaceRef)CFRetain(_surface);view.commandUse=YES;}\n else if(_surface){view.surface=(IOSurfaceRef)CFRetain(_surface);[view countUse];}\n".into(),
            "NBTexture views inherit commandUse for two-plane YCbCr surfaces",
        ),
        (
            "@implementation NBFunction\n",
            concat!(
                "// OneiOS (oneios-tool ios metal-stage-edit): MTLFunctionConstant and functionConstantsDictionary. The camera's soft ISP (NRFV4) reads\n",
                "// each kernel's constants there before it specializes it; answered nil, no kernel is made and every photo ends unprocessed.\n",
                "extern \"C\" bool nmb_function_constants(const NmbFunction *,void *,void (*)(void *,const char *,uint64_t,uint64_t,bool)) __attribute__((weak));\n",
                "@interface NBFunctionConstant : NSObject\n",
                "@property(nonatomic,copy) NSString *name;\n",
                "@property(nonatomic) MTLDataType type;\n",
                "@property(nonatomic) NSUInteger index;\n",
                "@property(nonatomic) BOOL required;\n",
                "@end\n",
                "@implementation NBFunctionConstant\n",
                "@end\n",
                "static void addFunctionConstant(void *into,const char *name,uint64_t type,uint64_t index,bool required) {\n",
                " NBFunctionConstant *c=[NBFunctionConstant new];c.name=@(name);c.type=(MTLDataType)type;c.index=index;c.required=required;\n",
                " if(c.name)((__bridge NSMutableDictionary *)into)[c.name]=c;\n",
                "}\n",
                "@implementation NBFunction\n",
                "- (NSDictionary *)functionConstantsDictionary {\n",
                " NSMutableDictionary *all=[NSMutableDictionary dictionary];\n",
                " if(!_handle || !nmb_function_constants || !nmb_function_constants(_handle,(__bridge void *)all,addFunctionConstant)) {\n",
                "  NBLOG(@\"native-metal: function constants of %@ unknown: %s\",_name,_handle?lastError().UTF8String:\"no runtime handle\");\n",
                "  return nil;\n",
                " }\n",
                " return all;\n",
                "}\n"
            )
            .into(),
            "NBFunction answers functionConstantsDictionary (the camera's soft ISP)",
        ),
        (
            "- (NSInteger)patchControlPointCount {return _handle?(NSInteger)nmb_function_patch_control_point_count(_handle):0;}\n",
            concat!(
                "- (NSInteger)patchControlPointCount {return _handle?(NSInteger)nmb_function_patch_control_point_count(_handle):0;}\n",
                "- (id)returnType {return nil;}\n",
                "- (NSArray *)arguments {return @[];}\n"
            )
            .into(),
            "NBFunction answers returnType and arguments (cameracaptured)",
        ),
        (
            "@property(nonatomic,strong) NSMutableSet *surfaces;\n",
            concat!(
                "@property(nonatomic,strong) NSMutableArray *completionWaiters;\n",
                "@property(nonatomic) BOOL completionDelivered;\n",
                "@property(nonatomic,strong) NSMutableSet *surfaces;\n",
                "@property(nonatomic,strong) NSMutableArray *surfacesInUse;\n"
            )
            .into(),
            "NBCommandBuffer completionWaiters (async waits) and surfacesInUse (commandUse surfaces)",
        ),
        (
            "- (void)addCompletedHandler:(MTLCommandBufferHandler)block {if(block)@synchronized(self){[_completedHandlers addObject:[block copy]];}}\n",
            concat!(
                "- (void)addCompletedHandler:(MTLCommandBufferHandler)block {if(block)@synchronized(self){[_completedHandlers addObject:[block copy]];}}\n",
                "// OneiOS (NativeMetal 689d937): Swift async `await commandBuffer.completed()` resumes after completion handlers.\n",
                "- (void)__waitUntilCompletedAsync:(MTLCommandBufferHandler)block {\n",
                " if(!block)return;\n",
                " @synchronized(self){\n",
                "  if(!_completionDelivered){\n",
                "   if(!_completionWaiters)_completionWaiters=[NSMutableArray array];\n",
                "   [_completionWaiters addObject:[block copy]];return;\n",
                "  }\n",
                " }\n",
                " block((id<MTLCommandBuffer>)self);\n",
                "}\n"
            )
            .into(),
            "NBCommandBuffer implements __waitUntilCompletedAsync: (NativeMetal 689d937)",
        ),
        (
            " flushSurfaces(_surfaces);\n // Actual GPU completion (or a local refusal that never submitted) is the\n // release point. A retained completed command must not pin every old frame.\n [_surfaces removeAllObjects];",
            concat!(
                " flushSurfaces(_surfaces);\n",
                " // Actual GPU completion (or a local refusal that never submitted) is the\n",
                " // release point. A retained completed command must not pin every old frame.\n",
                " for(NBTexture *texture in _surfacesInUse)IOSurfaceDecrementUseCount(texture.surface);\n",
                " _surfacesInUse=nil;\n",
                " [_surfaces removeAllObjects];"
            )
            .into(),
            "NBCommandBuffer finish decrements IOSurface use count of commandUse surfaces",
        ),
        (
            "  for(MTLCommandBufferHandler block in completedHandlers)block((id<MTLCommandBuffer>)self);\n",
            concat!(
                "  for(MTLCommandBufferHandler block in completedHandlers)block((id<MTLCommandBuffer>)self);\n",
                "  NSArray *waiters;\n",
                "  @synchronized(self){self->_completionDelivered=YES;waiters=self->_completionWaiters;self->_completionWaiters=nil;}\n",
                "  for(MTLCommandBufferHandler block in waiters)block((id<MTLCommandBuffer>)self);\n"
            )
            .into(),
            "NBCommandBuffer finish resumes __waitUntilCompletedAsync: waiters",
        ),
        (
            " self.committedUs=nowUs();\n",
            concat!(
                " self.committedUs=nowUs();\n",
                " for(NBTexture *texture in _surfaces)\n",
                "  if(texture.commandUse && texture.surface) {\n",
                "   if(!_surfacesInUse)_surfacesInUse=[NSMutableArray array];\n",
                "   IOSurfaceIncrementUseCount(texture.surface);[_surfacesInUse addObject:texture];\n",
                "  }\n"
            )
            .into(),
            "NBCommandBuffer commit increments IOSurface use count of commandUse surfaces",
        ),
        (
            "- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes {\n return ((NSUInteger (*)(id,SEL,NSUInteger))objc_msgSend)(self,sel_registerName(\"minimumLinearTextureAlignmentForPixelFormat:\"),MTLPixelFormatRGBA16Float);\n}\n",
            concat!(
                "// OneiOS (NativeMetal c35508d): match iosurfaceTextureAlignmentBytes (16) instead of RGBA16Float's linear alignment (128),\n",
                "// so Core Animation accepts 64-byte-aligned IOSurface layers.\n",
                "- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes {\n",
                " return ((NSUInteger (*)(id,SEL))objc_msgSend)(self,sel_registerName(\"iosurfaceTextureAlignmentBytes\"));\n",
                "}\n"
            )
            .into(),
            "iosurfaceReadOnlyTextureAlignmentBytes answers iosurfaceTextureAlignmentBytes (16, NativeMetal c35508d)",
        ),
        (
            " gSurfaceTextures++;texture.surface=(IOSurfaceRef)CFRetain(surface);[texture countUse];return (id<MTLTexture>)texture;\n",
            concat!(
                " if(surfaceUseByCommand(surface)) {\n",
                "  if(gSurfacesByCommand++<4)NBLOG(@\"native-metal: surface texture %lux%lu format %lu over a %c%c%c%c surface: in use while a command buffer reads it\",\n",
                "   (unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.pixelFormat,(char)(IOSurfaceGetPixelFormat(surface)>>24),\n",
                "   (char)(IOSurfaceGetPixelFormat(surface)>>16),(char)(IOSurfaceGetPixelFormat(surface)>>8),(char)IOSurfaceGetPixelFormat(surface));\n",
                "  gSurfaceTextures++;texture.surface=(IOSurfaceRef)CFRetain(surface);texture.commandUse=YES;return (id<MTLTexture>)texture;\n",
                " }\n",
                " gSurfaceTextures++;texture.surface=(IOSurfaceRef)CFRetain(surface);[texture countUse];return (id<MTLTexture>)texture;\n"
            )
            .into(),
            "two-plane YCbCr IOSurface textures in backboardd use commandUse instead of lifetime IOSurfaceIncrementUseCount",
        ),
        (
            "#define NBLOG(...) do{NSString *nbText=[NSString stringWithFormat:__VA_ARGS__];os_log(OS_LOG_DEFAULT,\"%{public}s\",nbText.UTF8String?:\"?\");\\\n noteProblem(nbText);\\\n if(logToStderr())fprintf(stderr,\"%s: %.140s\\n\",getprogname(),nbText.UTF8String?:\"?\");}while(0)\n",
            "#define NBLOG(...) do{if(!tQuietProblems){NSString *nbText=[NSString stringWithFormat:__VA_ARGS__];os_log(OS_LOG_DEFAULT,\"%{public}s\",nbText.UTF8String?:\"?\");\\\n noteProblem(nbText);\\\n if(logToStderr())fprintf(stderr,\"%s: %.140s\\n\",getprogname(),nbText.UTF8String?:\"?\");}else{gProblems++;}}while(0)\n"
                .into(),
            "NBLOG honors tQuietProblems so background shader priming does not flood ioslog with expected refusals",
        ),
        (
            " const uint64_t length=(r.size.depth>1?image*(r.size.depth-1):0)+row*r.size.height;\n if(gLogTextures && textureLogTurn())",
            " const uint64_t length=(r.size.depth>1?(uint64_t)image*(r.size.depth-1):0)+(uint64_t)row*nbRegionRows(_descriptor.format,r.size.height);\n if(gLogTextures && textureLogTurn())"
                .into(),
            "replaceRegion computes block-row length for ASTC/compressed textures instead of 4x oversized texel height",
        ),
        (
            "- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row {\n [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:row bytesPerImage:row*r.size.height];\n}\n",
            "- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row {\n [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:row bytesPerImage:(NSUInteger)((uint64_t)row*nbRegionRows(_descriptor.format,r.size.height))];\n}\n"
                .into(),
            "2D replaceRegion computes block-row bytesPerImage for ASTC/compressed textures",
        ),
        (
            " const uint64_t length=(r.size.depth>1?image*(r.size.depth-1):0)+row*r.size.height;\n if(!nmb_texture_get_bytes(",
            " const uint64_t length=(r.size.depth>1?(uint64_t)image*(r.size.depth-1):0)+(uint64_t)row*nbRegionRows(_descriptor.format,r.size.height);\n if(!nmb_texture_get_bytes("
                .into(),
            "getBytes computes block-row length for ASTC/compressed textures instead of 4x oversized texel height",
        ),
        (
            "- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level {\n [self getBytes:bytes bytesPerRow:row bytesPerImage:row*r.size.height fromRegion:r mipmapLevel:level slice:0];\n}\n",
            "- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level {\n [self getBytes:bytes bytesPerRow:row bytesPerImage:(NSUInteger)((uint64_t)row*nbRegionRows(_descriptor.format,r.size.height)) fromRegion:r mipmapLevel:level slice:0];\n}\n"
                .into(),
            "2D getBytes computes block-row bytesPerImage for ASTC/compressed textures",
        ),
        (
            " NmbTexture *handle=nmb_texture_new_on_buffer(buffer.handle,&descriptor,offset,row,surface);\n",
            " const uint32_t sw=nbSwizzleWord(d);\n NmbTexture *handle=(sw && nmb_texture_new_on_buffer_swizzle)?nmb_texture_new_on_buffer_swizzle(buffer.handle,&descriptor,offset,row,surface,sw):nmb_texture_new_on_buffer(buffer.handle,&descriptor,offset,row,surface);\n"
                .into(),
            "textureOnBuffer forwards MTLTextureDescriptor.swizzle to rt",
        ),
        (
            " NmbTexture *handle=nmb_texture_new_on_surface(buffer.handle,&descriptor,offset,row,IOSurfaceGetPixelFormat(surface),plane,\n  IOSurfaceGetWidth(surface),IOSurfaceGetHeight(surface),chromaOffset,chromaRow);\n",
            " const uint32_t sw=nbSwizzleWord(d);\n NmbTexture *handle=(sw && nmb_texture_new_on_surface_swizzle)?nmb_texture_new_on_surface_swizzle(buffer.handle,&descriptor,offset,row,IOSurfaceGetPixelFormat(surface),plane,IOSurfaceGetWidth(surface),IOSurfaceGetHeight(surface),chromaOffset,chromaRow,sw):nmb_texture_new_on_surface(buffer.handle,&descriptor,offset,row,IOSurfaceGetPixelFormat(surface),plane,IOSurfaceGetWidth(surface),IOSurfaceGetHeight(surface),chromaOffset,chromaRow);\n"
                .into(),
            "textureOnSurface forwards MTLTextureDescriptor.swizzle to rt",
        ),
        (
            " NmbTexture *handle=nmb_texture_new_linear(self.handle,&descriptor,offset,row,image);\n",
            " const uint32_t sw=nbSwizzleWord(d);\n NmbTexture *handle=(sw && nmb_texture_new_linear_swizzle)?nmb_texture_new_linear_swizzle(self.handle,&descriptor,offset,row,image,sw):nmb_texture_new_linear(self.handle,&descriptor,offset,row,image);\n"
                .into(),
            "newLinearTextureWithDescriptor forwards MTLTextureDescriptor.swizzle to rt",
        ),
        (
            " NmbTexture *handle=nmb_heap_new_texture(_handle,&descriptor,offset);\n",
            " const uint32_t sw=nbSwizzleWord(d);\n NmbTexture *handle=(sw && nmb_heap_new_texture_swizzle)?nmb_heap_new_texture_swizzle(_handle,&descriptor,offset,sw):nmb_heap_new_texture(_handle,&descriptor,offset);\n"
                .into(),
            "NBHeap textureWithDescriptor forwards MTLTextureDescriptor.swizzle to rt",
        ),
        (
            "  handle=nmb_texture_new(gDevice,&descriptor);\n",
            "  handle=(sw && nmb_texture_new_swizzle)?nmb_texture_new_swizzle(gDevice,&descriptor,sw):nmb_texture_new(gDevice,&descriptor);\n"
                .into(),
            "NBHeap fallback texture creation forwards MTLTextureDescriptor.swizzle to rt",
        ),
        (
            " NmbTexture *handle=nmb_texture_new(gDevice,&descriptor);noteFormat((uint32_t)descriptor.format,handle!=nullptr);\n",
            " const uint32_t sw=nbSwizzleWord(d);\n NmbTexture *handle=(sw && nmb_texture_new_swizzle)?nmb_texture_new_swizzle(gDevice,&descriptor,sw):nmb_texture_new(gDevice,&descriptor);noteFormat((uint32_t)descriptor.format,handle!=nullptr);\n"
                .into(),
            "newTextureWithDescriptor forwards MTLTextureDescriptor.swizzle to rt",
        ),
        (
            "static std::string gLoaderPath;   // the Turnip library the runtime loaded (its own handle is local to it)\n",
            "static std::string gLoaderPath;   // the Turnip library the runtime loaded (its own handle is local to it)\nstatic std::string gCacheDir;     // the shader-cache directory the device opened in (prewarm2.log)\n"
                .into(),
            "record the opened shader-cache directory in gCacheDir for prewarm2.log",
        ),
        (
            concat!(
                "@property(nonatomic) size_t length;\n",
                "- (id<MTLFunction>)nb_newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values zeroRest:(BOOL)zeroRest\n",
                "                                    error:(NSError **)error;\n",
                "@end\n",
                "@interface NBFunction : NBObject\n",
                "@property(nonatomic) NmbFunction *handle;\n",
                "@property(nonatomic,copy) NSString *name;\n"
            ),
            concat!(
                "@property(nonatomic) size_t length;\n",
                "@property(nonatomic) std::string contentPrint;\n",
                "- (id<MTLFunction>)nb_newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values zeroRest:(BOOL)zeroRest\n",
                "                                    error:(NSError **)error;\n",
                "@end\n",
                "@interface NBFunction : NBObject\n",
                "@property(nonatomic) NmbFunction *handle;\n",
                "@property(nonatomic,copy) NSString *name;\n",
                "@property(nonatomic,copy) NSString *sourceName;\n"
            )
            .into(),
            "NBLibrary caches contentPrint and NBFunction keeps sourceName for SOURCE@SPECIALIZED prewarm keys",
        ),
        (
            concat!(
                " NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);\n",
                " function.constantsText=text;function.library=self;function.constantValues=snapshot;if(error)*error=nil;return (id<MTLFunction>)function;\n"
            ),
            concat!(
                " NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.sourceName=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);\n",
                " function.constantsText=text;function.library=self;function.constantValues=snapshot;if(error)*error=nil;return (id<MTLFunction>)function;\n"
            )
            .into(),
            "nb_newFunctionWithName: sets NBFunction.sourceName",
        ),
        (
            concat!(
                " NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);\n",
                " function.library=self;return (id<MTLFunction>)function;\n"
            ),
            concat!(
                " NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.sourceName=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);\n",
                " function.library=self;return (id<MTLFunction>)function;\n"
            )
            .into(),
            "newFunctionWithName: sets NBFunction.sourceName",
        ),
        (
            concat!(
                " NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);\n",
                " return (id<MTLFunction>)function;\n"
            ),
            concat!(
                " NBFunction *function=[NBFunction new];function.handle=handle;function.name=name;function.sourceName=name;function.functionType=(MTLFunctionType)nmb_function_type(handle);\n",
                " return (id<MTLFunction>)function;\n"
            )
            .into(),
            "nb_newFunctionWithZeroConstants: sets NBFunction.sourceName",
        ),
        (
            concat!(
                "- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options\n",
                "                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {\n",
                " if(reflection)*reflection=nil;\n",
                " auto *p=new NBRenderDescriptor();\n"
            ),
            concat!(
                "- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options\n",
                "                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {\n",
                " if(reflection)*reflection=nil;\n",
                " // OneiOS: opt-in kept render pipeline states (oneios-prewarm=1) and async binary-archive compile (oneios-prewarm-archive=1).\n",
                " id oneiosKeptState(MTLRenderPipelineDescriptor *,MTLPipelineOption);\n",
                " if(!reflection)if(id kept=oneiosKeptState(d,options)){if(error)*error=nil;return (id<MTLRenderPipelineState>)kept;}\n",
                " auto *p=new NBRenderDescriptor();\n"
            )
            .into(),
            "newRenderPipelineStateWithDescriptor: checks opt-in oneiosKeptState before compiling",
        ),
        (
            concat!(
                " NBRenderPipeline *state=[NBRenderPipeline new];state.handle=handle;state.stateFormat=(uint32_t)d.colorAttachments[0].pixelFormat;gPipelines++;if(error)*error=nil;\n",
                " if(dumpDescribes())state.dumpInfo=renderDumpInfo(d);\n",
                " return (id<MTLRenderPipelineState>)state;\n"
            ),
            concat!(
                " NBRenderPipeline *state=[NBRenderPipeline new];state.handle=handle;state.stateFormat=(uint32_t)d.colorAttachments[0].pixelFormat;gPipelines++;if(error)*error=nil;\n",
                " if(dumpDescribes())state.dumpInfo=renderDumpInfo(d);\n",
                " void oneiosKeepState(MTLRenderPipelineDescriptor *,id,bool);\n",
                " oneiosKeepState(d,state,!reflection);\n",
                " return (id<MTLRenderPipelineState>)state;\n"
            )
            .into(),
            "newRenderPipelineStateWithDescriptor: notifies oneiosKeepState (opt-in prewarm/archive + always-on shader cache proof line)",
        ),
        (
            " if(cache && logGpuOn()){gJournalPath=std::string(cache)+\"/pipelines.log\";gJournalBegan=nowUs();}\n",
            " if(cache && cache[0])gCacheDir=cache;\n if(cache && logGpuOn()){gJournalPath=std::string(cache)+\"/pipelines.log\";gJournalBegan=nowUs();}\n"
                .into(),
            "native_bridge_metal_open stores cache path in gCacheDir",
        ),
        (
            concat!(
                "#if defined(__arm64e__)\n",
                " if(!base){NBLOG(@\"native-metal: no _MTLDevice\");return nil;}\n",
                "#else\n",
                " if(!base || class_getInstanceSize(base)!=536){NBLOG(@\"native-metal: unexpected _MTLDevice ABI\");return nil;}\n",
                "#endif\n"
            ),
            concat!(
                " // OneiOS (oneios-tool ios metal-stage-edit, NoNameBuilder 6f875ea6): the dynamic subclass adds no instance variables\n",
                " // and reads none of the base's, so the guest's own _MTLDevice is the one to allocate with. 536 is iPadOS 17.7.11's;\n",
                " // iOS 16.5 20F66's is 528, and != 536 refused every 20F66 device silently. As on arm64e (iOS 27), only a missing class is refused.\n",
                " if(!base){NBLOG(@\"native-metal: no _MTLDevice\");return nil;}\n"
            )
            .into(),
            "accept the guest's _MTLDevice size on non-arm64e too (iOS 16.5 20F66 is 528 vs 536; zero effect on arm64e iOS 27)",
        ),
        (
            concat!(
                "extern \"C\" size_t native_bridge_metal_formats(char *out,size_t size) {\n",
                " std::lock_guard<std::mutex> lock(gProblemLock);\n",
                " return native_bridge_metal_formats_locked(out,size);\n",
                "}"
            ),
            concat!(
                "extern \"C\" size_t native_bridge_metal_formats(char *out,size_t size) {\n",
                " std::lock_guard<std::mutex> lock(gProblemLock);\n",
                " return native_bridge_metal_formats_locked(out,size);\n",
                "}\n",
                "\n",
                "// ---- OneiOS: opt-in render pipeline prewarm (oneios-prewarm=1), opt-in async binary-archive compile\n",
                "// ---- (oneios-prewarm-archive=1), and always-on once-per-boot shader-cache telemetry line.\n",
                "// Ported from YumikoHayamato/OneiOS 5da0d970 (0009), 6b8d8b4d (SOURCE@SPECIALIZED), d80d0198 + 72dc37cb (0011),\n",
                "// and 3d3e37f2 (0012); BOTH prewarm and prewarm-archive stay strictly OPT-IN (default OFF on S24 Ultra).\n",
                "#include <fstream>\n",
                "#include <sstream>\n",
                "#include <pwd.h>\n",
                "#if __has_include(\"OneiOSTurnipBuild.h\")\n",
                "#include \"OneiOSTurnipBuild.h\"\n",
                "#endif\n",
                "#ifndef ONEIOS_TURNIP_BUILD\n",
                "#define ONEIOS_TURNIP_BUILD \"\"\n",
                "#endif\n",
                "static bool oneiosPrewarmOn(void) {\n",
                " static const bool on=[](){const char *v=getenv(\"ONEIOS_PREWARM\");return v && !strcmp(v,\"1\") && isRenderServer();}();\n",
                " return on;\n",
                "}\n",
                "static bool oneiosArchiveOn(void) {\n",
                " static const bool on=[](){const char *v=getenv(\"ONEIOS_PREWARM_ARCHIVE\");return v && !strcmp(v,\"1\") && isRenderServer();}();\n",
                " return on;\n",
                "}\n",
                "static std::mutex &gKeptLock=*new std::mutex;\n",
                "static std::unordered_map<std::string,id> &gKept=*new std::unordered_map<std::string,id>;\n",
                "static std::unordered_set<std::string> &gRecorded=*new std::unordered_set<std::string>;\n",
                "static std::unordered_set<std::string> &gArchiveQueued=*new std::unordered_set<std::string>;\n",
                "static std::atomic<uint64_t> gKeptHits{0},gKeptMade{0},gLastAsked{0};\n",
                "static std::atomic<uint64_t> gArchiveAsks{0},gArchiveHits{0},gArchiveMade{0},gArchiveFailed{0},gArchiveFull{0};\n",
                "static std::atomic<bool> gPrewarmStarted{false};\n",
                "static thread_local bool tPrewarming;\n",
                "static size_t oneiosKeptMost(void) {\n",
                " static const size_t most=[](){const char *v=getenv(\"ONEIOS_PREWARM_MAX\");long n=v?atol(v):1024;return (size_t)(n>0 && n<16384?n:1024);}();\n",
                " return most;\n",
                "}\n",
                "static std::string oneiosLibraryPrint(NBLibrary *library) {\n",
                " if(!library || !library.bytes || !library.length)return std::string();\n",
                " if(!library.contentPrint.empty())return library.contentPrint;\n",
                " const uint8_t *b=library.bytes;const size_t n=library.length,edge=n<65536?n:65536;uint64_t h=1469598103934665603ull;\n",
                " for(size_t i=0;i<edge;i++)h=(h^b[i])*1099511628211ull;\n",
                " for(size_t i=n-edge;i<n;i++)h=(h^b[i])*1099511628211ull;\n",
                " char text[48];snprintf(text,sizeof text,\"%zu.%016llx\",n,(unsigned long long)h);\n",
                " library.contentPrint=text;\n",
                " return library.contentPrint;\n",
                "}\n",
                "static std::string oneiosSortedWords(const std::string &text) {\n",
                " std::istringstream in(text);std::vector<std::string> words;std::string word;while(in>>word)words.push_back(word);\n",
                " std::sort(words.begin(),words.end());std::string out;for(const std::string &w:words){if(!out.empty())out+=\" \";out+=w;}\n",
                " return out;\n",
                "}\n",
                "static std::string oneiosFnToken(NBFunction *f) {\n",
                " const char *s=f.sourceName.UTF8String,*n=f.name.UTF8String;\n",
                " if(!s || !*s)return n && *n?n:\"-\";\n",
                " std::string t=s;\n",
                " if(n && *n && strcmp(n,s)){t+=\"@\";t+=n;}\n",
                " return t;\n",
                "}\n",
                "static id<MTLFunction> oneiosPrewarmFunction(id<MTLLibrary> library,const std::string &token,MTLFunctionConstantValues *values) {\n",
                " NSError *e=nil;(void)e;\n",
                " const size_t at=token.find('@');\n",
                " if(at==std::string::npos)\n",
                "  return values?[library newFunctionWithName:[NSString stringWithUTF8String:token.c_str()] constantValues:values error:&e]\n",
                "               :[library newFunctionWithName:[NSString stringWithUTF8String:token.c_str()]];\n",
                " MTLFunctionDescriptor *fd=[MTLFunctionDescriptor new];\n",
                " fd.name=[NSString stringWithUTF8String:token.substr(0,at).c_str()];\n",
                " fd.specializedName=[NSString stringWithUTF8String:token.substr(at+1).c_str()];\n",
                " fd.constantValues=values;\n",
                " return [library newFunctionWithDescriptor:fd error:&e];\n",
                "}\n",
                "static std::string oneiosPrewarmLine(MTLRenderPipelineDescriptor *d,NBFunction *vf,NBFunction *ff,bool sorted=false) {\n",
                " char head[160];\n",
                " snprintf(head,sizeof head,\"R t=0 us=0 ok=1 samples=%lu topo=%lu ds=%lu/%lu label=\",(unsigned long)d.rasterSampleCount,(unsigned long)d.inputPrimitiveTopology,\n",
                "     (unsigned long)d.depthAttachmentPixelFormat,(unsigned long)d.stencilAttachmentPixelFormat);\n",
                " std::string line=head;line+=d.label.length?d.label.UTF8String:\"-\";\n",
                " for(unsigned i=0;i<8;i++) {\n",
                "  MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[i];if(a.pixelFormat==MTLPixelFormatInvalid)continue;\n",
                "  snprintf(head,sizeof head,\" c%u=%lu:%lu:%d:%lu:%lu:%lu:%lu:%lu:%lu\",i,(unsigned long)a.pixelFormat,(unsigned long)a.writeMask,(int)a.blendingEnabled,\n",
                "      (unsigned long)a.sourceRGBBlendFactor,(unsigned long)a.destinationRGBBlendFactor,(unsigned long)a.rgbBlendOperation,(unsigned long)a.sourceAlphaBlendFactor,\n",
                "      (unsigned long)a.destinationAlphaBlendFactor,(unsigned long)a.alphaBlendOperation);\n",
                "  line+=head;\n",
                " }\n",
                " if(MTLVertexDescriptor *v=d.vertexDescriptor)for(unsigned i=0;i<31;i++) {\n",
                "  MTLVertexAttributeDescriptor *a=v.attributes[i];if(a.format==MTLVertexFormatInvalid)continue;\n",
                "  MTLVertexBufferLayoutDescriptor *l=v.layouts[a.bufferIndex<31?a.bufferIndex:0];\n",
                "  snprintf(head,sizeof head,\" a%u=%lu:%lu:%lu:%lu:%lu:%lu\",i,(unsigned long)a.format,(unsigned long)a.offset,(unsigned long)a.bufferIndex,(unsigned long)l.stride,\n",
                "      (unsigned long)l.stepFunction,(unsigned long)l.stepRate);\n",
                "  line+=head;\n",
                " }\n",
                " line+=\" | v \";line+=oneiosFnToken(vf);line+=\" \";line+=sorted?oneiosSortedWords(vf.constantsText):vf.constantsText;\n",
                " line+=\" | f \";line+=ff?oneiosFnToken(ff):std::string(\"-\");line+=\" \";line+=ff?(sorted?oneiosSortedWords(ff.constantsText):ff.constantsText):std::string();\n",
                " for(char &c:line)if(c=='\\n')c=' ';\n",
                " return line;\n",
                "}\n",
                "static std::string oneiosKeptKey(MTLRenderPipelineDescriptor *d,std::string *line) {\n",
                " NBFunction *vf=[(id)d.vertexFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.vertexFunction:nil;\n",
                " NBFunction *ff=[(id)d.fragmentFunction isKindOfClass:[NBFunction class]]?(NBFunction *)d.fragmentFunction:nil;\n",
                " if(!vf || (d.fragmentFunction && !ff))return std::string();\n",
                " if(d.vertexLinkedFunctions.functions.count || d.vertexLinkedFunctions.privateFunctions.count || d.fragmentLinkedFunctions.functions.count ||\n",
                "    d.fragmentLinkedFunctions.privateFunctions.count || d.vertexPreloadedLibraries.count || d.fragmentPreloadedLibraries.count)return std::string();\n",
                " if(d.maxTessellationFactor!=16 || d.tessellationPartitionMode!=MTLTessellationPartitionModePow2 || d.maxVertexAmplificationCount>1)return std::string();\n",
                " const std::string vp=oneiosLibraryPrint(vf.library),fp=ff?oneiosLibraryPrint(ff.library):std::string(\"-\");\n",
                " if(vp.empty() || fp.empty())return std::string();\n",
                " *line=oneiosPrewarmLine(d,vf,ff);\n",
                " const std::string key=oneiosPrewarmLine(d,vf,ff,true);\n",
                " char raster[96];\n",
                " snprintf(raster,sizeof raster,\" @%s/%s a2c=%d a2o=%d rast=%d icb=%d\",vp.c_str(),fp.c_str(),(int)d.alphaToCoverageEnabled,(int)d.alphaToOneEnabled,\n",
                "     (int)d.rasterizationEnabled,(int)d.supportIndirectCommandBuffers);\n",
                " return key+raster;\n",
                "}\n",
                "static std::string oneiosPrewarmPath(void) {\n",
                " static const std::string path=[](){\n",
                "  if(!gCacheDir.empty())return gCacheDir+\"/prewarm2.log\";\n",
                "  if(!gJournalPath.empty())return gJournalPath.substr(0,gJournalPath.rfind('/'))+\"/prewarm2.log\";\n",
                "  const passwd *user=getpwuid(getuid());\n",
                "  const std::string home=user && user->pw_dir && user->pw_dir[0]?user->pw_dir:\"/var/mobile\";\n",
                "  return home+\"/Library/Caches/com.apple.backboardd/m2v/prewarm2.log\";\n",
                " }();\n",
                " return path;\n",
                "}\n",
                "static void oneiosPrewarmRecord(const std::string &line) {\n",
                " static dispatch_queue_t queue=dispatch_queue_create(\"oneios.prewarm.record\",DISPATCH_QUEUE_SERIAL);\n",
                " const std::string copy=line,path=oneiosPrewarmPath();\n",
                " dispatch_async(queue,^{if(FILE *f=fopen(path.c_str(),\"a\")){fwrite(copy.data(),1,copy.size(),f);fputc('\\n',f);fclose(f);}});\n",
                "}\n",
                "static void oneiosCacheSay(const char *when) {\n",
                " uint64_t work[10]={};\n",
                " if(!gDevice || !nmb_device_work_stats(gDevice,work))return;\n",
                " const char *turnip=ONEIOS_TURNIP_BUILD;\n",
                " NBLOG(@\"native-metal: shader cache (%s): %llu found, %llu not found, %llu written; kept by translator %.12s, Turnip %.12s\",when,\n",
                "       (unsigned long long)work[7],(unsigned long long)work[8],(unsigned long long)work[9],nmb_runtime_build(),turnip[0]?turnip:\"(its LC_UUID)\");\n",
                "}\n",
                "static void oneiosArchiveSay(const char *when) {\n",
                " NBLOG(@\"native-metal: archive asks (%s): %llu asked, %llu answered from the kept states, %llu made in the background (%llu failed), %llu not queued (the %zu kept states' limit)\",\n",
                "       when,(unsigned long long)gArchiveAsks.load(),(unsigned long long)gArchiveHits.load(),(unsigned long long)gArchiveMade.load(),\n",
                "       (unsigned long long)gArchiveFailed.load(),(unsigned long long)gArchiveFull.load(),oneiosKeptMost());\n",
                "}\n",
                "static void oneiosArchiveMake(MTLRenderPipelineDescriptor *d,const std::string &queuedKey) {\n",
                " static dispatch_queue_t queue=dispatch_queue_create(\"oneios.prewarm.archive\",dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,QOS_CLASS_UTILITY,0));\n",
                " MTLRenderPipelineDescriptor *copy=[d copy];\n",
                " if(!copy)return;\n",
                " copy.binaryArchives=nil;\n",
                " const std::string key=queuedKey;\n",
                " dispatch_async(queue,^{\n",
                "  struct Flag {Flag(){tPrewarming=true;} ~Flag(){tPrewarming=false;}} flag;\n",
                "  while(nowUs()-gLastAsked.load()<100000)usleep(20000);\n",
                "  id<MTLDevice> device=gDeviceObject;if(!device)return;\n",
                "  @autoreleasepool {\n",
                "   NSError *e=nil;(void)e;\n",
                "   id<MTLRenderPipelineState> state=[device newRenderPipelineStateWithDescriptor:copy error:&e];\n",
                "   if(state)gArchiveMade++;else gArchiveFailed++;\n",
                "   if(state){std::lock_guard<std::mutex> lock(gKeptLock);gArchiveQueued.erase(key);}\n",
                "  }\n",
                "  const uint64_t done=gArchiveMade.load()+gArchiveFailed.load();\n",
                "  if(done==1 || done%64==0)oneiosArchiveSay(\"so far\");\n",
                "  usleep(4000);\n",
                " });\n",
                "}\n",
                "static void oneiosPrewarmStart(void);\n",
                "id oneiosKeptState(MTLRenderPipelineDescriptor *d,MTLPipelineOption options) {\n",
                " const bool wantPrewarm=oneiosPrewarmOn(),wantArchive=oneiosArchiveOn();\n",
                " if(!wantPrewarm && !wantArchive)return nil;\n",
                " const bool archiveAsk=(options & MTLPipelineOptionFailOnBinaryArchiveMiss)!=0;\n",
                " if(archiveAsk && !wantArchive)return nil;\n",
                " if(!tPrewarming)gLastAsked=nowUs();\n",
                " if(wantPrewarm && !gPrewarmStarted.exchange(true))oneiosPrewarmStart();\n",
                " std::string queued;\n",
                " {std::string line;std::lock_guard<std::mutex> lock(gKeptLock);\n",
                "  const std::string key=oneiosKeptKey(d,&line);if(key.empty())return nil;\n",
                "  if(archiveAsk)gArchiveAsks++;\n",
                "  auto it=gKept.find(key);\n",
                "  if(it!=gKept.end()) {\n",
                "   const uint64_t hits=++gKeptHits;\n",
                "   if(archiveAsk)gArchiveHits++;\n",
                "   if(hits%1000==0)NBLOG(@\"native-metal: kept states: %llu returned, %llu made\",(unsigned long long)hits,(unsigned long long)gKeptMade.load());\n",
                "   return it->second;\n",
                "  }\n",
                "  if(!archiveAsk)return nil;\n",
                "  if(gKept.size()+gArchiveQueued.size()>=oneiosKeptMost()){gArchiveFull++;return nil;}\n",
                "  if(!gArchiveQueued.insert(key).second)return nil;\n",
                "  queued=key;\n",
                " }\n",
                " oneiosArchiveMake(d,queued);\n",
                " return nil;\n",
                "}\n",
                "void oneiosKeepState(MTLRenderPipelineDescriptor *d,id state,bool keep) {\n",
                " if(isRenderServer()) {\n",
                "  static std::atomic<bool> asked{false};\n",
                "  if(!asked.exchange(true))\n",
                "   dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(60*NSEC_PER_SEC)),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{\n",
                "    oneiosCacheSay(\"60 s after the first render pipeline\");});\n",
                " }\n",
                " if(!keep || !state)return;\n",
                " const bool wantPrewarm=oneiosPrewarmOn(),wantArchive=oneiosArchiveOn();\n",
                " if(!wantPrewarm && !wantArchive)return;\n",
                " std::string line;bool record=false;\n",
                " {std::lock_guard<std::mutex> lock(gKeptLock);\n",
                "  const std::string key=oneiosKeptKey(d,&line);if(key.empty() || gKept.size()>=oneiosKeptMost())return;\n",
                "  if(!gKept.emplace(key,state).second)return;\n",
                "  gKeptMade++;if(wantPrewarm)record=gRecorded.insert(line).second;}\n",
                " if(record)oneiosPrewarmRecord(line);\n",
                "}\n",
                "struct OneiOSPrewarmLine {std::string vertex,vertexConstants,fragment,fragmentConstants;};\n",
                "static bool oneiosPrewarmParse(const std::string &text,MTLRenderPipelineDescriptor *d,OneiOSPrewarmLine *out) {\n",
                " const size_t v=text.find(\" | v \"),f=text.find(\" | f \");if(v==std::string::npos || f==std::string::npos || f<v)return false;\n",
                " if(text.find(\" ok=1 \")==std::string::npos)return false;\n",
                " const std::string fields=text.substr(0,v);\n",
                " auto stage=[](const std::string &part,std::string *name,std::string *constants) {\n",
                "  const size_t space=part.find(' ');*name=part.substr(0,space);*constants=space==std::string::npos?std::string():part.substr(space+1);\n",
                "  const size_t bar=constants->find(\" | \");if(bar!=std::string::npos)constants->resize(bar);\n",
                "  while(!constants->empty() && constants->back()==' ')constants->pop_back();\n",
                " };\n",
                " stage(text.substr(v+5,f-v-5),&out->vertex,&out->vertexConstants);\n",
                " stage(text.substr(f+5),&out->fragment,&out->fragmentConstants);\n",
                " if(out->vertex.empty() || out->vertex==\"-\")return false;\n",
                " std::istringstream words(fields);std::string word;\n",
                " while(words>>word) {\n",
                "  const size_t eq=word.find('=');if(eq==std::string::npos)continue;\n",
                "  const std::string k=word.substr(0,eq),value=word.substr(eq+1);\n",
                "  unsigned long n[9]={};\n",
                "  if(k==\"samples\")d.rasterSampleCount=strtoul(value.c_str(),nullptr,10);\n",
                "  else if(k==\"topo\")d.inputPrimitiveTopology=(MTLPrimitiveTopologyClass)strtoul(value.c_str(),nullptr,10);\n",
                "  else if(k==\"ds\"){if(sscanf(value.c_str(),\"%lu/%lu\",&n[0],&n[1])==2){d.depthAttachmentPixelFormat=(MTLPixelFormat)n[0];d.stencilAttachmentPixelFormat=(MTLPixelFormat)n[1];}}\n",
                "  else if(k==\"label\"){if(value!=\"-\")d.label=[NSString stringWithUTF8String:value.c_str()];}\n",
                "  else if(k.size()==2 && k[0]=='c' && k[1]>='0' && k[1]<='7') {\n",
                "   if(sscanf(value.c_str(),\"%lu:%lu:%lu:%lu:%lu:%lu:%lu:%lu:%lu\",&n[0],&n[1],&n[2],&n[3],&n[4],&n[5],&n[6],&n[7],&n[8])!=9)return false;\n",
                "   MTLRenderPipelineColorAttachmentDescriptor *a=d.colorAttachments[k[1]-'0'];\n",
                "   a.pixelFormat=(MTLPixelFormat)n[0];a.writeMask=(MTLColorWriteMask)n[1];a.blendingEnabled=n[2]!=0;a.sourceRGBBlendFactor=(MTLBlendFactor)n[3];\n",
                "   a.destinationRGBBlendFactor=(MTLBlendFactor)n[4];a.rgbBlendOperation=(MTLBlendOperation)n[5];a.sourceAlphaBlendFactor=(MTLBlendFactor)n[6];\n",
                "   a.destinationAlphaBlendFactor=(MTLBlendFactor)n[7];a.alphaBlendOperation=(MTLBlendOperation)n[8];\n",
                "  } else if(k.size()>=2 && k[0]=='a' && isdigit((unsigned char)k[1])) {\n",
                "   const unsigned i=(unsigned)atoi(k.c_str()+1);if(i>=31)return false;\n",
                "   if(sscanf(value.c_str(),\"%lu:%lu:%lu:%lu:%lu:%lu\",&n[0],&n[1],&n[2],&n[3],&n[4],&n[5])!=6 || n[2]>=31)return false;\n",
                "   if(!d.vertexDescriptor)d.vertexDescriptor=[MTLVertexDescriptor vertexDescriptor];\n",
                "   MTLVertexAttributeDescriptor *a=d.vertexDescriptor.attributes[i];a.format=(MTLVertexFormat)n[0];a.offset=n[1];a.bufferIndex=n[2];\n",
                "   MTLVertexBufferLayoutDescriptor *l=d.vertexDescriptor.layouts[n[2]];l.stride=n[3];l.stepFunction=(MTLVertexStepFunction)n[4];l.stepRate=n[5];\n",
                "  }\n",
                " }\n",
                " return true;\n",
                "}\n",
                "static bool oneiosPrewarmConstants(const std::string &text,MTLFunctionConstantValues **out) {\n",
                " *out=nil;if(text.empty())return true;\n",
                " MTLFunctionConstantValues *values=[MTLFunctionConstantValues new];\n",
                " std::istringstream words(text);std::string word;\n",
                " while(words>>word) {\n",
                "  const size_t c1=word.find(':'),c2=c1==std::string::npos?std::string::npos:word.find(':',c1+1);if(c2==std::string::npos)return false;\n",
                "  const std::string name=word.substr(0,c1),hex=word.substr(c2+1);const unsigned long type=strtoul(word.c_str()+c1+1,nullptr,10);\n",
                "  if(hex.size()%2 || hex.size()>128)return false;\n",
                "  uint8_t bytes[64]={};for(size_t i=0;i<hex.size()/2;i++)bytes[i]=(uint8_t)strtoul(hex.substr(i*2,2).c_str(),nullptr,16);\n",
                "  if(!name.empty() && name[0]=='#')[values setConstantValue:bytes type:(MTLDataType)type atIndex:(NSUInteger)strtoul(name.c_str()+1,nullptr,10)];\n",
                "  else [values setConstantValue:bytes type:(MTLDataType)type withName:[NSString stringWithUTF8String:name.c_str()]];\n",
                " }\n",
                " *out=values;return true;\n",
                "}\n",
                "static std::string oneiosPrewarmLineKey(const std::string &text) {\n",
                " const size_t at=text.find(\" samples=\"),f=text.find(\" | f \");\n",
                " if(at==std::string::npos || f==std::string::npos || f<at)return std::string();\n",
                " std::string key=text.substr(at);const size_t callers=key.rfind(\" | \");\n",
                " if(callers!=std::string::npos && callers>key.find(\" | f \"))key.resize(callers);\n",
                " return key;\n",
                "}\n",
                "static void oneiosPrewarmStart(void) {\n",
                " const std::string path=oneiosPrewarmPath(),dir=path.substr(0,path.rfind('/'));\n",
                " std::vector<std::string> own;\n",
                " {std::ifstream in(path);std::string text;std::unordered_set<std::string> keys;\n",
                "  while(std::getline(in,text))if(!text.compare(0,2,\"R \")){const std::string key=oneiosPrewarmLineKey(text);if(!key.empty() && keys.insert(key).second)own.push_back(text);}\n",
                "  std::lock_guard<std::mutex> lock(gKeptLock);for(const std::string &l:own)gRecorded.insert(l);}\n",
                " dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{\n",
                "  struct Flag {Flag(){tPrewarming=true;} ~Flag(){tPrewarming=false;}} flag;\n",
                "  struct stat st={};\n",
                "  if(stat(path.c_str(),&st)==0 && st.st_size>(1<<20)){\n",
                "   const std::string fresh=path+\".new\";\n",
                "   if(FILE *f=fopen(fresh.c_str(),\"w\")){for(const std::string &l:own){fwrite(l.data(),1,l.size(),f);fputc('\\n',f);}fclose(f);rename(fresh.c_str(),path.c_str());}\n",
                "  }\n",
                "  sleep(20);\n",
                "  const uint64_t began=nowUs();\n",
                "  std::vector<std::string> lines=own;std::vector<std::string> libraries={\"/System/Library/Frameworks/QuartzCore.framework/default.metallib\"};\n",
                "  std::unordered_set<std::string> seen;for(const std::string &l:own)seen.insert(oneiosPrewarmLineKey(l));\n",
                "  {std::ifstream in(dir+\"/pipelines.log\");std::string text;\n",
                "   while(std::getline(in,text)) {\n",
                "    if(!text.compare(0,2,\"R \")) {\n",
                "     const std::string key=oneiosPrewarmLineKey(text);\n",
                "     if(!key.empty() && seen.insert(key).second)lines.push_back(text);\n",
                "    } else if(!text.compare(0,2,\"L \")) {\n",
                "     const size_t at=text.find(\" src=file:\"),end=text.find(\" fns=\");\n",
                "     if(at!=std::string::npos && end!=std::string::npos && end>at+10) {\n",
                "      const std::string library=text.substr(at+10,end-at-10);\n",
                "      if(std::find(libraries.begin(),libraries.end(),library)==libraries.end())libraries.push_back(library);\n",
                "     }\n",
                "    }\n",
                "   }}\n",
                "  id<MTLDevice> device=gDeviceObject;if(!device)return;\n",
                "  std::vector<id<MTLLibrary>> loaded;\n",
                "  for(const std::string &file:libraries){NSError *e=nil;id<MTLLibrary> l=[device newLibraryWithFile:[NSString stringWithUTF8String:file.c_str()] error:&e];if(l)loaded.push_back(l);}\n",
                "  // This cache is private to replay; foreground/archive callers and pipeline keys are unchanged.\n",
                "  using FunctionCache=std::unordered_map<std::string,id<MTLFunction>>;\n",
                "  std::vector<FunctionCache> functions(loaded.size());\n",
                "  const size_t maxFunctions=256;size_t cached=0,resolved=0,reused=0;\n",
                "  auto resolve=[&](size_t i,const std::string &token,const std::string &constants,MTLFunctionConstantValues *values) {\n",
                "   // token includes SOURCE@SPECIALIZED, and library slot is part of the identity.\n",
                "   std::string key=token;key.push_back('\\0');key+=constants;\n",
                "   auto &cache=functions[i];auto it=cache.find(key);\n",
                "   if(it!=cache.end()){reused++;return it->second;}\n",
                "   resolved++;id<MTLFunction> function=oneiosPrewarmFunction(loaded[i],token,values);\n",
                "   if(function && cached<maxFunctions){cache.emplace(std::move(key),function);cached++;}\n",
                "   return function;  // preserve lookup order, and retry every miss as before\n",
                "  };\n",
                "  unsigned made=0,refused=0,kept=0;size_t done=0;\n",
                "  for(const std::string &text:lines) {\n",
                "   if(++done>oneiosKeptMost())break;\n",
                "   while(nowUs()-gLastAsked.load()<100000)usleep(20000);\n",
                "   @autoreleasepool {\n",
                "    MTLRenderPipelineDescriptor *d=[MTLRenderPipelineDescriptor new];OneiOSPrewarmLine p;\n",
                "    if(!oneiosPrewarmParse(text,d,&p)){refused++;continue;}\n",
                "    MTLFunctionConstantValues *vc=nil,*fc=nil;\n",
                "    if(!oneiosPrewarmConstants(p.vertexConstants,&vc) || !oneiosPrewarmConstants(p.fragmentConstants,&fc)){refused++;continue;}\n",
                "    bool found=false;\n",
                "    for(size_t i=0;i<loaded.size();i++) {\n",
                "     id<MTLFunction> vf=resolve(i,p.vertex,p.vertexConstants,vc);\n",
                "     if(!vf)continue;\n",
                "     id<MTLFunction> ff=nil;\n",
                "     if(p.fragment!=\"-\" && !p.fragment.empty()) {\n",
                "      ff=resolve(i,p.fragment,p.fragmentConstants,fc);\n",
                "      if(!ff)continue;\n",
                "     }\n",
                "     d.vertexFunction=vf;d.fragmentFunction=ff;found=true;break;\n",
                "    }\n",
                "    if(!found){refused++;continue;}\n",
                "    {std::string line;std::lock_guard<std::mutex> lock(gKeptLock);const std::string key=oneiosKeptKey(d,&line);if(key.empty()){refused++;continue;}\n",
                "     if(gKept.count(key)){kept++;continue;}}\n",
                "    NSError *e=nil;(void)e;\n",
                "    id<MTLRenderPipelineState> state=[device newRenderPipelineStateWithDescriptor:d error:&e];\n",
                "    if(state)made++;else refused++;\n",
                "   }\n",
                "   usleep(4000);\n",
                "  }\n",
                "  NBLOG(@\"native-metal: prewarm: %u of %zu descriptors made in %llu ms (%u refused, %u already kept)\",made,lines.size(),\n",
                "        (unsigned long long)((nowUs()-began)/1000),refused,kept);\n",
                "  NBLOG(@\"native-metal: prewarm functions: %zu resolved, %zu reused, %zu retained\",resolved,reused,cached);\n",
                "  if(oneiosArchiveOn())oneiosArchiveSay(\"at the boot pass's end\");\n",
                "  oneiosCacheSay(\"at the boot pass's end\");\n",
                " });\n",
                "}"
            )
            .into(),
            "append opt-in render pipeline prewarm (SOURCE@SPECIALIZED), opt-in async binary-archive compile, and always-on shader-cache proof line",
        ),
    ]
}

/// Key shader priming (`PrimeShaders.h::buildId`) by Turnip's `-Dtu-build-id` (`OneiOSTurnipBuild.h`, written by
/// `build-turnip-darwin.py`) rather than the dylib's per-link `LC_UUID`, so rebuilds whose Mesa/Turnip sources did not
/// change keep primed caches instead of re-priming every metallib on first boot.
fn prime_shaders_edits() -> Vec<(&'static str, String, &'static str)> {
    vec![
        (
            "static std::string buildId() {\n    return std::string(nmb_runtime_build()) + \"-\" + imageUuid(\"/libvulkan_freedreno.dylib\");\n}\n",
            concat!(
                "#if __has_include(\"OneiOSTurnipBuild.h\")\n",
                "#include \"OneiOSTurnipBuild.h\"\n",
                "#endif\n",
                "#ifndef ONEIOS_TURNIP_BUILD\n",
                "#define ONEIOS_TURNIP_BUILD \"\"\n",
                "#endif\n",
                "static std::string buildId() {\n",
                "    const std::string turnip = ONEIOS_TURNIP_BUILD;\n",
                "    return std::string(nmb_runtime_build()) + \"-\" + (turnip.empty() ? imageUuid(\"/libvulkan_freedreno.dylib\") : turnip);\n",
                "}\n"
            )
            .into(),
            "PrimeShaders.h keys buildId() by ONEIOS_TURNIP_BUILD (falling back to libvulkan_freedreno.dylib LC_UUID)",
        ),
        (
            "        waited += waitForQuiet();\n        native_prime_compiling = 3;\n        id<MTLLibrary> lib = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path.c_str())] error:&error];\n",
            concat!(
                "        // OneiOS: skip Apple-GPU Mach-O binary archives (MH_MAGIC_64 0xfeedfacf, e.g. *_bin.metallib),\n",
                "        // which carry AGX machine code instead of AIR bitcode and are not MTLB libraries.\n",
                "        if (FILE *fp = fopen(path.c_str(), \"rb\")) {\n",
                "            uint32_t magic = 0;\n",
                "            const bool got = fread(&magic, sizeof magic, 1, fp) == 1;\n",
                "            fclose(fp);\n",
                "            if (got && (magic == MH_MAGIC_64 || magic == MH_CIGAM_64)) return path + \" skipped=binary-archive\";\n",
                "        }\n",
                "        waited += waitForQuiet();\n",
                "        native_prime_compiling = 3;\n",
                "        id<MTLLibrary> lib = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path.c_str())] error:&error];\n"
            )
            .into(),
            "PrimeShaders.h skips MH_MAGIC_64 Apple-GPU binary archives (*_bin.metallib) before opening them as MTLB",
        ),
        (
            "                if (type != MTLFunctionTypeKernel && type != MTLFunctionTypeVertex) continue;\n",
            concat!(
                "                if (type != MTLFunctionTypeKernel && type != MTLFunctionTypeVertex) continue;\n",
                "                // OneiOS: tile shaders need TileAttachments and are unused when supportsTileShaders is false.\n",
                "                if (type == MTLFunctionTypeKernel && [name hasPrefix:@\"tile_\"]) {++skipped; continue;}\n"
            )
            .into(),
            "PrimeShaders.h skips tile_* kernels that require TileAttachments when tile shaders are unsupported",
        ),
    ]
}

fn first_line(cmd: &[&str], stderr: bool) -> String {
    let Some((prog, args)) = cmd.split_first() else { return String::new() };
    match std::process::Command::new(prog).args(args).output() {
        Ok(o) => String::from_utf8_lossy(if stderr { &o.stderr } else { &o.stdout })
            .lines()
            .next()
            .unwrap_or("")
            .trim()
            .to_string(),
        Err(_) => String::new(),
    }
}

fn git_head(path: &Path) -> String {
    match std::process::Command::new("git").arg("-C").arg(path).args(["rev-parse", "HEAD"]).output() {
        Ok(o) => String::from_utf8_lossy(&o.stdout).trim().to_string(),
        Err(_) => String::new(),
    }
}

fn env(k: &str) -> Result<String> {
    std::env::var(k).map_err(|_| anyhow!("{k} is not set (scripts/ios/env.sh sets it)"))
}

/// `ios metal-record ROOT BUNDLE RECORD HOOKS TARGET`: NativeAdrenoMetal.build.json, the SDK, the stubs, the pins,
/// the sizes and the CDHashes (the environment is scripts/ios/env.sh's).
pub fn record(root: &Path, bundle: &Path, record: &Path, hooks: &Path, target: &str) -> Result<()> {
    let mut files = Map::new();
    for name in ["NativeAdrenoMetal", "libvulkan_freedreno.dylib"] {
        let path = bundle.join(name);
        let data = std::fs::read(&path).with_context(|| path.display().to_string())?;
        let info = oneios_tweaks::macho::describe(&data)
            .map_err(|e| anyhow!("{}: {e}", path.display()))?
            .into_iter()
            .next()
            .ok_or_else(|| anyhow!("{}: no slice", path.display()))?;
        let mut f = Map::new();
        f.insert("bytes".into(), Value::Number(data.len().into()));
        f.insert("cdhash".into(), Value::String(info.cdhash));
        f.insert("arch".into(), Value::String(info.arch));
        f.insert("page_size".into(), Value::Number(info.page_size.into()));
        f.insert("identifier".into(), Value::String(info.identifier));
        f.insert("minos".into(), info.minos.map(Value::String).unwrap_or(Value::Null));
        files.insert(name.into(), Value::Object(f));
    }
    let mut cdhashes: Vec<String> = files
        .values()
        .filter_map(|f| if let Value::Object(m) = f { m.get("cdhash").map(Value::text) } else { None })
        .collect();
    cdhashes.sort();
    let tbd_root = std::path::PathBuf::from(env("IOS_TBD")?);
    let tbd = tbd_root.join("tbd.json");
    let checked_with_guest_stubs = tbd_root.join("usr/lib/libSystem.B.tbd").is_file();
    let stubs = if tbd.exists() { oneios_json::read(&tbd.to_string_lossy())? } else { Value::Null };
    let mut sdk = Map::new();
    sdk.insert("path".into(), Value::String(env("IOS_SDK")?));
    sdk.insert("version".into(), Value::String(env("IOS_SDK_VERSION")?));
    let mut sources = Map::new();
    for name in ["NativeMetal", "metal2vulkan", "mesa-droidvm", "Droid-VM-UniXNU", "NativeAdreno", "AdrenoPM4"] {
        sources.insert(name.into(), Value::String(git_head(&root.join("external").join(name))));
    }
    let ld_version = std::env::var("IOS_LD_VERSION").unwrap_or_default();
    let mut r = Map::new();
    r.insert("bundle".into(), Value::String("NativeAdrenoMetal.bundle".into()));
    r.insert("target".into(), Value::String(target.into()));
    r.insert("files".into(), Value::Object(files.clone()));
    r.insert("cdhashes".into(), Value::Array(cdhashes.into_iter().map(Value::String).collect()));
    r.insert("sdk".into(), Value::Object(sdk));
    r.insert("stubs".into(), stubs);
    r.insert("deployment_target".into(), Value::String(env("IOS_MIN")?));
    r.insert("clang".into(), Value::String(first_line(&[&env("IOS_CLANG")?, "--version"], false)));
    r.insert("ld64".into(), if ld_version.is_empty() { Value::Null } else { Value::String(ld_version) });
    r.insert("linker".into(), Value::String(first_line(&[&env("IOS_LD")?, "-v"], true)));
    r.insert("rustc".into(), Value::String(first_line(&["rustc", "+1.98.0", "--version"], false)));
    r.insert("sources".into(), Value::Object(sources));
    let hooks_rel =
        hooks.strip_prefix(root).map(|p| p.display().to_string()).unwrap_or_else(|_| hooks.display().to_string());
    r.insert("hooks".into(), Value::String(hooks_rel));
    let check = if checked_with_guest_stubs {
        "ios macho-check passed against the guest's shared-cache stubs"
    } else {
        "ios macho-check passed against the iPhoneOS SDK's stubs"
    };
    r.insert("check".into(), Value::String(check.into()));
    std::fs::write(record, oneios_json::to_pretty(&Value::Object(r)))?;
    println!("metal: built for {target}");
    for (name, f) in &files {
        if let Value::Object(m) = f {
            let g = |k: &str| m.get(k).map(Value::text).unwrap_or_default();
            println!(
                "metal:   {name}: {} bytes, CDHash {} ({}, {}-byte pages)",
                g("bytes"),
                g("cdhash"),
                g("arch"),
                g("page_size")
            );
        }
    }
    println!("metal:   SDK {} {}", env("IOS_SDK_VERSION")?, env("IOS_SDK")?);
    Ok(())
}

/// The sidecar's limit in xnuhost.
pub use crate::addon::ADDON_MAX;

/// A file of a sidecar: its name below /private/var/ngpu, its mode and its bytes.
type AddonFile = crate::addon::AddonFile;

fn file_mode(p: &Path) -> Result<u32> {
    use std::os::unix::fs::PermissionsExt;
    Ok(if std::fs::metadata(p).with_context(|| p.display().to_string())?.permissions().mode() & 0o111 != 0 {
        0o755
    } else {
        0o644
    })
}

/// The Galaxy A56's Metal plug-in (userland/metal-amd): a bundle folder of this name keeps it under addons/.
const RADEON_BUNDLE: &str = "OneiOSRadeonMetal";
/// The Galaxy A56's OpenGL ES (userland/metal-amd/gl, docs/a56-gpu.md 4a): a bundle folder of this name keeps it too.
const RADEON_GL_BUNDLE: &str = "OneiOSRadeonGL";

/// The name a Metal bundle has under addons/: the A56's plug-in (a folder named `OneiOSRadeonMetal.bundle`) keeps its
/// own; every other folder is the Adreno plug-in, NativeAdrenoMetal, whatever the folder is called (as before the
/// A56's plug-in existed: out/userland and out/userland-rt both hold one).
fn addon_bundle_name(bundle: &Path) -> &'static str {
    match bundle.file_name().and_then(|n| n.to_str()) {
        Some(n) if n.strip_suffix(".bundle") == Some(RADEON_BUNDLE) => RADEON_BUNDLE,
        Some(n) if n.strip_suffix(".bundle") == Some(RADEON_GL_BUNDLE) => RADEON_GL_BUNDLE,
        _ => "NativeAdrenoMetal",
    }
}

/// The Metal plug-in's files as the kernel's 0031 union wants them: `addons/<name>.bundle/...` in os.walk's order, then
/// the `addons/<name>.publish` marker (the name: [`addon_bundle_name`]).
fn metal_files(bundle: &Path) -> Result<Vec<AddonFile>> {
    if addon_bundle_name(bundle) == RADEON_GL_BUNDLE {
        bail!("{}: the A56's OpenGL ES bundle is not a Metal plug-in: give it with --gl", bundle.display());
    }
    bundle_files(bundle, true)
}

/// The A56's OpenGL ES bundle (a folder named `OneiOSRadeonGL.bundle`) under addons/ beside the Metal plug-in:
/// `addons/OneiOSRadeonGL.bundle/...`, which 0031's union puts in /System/Library/Extensions, where libGFXShared loads
/// the accelerator's IOGLESBundleName. No .publish marker (that is the Metal plug-in's).
fn gl_files(bundle: &Path) -> Result<Vec<AddonFile>> {
    if addon_bundle_name(bundle) != RADEON_GL_BUNDLE {
        bail!("{}: not an OneiOSRadeonGL.bundle folder (userland/metal-amd/gl/build.sh plugin)", bundle.display());
    }
    bundle_files(bundle, false)
}

fn bundle_files(bundle: &Path, publish: bool) -> Result<Vec<AddonFile>> {
    let mut files: Vec<AddonFile> = Vec::new();
    let name = addon_bundle_name(bundle);
    fn walk(dir: &Path, rel: &str, bundle: &str, out: &mut Vec<AddonFile>) -> Result<()> {
        let mut entries: Vec<_> =
            std::fs::read_dir(dir).with_context(|| dir.display().to_string())?.flatten().collect();
        entries.sort_by_key(|e| e.file_name());
        // os.walk's order: this folder's files (by name), then each folder (by name)
        let (mut dirs, mut names) = (Vec::new(), Vec::new());
        for e in entries {
            let p = e.path();
            if p.is_dir() {
                dirs.push(e);
            } else {
                names.push(e);
            }
        }
        for e in names {
            let p = e.path();
            let name = e.file_name().to_string_lossy().into_owned();
            let r = if rel.is_empty() { name } else { format!("{rel}/{name}") };
            out.push((format!("addons/{bundle}.bundle/{r}"), file_mode(&p)?, std::fs::read(&p)?));
        }
        for e in dirs {
            let name = e.file_name().to_string_lossy().into_owned();
            walk(&e.path(), &if rel.is_empty() { name } else { format!("{rel}/{name}") }, bundle, out)?;
        }
        Ok(())
    }
    walk(bundle, "", name, &mut files)?;
    if publish {
        files.push((format!("addons/{name}.publish"), 0o644, b"1\n".to_vec()));
    }
    Ok(files)
}

/// The capture plug-in as the kernel's 0090 wants it: `camera/MediaCapture/H9ISP.mediacapture`, from DIR (the
/// output folder of userland/camera/build.sh) or from the file itself.
fn camera_files(dir: &Path) -> Result<Vec<AddonFile>> {
    let file = if dir.is_dir() { dir.join("H9ISP.mediacapture") } else { dir.to_path_buf() };
    if file.file_name().and_then(|n| n.to_str()) != Some("H9ISP.mediacapture") {
        bail!("{}: not H9ISP.mediacapture (or a folder that holds it)", file.display());
    }
    let data =
        std::fs::read(&file).with_context(|| format!("{}: run userland/camera/build.sh first", file.display()))?;
    Ok(vec![("camera/MediaCapture/H9ISP.mediacapture".into(), file_mode(&file)?, data)])
}

/// `ios gpuaddon BUNDLE OUTPUT`: the Metal bundle alone as the boot addon (byte for byte what it was before
/// `ios addon`).
pub fn gpuaddon(bundle: &Path, output: &Path, gl: Option<&Path>) -> Result<()> {
    let mut files = metal_files(bundle)?;
    if let Some(gl) = gl {
        files.extend(gl_files(gl)?);
    }
    let blob = boot_addon::pack(&files)?;
    std::fs::write(output, &blob).with_context(|| output.display().to_string())?;
    println!("metal: {}: {} files, {} bytes", output.display(), files.len(), blob.len());
    Ok(())
}

/// `ios addon OUTPUT [--metal BUNDLE] [--camera DIR] [--compat DIR]`: the boot addon (the kernel.kc.gpuaddon sidecar)
/// with the Metal plug-in under addons/ (hosted 0031's union), the capture plug-in under camera/ (hosted 0090's),
/// the 3 compat shims under addons/ (hosted 0031), or any combination; and OUTPUT.cdhashes, one `CDHASH NAME` line
/// for each Mach-O file in it: the CDHashes the image's owner-trust.json must list (`oneios-tool phone addon OUTPUT`
/// adds them).
pub fn addon(output: &Path, metal: Option<&Path>, camera: Option<&Path>, gl: Option<&Path>) -> Result<()> {
    addon_with(output, metal, camera, gl, None, None, false, None)
}

/// The composable form of [`addon`]. `compat` adds the 3 signed compatibility shim dylibs under `addons/`;
/// `merge` keeps an existing sidecar's Metal/camera (or other) files; `service_tree` adds the OneiOS service
/// namespace from a TREE/oneios layout (hosted 0121).
#[allow(clippy::too_many_arguments)]
pub fn addon_with(
    output: &Path,
    metal: Option<&Path>,
    camera: Option<&Path>,
    gl: Option<&Path>,
    compat: Option<&Path>,
    merge: Option<&Path>,
    replace: bool,
    service_tree: Option<&Path>,
) -> Result<()> {
    if metal.is_none() && camera.is_none() && compat.is_none() && merge.is_none() && service_tree.is_none() {
        bail!("ios addon OUTPUT --metal BUNDLE and/or --camera DIR, --compat DIR, --service-tree DIR or --merge ADDON: nothing to put in it");
    }
    let mut files = if let Some(path) = merge {
        let bytes = std::fs::read(path).with_context(|| path.display().to_string())?;
        boot_addon::read(&bytes).with_context(|| format!("{}: invalid existing addon", path.display()))?
    } else {
        Vec::new()
    };
    let mut added = Vec::new();
    if let Some(bundle) = metal {
        added.extend(metal_files(bundle)?);
    }
    if let Some(bundle) = gl {
        added.extend(gl_files(bundle)?);
    }
    if let Some(dir) = camera {
        added.extend(camera_files(dir)?);
    }
    if let Some(dir) = compat {
        added.extend(boot_addon::compat_files(dir)?);
    }
    if let Some(tree) = service_tree {
        added.extend(boot_addon::service_tree_files(tree)?);
    }
    if replace {
        let Some(path) = merge else { bail!("ios addon --replace needs --merge ADDON: there is nothing to replace") };
        let dropped = boot_addon::replace(&mut files, &added, camera.is_some());
        println!(
            "addon: --replace: {} of {}'s files left out for the ones given ({})",
            dropped.len(),
            path.display(),
            if dropped.is_empty() { "none matched".to_owned() } else { dropped.join(", ") }
        );
    }
    files.extend(added);
    // Refuse collisions before writing either output. A service addon must never displace a Metal/camera file.
    files = boot_addon::merge(&[], &files)?;
    let (blob, cdhashes) = boot_addon::write(output, &files)?;
    let list = format!("{}.cdhashes", output.display());
    let count = |prefix: &str| files.iter().filter(|(name, _, _)| name.starts_with(prefix)).count();
    println!(
        "addon: {}: {} files ({} under addons/, {} under camera/, {} OneiOS service files), {} bytes; {} CDHashes in {list}",
        output.display(),
        files.len(),
        count("addons/"),
        count("camera/"),
        count("oneios/"),
        blob.len(),
        cdhashes.lines().count()
    );
    Ok(())
}

/// The Galaxy A56's boot addon in memory: the Metal plug-in (`OneiOSRadeonMetal.bundle`) and, when given, its OpenGL ES
/// (`OneiOSRadeonGL.bundle`) under addons/, as `ios gpuaddon BUNDLE OUT --gl GL` writes it, and the CDHash of every Mach-O
/// in it (sorted, each once): what the image's owner-trust.json must list. The phone's Update the kernel and Make iOS image
/// build it from the staged runtime's lib/guest/ (oneios-imagebuild a56gpu; docs/a56-gpu.md 6).
pub fn a56_addon(metal: &Path, gl: Option<&Path>) -> Result<(Vec<u8>, Vec<String>)> {
    if addon_bundle_name(metal) != RADEON_BUNDLE {
        bail!("{}: not an OneiOSRadeonMetal.bundle folder (userland/metal-amd/air/build.sh plugin)", metal.display());
    }
    let mut files = metal_files(metal)?;
    if let Some(gl) = gl {
        files.extend(gl_files(gl)?);
    }
    let mut cdhashes: Vec<String> = Vec::new();
    for (_, _, data) in &files {
        if data.get(..4) == Some(&[0xcf, 0xfa, 0xed, 0xfe]) {
            let slices = oneios_tweaks::macho::describe(data).map_err(|e| anyhow!("{e}"))?;
            cdhashes.extend(slices.into_iter().map(|s| s.cdhash));
        }
    }
    cdhashes.sort();
    cdhashes.dedup();
    Ok((boot_addon::pack(&files)?, cdhashes))
}

/// `ios bundle-record ROOT BUNDLE RECORD TARGET [SOURCE...]`: the build record of one of our guest bundles (the Galaxy
/// A56's OneiOSRadeonMetal and OneiOSRadeonGL), in the shape of NativeAdrenoMetal.build.json that runtime/package.sh
/// and the package's guest check read: "bundle", "target", "files" (each Mach-O of the bundle: bytes, cdhash, arch,
/// page_size, identifier, minos), "cdhashes" and "sources" (each SOURCE `NAME` is external/NAME's HEAD in ROOT, or
/// `NAME=COMMIT` as given: a source outside external/, as iOSPlus10's NegroniGL).
pub fn bundle_record(root: &Path, bundle: &Path, record: &Path, target: &str, sources: &[String]) -> Result<()> {
    let mut files = Map::new();
    let mut stack = vec![(bundle.to_path_buf(), String::new())];
    while let Some((dir, rel)) = stack.pop() {
        let mut entries: Vec<_> =
            std::fs::read_dir(&dir).with_context(|| dir.display().to_string())?.flatten().collect();
        entries.sort_by_key(|e| e.file_name());
        for e in entries {
            let p = e.path();
            let name = e.file_name().to_string_lossy().into_owned();
            let r = if rel.is_empty() { name } else { format!("{rel}/{name}") };
            if p.is_dir() {
                stack.push((p, r));
                continue;
            }
            let data = std::fs::read(&p).with_context(|| p.display().to_string())?;
            if data.get(..4) != Some(&[0xcf, 0xfa, 0xed, 0xfe]) {
                continue;
            }
            let info = oneios_tweaks::macho::describe(&data)
                .map_err(|e| anyhow!("{}: {e}", p.display()))?
                .into_iter()
                .next()
                .ok_or_else(|| anyhow!("{}: no slice", p.display()))?;
            let mut f = Map::new();
            f.insert("bytes".into(), Value::Number(data.len().into()));
            f.insert("cdhash".into(), Value::String(info.cdhash));
            f.insert("arch".into(), Value::String(info.arch));
            f.insert("page_size".into(), Value::Number(info.page_size.into()));
            f.insert("identifier".into(), Value::String(info.identifier));
            f.insert("minos".into(), info.minos.map(Value::String).unwrap_or(Value::Null));
            files.insert(r, Value::Object(f));
        }
    }
    if files.is_empty() {
        bail!("{}: no Mach-O in the bundle", bundle.display());
    }
    let mut cdhashes: Vec<String> = files
        .values()
        .filter_map(|f| if let Value::Object(m) = f { m.get("cdhash").map(Value::text) } else { None })
        .collect();
    cdhashes.sort();
    let mut pins = Map::new();
    for s in sources {
        match s.split_once('=') {
            Some((name, commit)) => pins.insert(name.into(), Value::String(commit.into())),
            None => pins.insert(s.clone(), Value::String(git_head(&root.join("external").join(s)))),
        };
    }
    let mut r = Map::new();
    r.insert("bundle".into(), Value::String(addon_bundle_name(bundle).to_string() + ".bundle"));
    r.insert("target".into(), Value::String(target.into()));
    r.insert("files".into(), Value::Object(files));
    r.insert("cdhashes".into(), Value::Array(cdhashes.into_iter().map(Value::String).collect()));
    r.insert("sources".into(), Value::Object(pins));
    let text = oneios_json::to_pretty(&Value::Object(r)) + "\n";
    std::fs::write(record, text).with_context(|| record.display().to_string())?;
    println!("metal: {}: the build record of {}", record.display(), bundle.display());
    Ok(())
}

/// The files of a sidecar: (name, mode, the unpacked bytes). The fully validating reader the tests check `gpuaddon` with.
pub use crate::addon::read as read_gpuaddon;

#[cfg(test)]
mod tests {
    use super::*;

    fn hooks_file(target: &str) -> serde_json::Value {
        let path = Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../../../../userland/metal/hooks")
            .join(format!("{}.json", target.replace(' ', "-")));
        serde_json::from_str(&std::fs::read_to_string(&path).unwrap()).unwrap()
    }

    #[test]
    fn each_build_gets_its_own_option_numbers() {
        let text = "a(0x1e702116c + 156 + slide); b(0x1e702116c + 128 + gSlide); c(0x1e702116c + 156 + gSlide); 0x1e702116c + 128)\n";
        // 24A446: the numbers are upstream's, nothing said
        let (same, said) = hook_options(text, &hooks_file("iPhone18,2 24A446")).unwrap();
        assert!(same == text && said.is_empty());
        // 24B156: 128 -> 129, 156 -> 159, in one pass (no number is changed twice)
        let (b, said) = hook_options(text, &hooks_file("iPhone18,2 24B156")).unwrap();
        assert_eq!(b, "a(0x1e702116c + 159 + slide); b(0x1e702116c + 129 + gSlide); c(0x1e702116c + 159 + gSlide); 0x1e702116c + 129)\n");
        assert_eq!(said.len(), 2);
        assert!(said[0].contains("+ 128 -> 0x1e702116c + 129 (2 places): CA_FORCE_FP16_FRAMEBUFFER"), "{said:?}");
        // an option the file does not name, or a named one not in the text: refused
        assert!(hook_options("x(0x1e702116c + 140)", &hooks_file("iPhone18,2 24B156"))
            .unwrap_err()
            .to_string()
            .contains("+ 140, an option the hooks file does not name"));
        assert!(hook_options("x(0x1e702116c + 128)", &hooks_file("iPhone18,2 24B156"))
            .unwrap_err()
            .to_string()
            .contains("no 0x1e702116c + 156 (CA_ALLOW_EDR_MIRRORING)"));
        // no "options": the text as it was
        assert_eq!(hook_options("0x1e702116c + 140", &serde_json::json!({})).unwrap().0, "0x1e702116c + 140");
    }

    #[test]
    fn the_defines_are_the_targets() {
        let a = hook_defines(&hooks_file("iPhone18,2 24A446")).unwrap();
        for line in [
            "#define ONEIOS_HOOKS_TARGET \"iPhone18,2 24A446\"",
            "#define ONEIOS_CA_RENDER_SERVER_START 0x1846dce88ull",
            "#define ONEIOS_CA_DEBUG_OPTIONS 0x1e702516cull",
            "#define ONEIOS_CA_OPTION_CA_FORCE_FP16_FRAMEBUFFER 128",
            "#define ONEIOS_CA_SCALER_TOKEN 0x1e7020ae0ull",
            "#define ONEIOS_CA_SCALER_VALUE 0x1e7020ae8ull",
            "#define ONEIOS_CA_SCALER_CHECKS {0x184548980ull, 0x903156d4u}",
        ] {
            assert!(a.contains(line), "{a}");
        }
        let b = hook_defines(&hooks_file("iPhone18,2 24B156")).unwrap();
        for line in [
            "#define ONEIOS_HOOKS_TARGET \"iPhone18,2 24B156\"",
            "#define ONEIOS_CA_RENDER_SERVER_START 0x1845ce544ull",
            "#define ONEIOS_CA_DEBUG_OPTIONS 0x1edf3e5ccull",
            "#define ONEIOS_CA_OPTION_CA_FORCE_FP16_FRAMEBUFFER 129",
            "#define ONEIOS_CA_OPTION_CA_ALLOW_EDR_MIRRORING 159",
            "#define ONEIOS_CA_SCALER_TOKEN 0x1edf39ea0ull",
            "#define ONEIOS_CA_SCALER_VALUE 0x1edf39ea8ull",
            "#define ONEIOS_CA_SCALER_CHECKS {0x184434d14ull, 0xb034d834u}",
        ] {
            assert!(b.contains(line), "{b}");
        }
        // A hooks file without "scaler" defines 0ull so ScreenRecord.inc skips cleanly
        let minimal = serde_json::json!({"target": "test", "anchor": {"value": "0x180000000"}});
        let m = hook_defines(&minimal).unwrap();
        assert!(
            m.contains("#define ONEIOS_CA_SCALER_TOKEN 0ull\n")
                && m.contains("#define ONEIOS_CA_SCALER_VALUE 0ull\n")
                && !m.contains("ONEIOS_CA_SCALER_CHECKS"),
            "{m}"
        );
        // DisplayWide.inc and ScreenRecord.inc use the defines, and no build's addresses of their own
        let addr_re = regex::Regex::new(r"0x1[0-9a-f]{8}").unwrap();
        let inc = std::fs::read_to_string(
            Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../../userland/metal/DisplayWide.inc"),
        )
        .unwrap();
        let code: String = inc.lines().filter(|l| !l.trim_start().starts_with("//")).collect::<Vec<_>>().join("\n");
        assert!(
            code.contains("ONEIOS_CA_DEBUG_OPTIONS + ONEIOS_CA_OPTION_CA_FORCE_FP16_FRAMEBUFFER + slide")
                && code.contains("- ONEIOS_CA_RENDER_SERVER_START;")
        );
        assert!(addr_re.find(&code).is_none(), "an address in DisplayWide.inc's code");
        let sr = std::fs::read_to_string(
            Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../../userland/metal/ScreenRecord.inc"),
        )
        .unwrap();
        let sr_code: String = sr.lines().filter(|l| !l.trim_start().starts_with("//")).collect::<Vec<_>>().join("\n");
        assert!(
            sr_code.contains("ONEIOS_CA_SCALER_TOKEN")
                && sr_code.contains("ONEIOS_CA_SCALER_VALUE")
                && sr_code.contains("ONEIOS_CA_SCALER_CHECKS")
        );
        assert!(
            sr_code.contains("(token & 3) != 2"),
            "ScreenRecord.inc must treat arm64 libdispatch generation tokens as done"
        );
        assert!(addr_re.find(&sr_code).is_none(), "an address in ScreenRecord.inc's code");
    }

    /// Both hooks files against the plug-in of the pinned NativeMetal (when external/ has it): every address and option
    /// the arm64e code uses is named, and what stage_edit makes of it holds only the target's.
    #[test]
    fn both_hooks_files_fit_the_pinned_plugin() {
        let upstream =
            Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../../external/NativeMetal/NativeAdrenoMetalPlugin.mm");
        let Ok(text) = std::fs::read_to_string(&upstream) else {
            eprintln!("skipped: no {} (scripts/setup/get-references.sh NativeMetal)", upstream.display());
            return;
        };
        for target in ["iPhone18,2 24A446", "iPhone18,2 24B156", "iPhone18,2 24C69", "iPhone19,4 24C69"] {
            let hooks = hooks_file(target);
            let (mut t, _) = hook_options(&text, &hooks).unwrap();
            let mut items = vec![hooks["anchor"].clone()];
            items.extend(hooks["replace"].as_array().unwrap().iter().cloned());
            for item in &items {
                let (new, n) = replace_address(&t, item["upstream"].as_str().unwrap(), item["value"].as_str().unwrap());
                assert!(n > 0, "{target}: no {}", item["upstream"]);
                t = new;
            }
            assert!(t.contains(&format!("{} + slide", hooks["branch"]["address"].as_str().unwrap())), "{target}");
            if !target.ends_with("24A446") {
                for gone in [
                    "0x1846dce88",
                    "0x184461928",
                    "0x184461838",
                    "0x1e7021014",
                    "0x1e7021104",
                    "0x1e702116c",
                    "0x1e701bdd9",
                    "0x1e7020780",
                    "0x1e9021680",
                ] {
                    assert!(!t.contains(gone), "{target}: {gone} is still there");
                }
                let base = hooks["replace"][2]["value"].as_str().unwrap();
                assert!(t.contains(&format!("{base} + 159 + slide")) && t.contains(&format!("{base} + 129 + gSlide")), "{target}");
            }
        }
    }

    #[test]
    fn addresses_not_followed_by_a_hex_digit() {
        let (t, n) = replace_address("a 0x1e7021014; b 0x1e70210145 c 0x1e7021014)", "0x1e7021014", "0x1e7025014");
        assert_eq!(t, "a 0x1e7025014; b 0x1e70210145 c 0x1e7025014)");
        assert_eq!(n, 2);
        assert_eq!(replace_address("none", "0x1", "0x2"), ("none".into(), 0));
        assert_eq!(replace_address("0x1", "0x1", "0x2"), ("0x2".into(), 1));
    }

    #[test]
    fn a_sidecar_reads_back() {
        let dir = std::env::temp_dir().join(format!("oneios-ios-addon-{}", std::process::id()));
        let b = dir.join("B.bundle");
        std::fs::create_dir_all(b.join("sub")).unwrap();
        std::fs::write(b.join("Info.plist"), b"<plist/>").unwrap();
        std::fs::write(b.join("bin"), vec![7u8; 100_000]).unwrap();
        std::fs::write(b.join("sub/x"), b"x").unwrap();
        use std::os::unix::fs::PermissionsExt;
        std::fs::set_permissions(b.join("bin"), std::fs::Permissions::from_mode(0o755)).unwrap();
        let out = dir.join("a.gpuaddon");
        gpuaddon(&b, &out, None).unwrap();
        let blob = std::fs::read(&out).unwrap();
        let files = read_gpuaddon(&blob).unwrap();
        let names: Vec<(&str, u32, usize)> = files.iter().map(|(n, m, d)| (n.as_str(), *m, d.len())).collect();
        assert_eq!(
            names,
            vec![
                ("addons/NativeAdrenoMetal.bundle/Info.plist", 0o644, 8),
                ("addons/NativeAdrenoMetal.bundle/bin", 0o755, 100_000),
                ("addons/NativeAdrenoMetal.bundle/sub/x", 0o644, 1),
                ("addons/NativeAdrenoMetal.publish", 0o644, 2),
            ]
        );
        assert_eq!(files[1].2, vec![7u8; 100_000]);
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn the_a56_gl_bundle_goes_beside_the_metal_plugin() {
        // userland/metal-amd/gl's OneiOSRadeonGL.bundle (docs/a56-gpu.md 4a): its own name under addons/, after the Metal
        // plug-in and its .publish marker, with no marker of its own (xnuhost's gl_in_addon looks for its executable)
        let dir = std::env::temp_dir().join(format!("oneios-ios-addon-a56gl-{}", std::process::id()));
        let (m, g) = (dir.join("OneiOSRadeonMetal.bundle"), dir.join("OneiOSRadeonGL.bundle"));
        for (b, exe) in [(&m, "OneiOSRadeonMetal"), (&g, "OneiOSRadeonGL")] {
            std::fs::create_dir_all(b).unwrap();
            std::fs::write(b.join("Info.plist"), b"<plist/>").unwrap();
            std::fs::write(b.join(exe), b"mach-o").unwrap();
            std::fs::write(b.join("oneios-target"), b"iPhone10,3 20F66\n").unwrap();
        }
        let out = dir.join("a.gpuaddon");
        gpuaddon(&m, &out, Some(&g)).unwrap();
        let names: Vec<String> =
            read_gpuaddon(&std::fs::read(&out).unwrap()).unwrap().into_iter().map(|f| f.0).collect();
        assert_eq!(
            names,
            vec![
                "addons/OneiOSRadeonMetal.bundle/Info.plist",
                "addons/OneiOSRadeonMetal.bundle/OneiOSRadeonMetal",
                "addons/OneiOSRadeonMetal.bundle/oneios-target",
                "addons/OneiOSRadeonMetal.publish",
                "addons/OneiOSRadeonGL.bundle/Info.plist",
                "addons/OneiOSRadeonGL.bundle/OneiOSRadeonGL",
                "addons/OneiOSRadeonGL.bundle/oneios-target",
            ]
        );
        // the same through `ios addon --gl`; a folder of another name is refused as --gl, the GL bundle as the Metal one
        addon(&dir.join("b.gpuaddon"), Some(&m), None, Some(&g)).unwrap();
        assert_eq!(read_gpuaddon(&std::fs::read(dir.join("b.gpuaddon")).unwrap()).unwrap().len(), 7);
        assert!(gpuaddon(&m, &out, Some(&m)).is_err());
        assert!(gpuaddon(&g, &out, None).is_err());
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn the_a56_bundle_keeps_its_name_in_the_sidecar() {
        // userland/metal-amd's OneiOSRadeonMetal.bundle: its own name under addons/ and its own .publish marker
        let dir = std::env::temp_dir().join(format!("oneios-ios-addon-a56-{}", std::process::id()));
        let b = dir.join("OneiOSRadeonMetal.bundle");
        std::fs::create_dir_all(&b).unwrap();
        std::fs::write(b.join("Info.plist"), b"<plist/>").unwrap();
        std::fs::write(b.join("OneiOSRadeonMetal"), b"mach-o").unwrap();
        let out = dir.join("a.gpuaddon");
        gpuaddon(&b, &out, None).unwrap();
        let files = read_gpuaddon(&std::fs::read(&out).unwrap()).unwrap();
        let names: Vec<&str> = files.iter().map(|(n, _, _)| n.as_str()).collect();
        assert_eq!(
            names,
            vec![
                "addons/OneiOSRadeonMetal.bundle/Info.plist",
                "addons/OneiOSRadeonMetal.bundle/OneiOSRadeonMetal",
                "addons/OneiOSRadeonMetal.publish",
            ]
        );
        // any other folder name is the Adreno plug-in, as before
        assert_eq!(addon_bundle_name(Path::new("out/userland-rt/NativeAdrenoMetal.bundle")), "NativeAdrenoMetal");
        assert_eq!(addon_bundle_name(Path::new("x/OneiOSRadeonMetalX.bundle")), "NativeAdrenoMetal");
        std::fs::remove_dir_all(&dir).unwrap();
    }

    /// The render encoder's barriers: render targets alone go to nmb_encoder_texture_barrier (weak, the full barrier where
    /// the bridge has none), an empty scope to none, any other scope and the resource form to the full one; the encode
    /// thread's fixed priority only with the debug file.
    fn check_barrier_and_priority(text: &str) {
        assert_eq!(
            text.matches("extern \"C\" bool nmb_encoder_texture_barrier(NmbEncoder *) __attribute__((weak));").count(),
            1
        );
        assert!(
            text.contains("return nmb_encoder_texture_barrier?nmb_encoder_texture_barrier:nmb_encoder_memory_barrier;")
        );
        // the texture barrier is declared after the memory barrier it falls back to
        assert!(
            text.find("extern \"C\" bool nmb_encoder_memory_barrier(").unwrap()
                < text.find("extern \"C\" bool nmb_encoder_texture_barrier(").unwrap()
        );
        assert!(text.contains("- (void)textureBarrier {bool (*f)(NmbEncoder *)=nbRenderTargetBarrier();if(f)ENCODE([self check:f(self.handle) what:\"textureBarrier\"]);}"));
        let scope = text
            .lines()
            .find(|l| l.starts_with("- (void)memoryBarrierWithScope:(MTLBarrierScope)s afterStages:"))
            .unwrap();
        let (empty, rt, full) = (
            scope.find("if(!s)return;").unwrap(),
            scope.find("if((s&~(MTLBarrierScope)4)==0){").unwrap(),
            scope.find("nmb_encoder_memory_barrier(self.handle)").unwrap(),
        );
        assert!(empty < rt && rt < full, "{scope}");
        assert!(scope[rt..full].contains("nbRenderTargetBarrier()") && scope[rt..full].contains("return;}"), "{scope}");
        let resources =
            text.lines().find(|l| l.contains("memoryBarrierWithResources:") && l.contains("afterStages:")).unwrap();
        assert!(
            resources.contains("nmb_encoder_memory_barrier(self.handle)") && !resources.contains("texture_barrier")
        );
        // the compute encoder's stay the full barrier
        assert!(text.contains(
            "- (void)memoryBarrierWithScope:(MTLBarrierScope)s {(void)s;if(nmb_encoder_memory_barrier)ENCODE("
        ));
        assert!(!text.contains("|| isRenderServer();"));
        assert!(text.contains(" return access(\"/private/var/ngpu/debug/encode-priority\",F_OK)==0;\n}\n"));
        assert!(text.contains(" if(access(\"/private/var/ngpu/debug/no-encode-priority\",F_OK)==0)return false;\n"));
    }

    #[test]
    fn render_target_barriers_and_encode_priority() {
        let dir = std::env::temp_dir().join(format!("oneios-ios-barrier-{}", std::process::id()));
        std::fs::create_dir_all(dir.join("d")).unwrap();
        let edits = frontend_camera_edits();
        let stand_in: String = edits.iter().map(|(old, _, _)| format!("{old}\n/* between */\n")).collect();
        std::fs::write(dir.join("d/F.mm"), &stand_in).unwrap();
        edit(&dir, "d/F.mm", &edits).unwrap();
        check_barrier_and_priority(&std::fs::read_to_string(dir.join("d/F.mm")).unwrap());
        std::fs::remove_dir_all(&dir).unwrap();
    }

    /// Every frontend edit against the pinned NativeMetal's NativeBridgeMetalFrontend.mm (when external/ has it), as
    /// stage_edit makes them: the supportsFamily: block out, then each anchor found exactly once, in order.
    #[test]
    fn the_frontend_edits_fit_the_pinned_frontend() {
        let upstream =
            Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../../external/NativeMetal/NativeBridgeMetalFrontend.mm");
        let Ok(text) = std::fs::read_to_string(&upstream) else {
            eprintln!("skipped: no {} (scripts/setup/get-references.sh NativeMetal)", upstream.display());
            return;
        };
        let (begin, end) =
            ("static BOOL (*gFamilyAnswer)(id,SEL,NSInteger);\n", "static void installAnswers(Class cls) {\n");
        let (b, e) = (text.find(begin).unwrap(), text.find(end).unwrap());
        let dir = std::env::temp_dir().join(format!("oneios-ios-frontend-pin-{}", std::process::id()));
        std::fs::create_dir_all(dir.join("d")).unwrap();
        std::fs::write(dir.join("d/F.mm"), format!("{}{}", &text[..b], &text[e..])).unwrap();
        edit(&dir, "d/F.mm", &frontend_camera_edits()).unwrap();
        check_barrier_and_priority(&std::fs::read_to_string(dir.join("d/F.mm")).unwrap());
        // Also verify client_cache_edits and pool_row_edits against the pinned NativeAdrenoMetalPlugin.mm.
        let plugin =
            Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../../external/NativeMetal/NativeAdrenoMetalPlugin.mm");
        if let Ok(ptext) = std::fs::read_to_string(&plugin) {
            std::fs::write(dir.join("d/P.mm"), &ptext).unwrap();
            edit(&dir, "d/P.mm", &pool_row_edits()).unwrap();
            edit(&dir, "d/P.mm", &client_cache_edits()).unwrap();
            let patched = std::fs::read_to_string(dir.join("d/P.mm")).unwrap();
            assert!(patched.contains("clientPersistentCache(candidates[1], candidates[2]"));
            assert!(patched.contains("if (!device && !usable) {"));
            // ShaderCacheRow.inc's start is declared once and called in the render server's path and a client's.
            assert_eq!(patched.matches("asoft_shcache_row_start(").count(), 3, "one declaration, two calls");
            assert!(patched.contains("        asoft_shcache_row_start(gpu->port);\n"));
            assert!(patched.contains("        asoft_shcache_row_start(port);\n"));
        }
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn mesa_cross_compile_args_get_darwin_c_source() {
        // the upstream line as Droid-VM-UniXNU's build-turnip-darwin.py has it
        let dir = std::env::temp_dir().join(format!("oneios-ios-turnip-{}", std::process::id()));
        std::fs::create_dir_all(dir.join("s")).unwrap();
        let line = "        ''.join('%s = %r\\n' % (k, flags) for k in ('c_args', 'cpp_args', 'objc_args', 'c_link_args', 'cpp_link_args',\n";
        std::fs::write(dir.join("s/t.py"), line).unwrap();
        edit(&dir, "s/t.py", &[(TURNIP_CROSS_ARGS, TURNIP_CROSS_ARGS_DARWIN.into(), TURNIP_CROSS_ARGS_WHY)]).unwrap();
        let text = std::fs::read_to_string(dir.join("s/t.py")).unwrap();
        assert!(text.contains("(k, flags + ([] if 'link' in k else ['-D_DARWIN_C_SOURCE'])) for k in ('c_args',"));
        assert!(text.ends_with("'cpp_link_args',\n"));
        // a second stage of the same copy finds no upstream line: refused, as every other edit
        assert!(edit(&dir, "s/t.py", &[(TURNIP_CROSS_ARGS, TURNIP_CROSS_ARGS_DARWIN.into(), TURNIP_CROSS_ARGS_WHY)])
            .is_err());
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn the_camera_edits_apply_once_each() {
        let dir = std::env::temp_dir().join(format!("oneios-ios-frontend-{}", std::process::id()));
        std::fs::create_dir_all(dir.join("d")).unwrap();
        let edits = frontend_camera_edits();
        let stand_in: String = edits.iter().map(|(old, _, _)| format!("{old}\n/* between */\n")).collect();
        std::fs::write(dir.join("d/F.mm"), &stand_in).unwrap();
        edit(&dir, "d/F.mm", &edits).unwrap();
        let text = std::fs::read_to_string(dir.join("d/F.mm")).unwrap();
        assert_eq!(text.matches("static uint64_t nbKnownOptions(uint64_t raw,const char *what) {").count(), 1);
        assert_eq!(text.matches("nbKnownOptions(").count(), 8);
        assert!(
            text.contains("pipelineLibrary:(id)library\n                                 error:(NSError **)error {")
        );
        assert!(text.contains("heap.options=(MTLResourceOptions)heapOptions;"));
        // NativeMetal 3c46b5e: the rebuilt function is declared before the retry's block, not inside it
        assert!(text.contains(
            " NBFunction *rebuilt=nil;\n if(!handle) {\n  rebuilt=zeroRestFunction((NBFunction *)d.computeFunction);\n"
        ));
        assert!(!text.contains("  NBFunction *rebuilt=zeroRestFunction((NBFunction *)d.computeFunction);"));
        assert!(text.contains("static dispatch_source_t timer=dispatch_source_create("));
        assert!(text.contains("- (BOOL)isCompressed {"));
        assert!(text.contains("- (id)returnType {return nil;}"));
        assert!(text.contains("- (NSArray *)arguments {return @[];}"));
        assert!(text.contains("- (uint64_t)globalTraceObjectID {"));
        assert!(text.contains("- (void)__waitUntilCompletedAsync:(MTLCommandBufferHandler)block {"));
        assert!(text.contains("sel_registerName(\"iosurfaceTextureAlignmentBytes\")"));
        assert!(text.contains("if(surfaceUseByCommand(surface))"));
        assert!(text.contains("if(!tQuietProblems)"));
        assert!(text.contains("nbRegionRows(_descriptor.format,r.size.height)"));
        assert!(text.contains("nmb_texture_new_swizzle("));
        assert!(text.contains("nmb_texture_new_on_buffer_swizzle("));
        assert!(text.contains("nmb_texture_new_on_surface_swizzle("));
        assert!(text.contains("nmb_heap_new_texture_swizzle("));
        assert!(text.contains("@property(nonatomic,copy) NSString *sourceName;"));
        assert!(text.contains("prewarm2.log"));
        assert!(text.contains("std::vector<FunctionCache> functions(loaded.size())"));
        assert!(text.contains("if(function && cached<maxFunctions)"));
        assert!(text.contains("resolve(i,p.vertex,p.vertexConstants,vc)"));
        assert!(text.contains("resolve(i,p.fragment,p.fragmentConstants,fc)"));
        assert!(text.contains("native-metal: prewarm functions:"));

        assert!(text.contains("getenv(\"ONEIOS_PREWARM\");return v && !strcmp(v,\"1\")"));
        assert!(text.contains("getenv(\"ONEIOS_PREWARM_ARCHIVE\");return v && !strcmp(v,\"1\")"));
        assert!(text.contains("native-metal: shader cache (%s):"));
        assert!(!text.contains("class_getInstanceSize(base)!=536"));
        // client_cache_edits apply cleanly to a stand-in plugin
        let c_edits = client_cache_edits();
        let c_stand_in: String = c_edits.iter().map(|(old, _, _)| format!("{old}\n/* between */\n")).collect();
        std::fs::write(dir.join("d/P.mm"), &c_stand_in).unwrap();
        edit(&dir, "d/P.mm", &c_edits).unwrap();
        let c_text = std::fs::read_to_string(dir.join("d/P.mm")).unwrap();
        assert!(c_text.contains("clientPersistentCache(candidates[1], candidates[2]"));
        assert!(c_text.contains("static const unsigned order[] = {2, 0, 1};"));
        assert!(c_text.contains("ONEIOS_CLIENT_CACHE"));
        // PrimeShaders.h edits apply once cleanly.
        let prime_edits = prime_shaders_edits();
        let prime_stand_in: String = prime_edits.iter().map(|(old, _, _)| format!("{old}\n/* between */\n")).collect();
        std::fs::write(dir.join("d/P.h"), &prime_stand_in).unwrap();
        edit(&dir, "d/P.h", &prime_edits).unwrap();
        let prime_text = std::fs::read_to_string(dir.join("d/P.h")).unwrap();
        assert!(prime_text.contains("#include \"OneiOSTurnipBuild.h\""));
        assert!(prime_text.contains("ONEIOS_TURNIP_BUILD"));
        assert!(prime_text.contains("MH_MAGIC_64"));
        assert!(prime_text.contains("hasPrefix:@\"tile_\""));
        // a frontend that no longer has an anchor is refused, not built without the fix
        std::fs::write(dir.join("d/F.mm"), "nothing").unwrap();
        assert!(edit(&dir, "d/F.mm", &edits).is_err());
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn an_addon_holds_the_camera_plugin_and_the_metal_bundle() {
        let dir = std::env::temp_dir().join(format!("oneios-ios-addon2-{}", std::process::id()));
        let (b, cam) = (dir.join("B.bundle"), dir.join("camera"));
        std::fs::create_dir_all(&b).unwrap();
        std::fs::create_dir_all(&cam).unwrap();
        std::fs::write(b.join("Info.plist"), b"<plist/>").unwrap();
        std::fs::write(cam.join("H9ISP.mediacapture"), b"not a Mach-O").unwrap();
        // the camera plug-in alone: one file under camera/, no Metal file (hosted 0090 keeps the seed's Metal plug-in)
        let out = dir.join("c.gpuaddon");
        addon(&out, None, Some(&cam), None).unwrap();
        let files = read_gpuaddon(&std::fs::read(&out).unwrap()).unwrap();
        assert_eq!(
            files.iter().map(|f| (f.0.as_str(), f.1)).collect::<Vec<_>>(),
            vec![("camera/MediaCapture/H9ISP.mediacapture", 0o644)]
        );
        assert_eq!(files[0].2, b"not a Mach-O");
        // no Mach-O in it: an empty CDHash list
        assert_eq!(std::fs::read_to_string(dir.join("c.gpuaddon.cdhashes")).unwrap(), "");
        // both: the Metal files first (as `ios gpuaddon` writes them), then the camera's; the file itself is taken too
        let both = dir.join("b.gpuaddon");
        addon(&both, Some(&b), Some(&cam.join("H9ISP.mediacapture")), None).unwrap();
        let names: Vec<String> =
            read_gpuaddon(&std::fs::read(&both).unwrap()).unwrap().into_iter().map(|f| f.0).collect();
        assert_eq!(
            names,
            [
                "addons/NativeAdrenoMetal.bundle/Info.plist",
                "addons/NativeAdrenoMetal.publish",
                "camera/MediaCapture/H9ISP.mediacapture"
            ]
        );
        // the Metal part is byte for byte `ios gpuaddon`'s
        let metal = dir.join("m.gpuaddon");
        gpuaddon(&b, &metal, None).unwrap();
        addon(&dir.join("m2.gpuaddon"), Some(&b), None, None).unwrap();
        assert_eq!(std::fs::read(&metal).unwrap(), std::fs::read(dir.join("m2.gpuaddon")).unwrap());
        // refusals: nothing asked for, a file of another name
        assert!(addon(&dir.join("x"), None, None, None).is_err());
        std::fs::write(dir.join("other.dylib"), b"x").unwrap();
        assert!(addon(&dir.join("x"), None, Some(&dir.join("other.dylib")), None).is_err());
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn addon_with_compat_packs_dylibs_and_writes_cdhashes() {
        use sha2::Digest;
        let dir = std::env::temp_dir().join(format!("oneios-ios-addon-compat-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let compat = dir.join("compat");
        std::fs::create_dir_all(&compat).unwrap();

        let make_signed = |ident: &str| -> Vec<u8> {
            let payload = ident.as_bytes();
            let mut ident_z = ident.as_bytes().to_vec();
            ident_z.push(0);
            let hash_offset = 44 + ident_z.len() as u32;
            let code_hash = sha2::Sha256::digest(payload).to_vec();
            let mut fields = Vec::new();
            for value in [0x20400u32, 0x2, hash_offset, 44, 0, 1, payload.len() as u32] {
                fields.extend_from_slice(&value.to_be_bytes());
            }
            fields.extend_from_slice(&[32, 2, 0, 12]);
            fields.extend_from_slice(&0u32.to_be_bytes());
            let mut directory = vec![0xFADE0C02u32.to_be_bytes().as_slice()].concat();
            directory.extend_from_slice(&((8 + fields.len() + ident_z.len() + code_hash.len()) as u32).to_be_bytes());
            directory.extend_from_slice(&fields);
            directory.extend_from_slice(&ident_z);
            directory.extend_from_slice(&code_hash);
            let mut signature = Vec::new();
            for value in [0xFADE0CC0u32, 20 + directory.len() as u32, 1, 0, 20] {
                signature.extend_from_slice(&value.to_be_bytes());
            }
            signature.extend_from_slice(&directory);
            let build: Vec<u8> =
                [0x32u32, 24, 2, 27 << 16, 27 << 16, 0].into_iter().flat_map(u32::to_le_bytes).collect();
            let commands_size = build.len() as u32 + 16;
            let signature_offset = 32 + commands_size + payload.len() as u32;
            let mut data = Vec::new();
            for value in [0xFEEDFACFu32, 0x0100000C, 0x8000_0002u32, 6, 2, commands_size, 0, 0] {
                data.extend_from_slice(&value.to_le_bytes());
            }
            data.extend_from_slice(&build);
            for value in [0x1Du32, 16, signature_offset, signature.len() as u32] {
                data.extend_from_slice(&value.to_le_bytes());
            }
            data.extend_from_slice(payload);
            data.extend_from_slice(&signature);
            data
        };

        let mut expected_hashes = String::new();
        for (name, id) in [
            ("liboneios-appleid.dylib", "org.oneios.compat.appleid"),
            ("liboneios-activation.dylib", "org.oneios.compat.activation"),
            ("liboneios-location.dylib", "org.oneios.compat.location"),
        ] {
            let bytes = make_signed(id);
            let cd = oneios_tweaks::macho::describe(&bytes).unwrap()[0].cdhash.clone();
            expected_hashes.push_str(&format!("{cd} addons/{name}\n"));
            std::fs::write(compat.join(name), bytes).unwrap();
        }

        let out = dir.join("compat.gpuaddon");
        addon_with(&out, None, None, None, Some(&compat), None, false, None).unwrap();
        let files = read_gpuaddon(&std::fs::read(&out).unwrap()).unwrap();
        assert_eq!(
            files.iter().map(|(n, m, _)| (n.as_str(), *m)).collect::<Vec<_>>(),
            vec![
                ("addons/liboneios-appleid.dylib", 0o755),
                ("addons/liboneios-activation.dylib", 0o755),
                ("addons/liboneios-location.dylib", 0o755),
            ]
        );
        assert_eq!(std::fs::read_to_string(dir.join("compat.gpuaddon.cdhashes")).unwrap(), expected_hashes);

        // Unsigned compat dylib is refused
        std::fs::write(compat.join("liboneios-activation.dylib"), b"unsigned").unwrap();
        assert!(addon_with(&dir.join("bad1.gpuaddon"), None, None, None, Some(&compat), None, false, None).is_err());

        // Missing compat dylib is refused
        std::fs::remove_file(compat.join("liboneios-activation.dylib")).unwrap();
        assert!(addon_with(&dir.join("bad2.gpuaddon"), None, None, None, Some(&compat), None, false, None).is_err());

        std::fs::remove_dir_all(&dir).unwrap();
    }
}

/// The command pool row (userland/metal/CommandPoolRow.inc, appended by build.sh after this edit): its start declared
/// near the top of the plug-in and called where a process gets its device, the render server's path and a client's
/// (docs/gpu.md, "Who keeps a blob").
fn pool_row_edits() -> Vec<(&'static str, String, &'static str)> {
    vec![
        (
            "static unsigned gClientPort;\n",
            concat!(
                "static unsigned gClientPort;\nextern \"C\" void oneios_gpu_pool_row_start(unsigned port);   // CommandPoolRow.inc (OneiOS)\n",
                "extern \"C\" void asoft_shcache_row_start(unsigned port);   // ShaderCacheRow.inc (ASoftware)\n"
            )
            .into(),
            "declare the command pool row's and the shader cache row's starts (CommandPoolRow.inc, ShaderCacheRow.inc)",
        ),
        (
            "        gpu->mark(0x6802);\n        startMemoryWriter();\n",
            "        gpu->mark(0x6802);\n        startMemoryWriter();\n        oneios_gpu_pool_row_start(gpu->port);\n        asoft_shcache_row_start(gpu->port);\n".into(),
            "the render server's command pool row and shader cache row",
        ),
        (
            "        startPassReporter(port);\n        startMemoryWriter();\n",
            "        startPassReporter(port);\n        startMemoryWriter();\n        oneios_gpu_pool_row_start(port);\n        asoft_shcache_row_start(port);\n".into(),
            "a client's command pool row and shader cache row",
        ),
    ]
}

/// Persistent shader-cache directory fallback for clients whose confstr temp directory is emptied at boot
/// (`/var/mobile/tmp`, `/var/tmp`, `/tmp`) or empty/unwritable in a sandbox (`$HOME/Library/Caches/<app>/m2v`;
/// ported from YumikoHayamato/OneiOS 5da0d970 `0008`). `ONEIOS_CLIENT_CACHE=temp` (`oneios-client-cache=temp`)
/// disables it. Keeps `candidates[0]` (user cache) and `candidates[1]` (user temp) intact so upstream's
/// `build-adreno-metal-plugin.py` fallback check stays unchanged.
fn client_cache_edits() -> Vec<(&'static str, String, &'static str)> {
    vec![
        (
            "static id clientDevice(unsigned port) {\n",
            concat!(
                "// OneiOS (oneios-tool ios metal-stage-edit): persistent $HOME/Library/Caches/<app>/m2v fallback for\n",
                "// clients whose confstr temp dir is emptied at boot by dirs_cleaner or empty/unwritable in a sandbox.\n",
                "static size_t clientTempEmptiedAtBoot(const char *dir) {\n",
                "    static const char *const emptied[] = {\"/private/var/mobile/tmp/\", \"/var/mobile/tmp/\", \"/private/var/tmp/\", \"/var/tmp/\", \"/private/tmp/\", \"/tmp/\"};\n",
                "    for (const char *prefix : emptied)\n",
                "        if (!strncmp(dir, prefix, strlen(prefix))) return strlen(prefix);\n",
                "    return 0;\n",
                "}\n",
                "static bool clientCacheName(const char *name) {\n",
                "    if (!name[0] || !strcmp(name, \".\") || !strcmp(name, \"..\")) return false;\n",
                "    for (const char *c = name; *c; ++c)\n",
                "        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '_' || *c == '-')) return false;\n",
                "    return true;\n",
                "}\n",
                "static void clientPersistentCache(const char *temp, char *out, size_t size) {\n",
                "    out[0] = 0;\n",
                "    if (const char *mode = getenv(\"ONEIOS_CLIENT_CACHE\"); mode && !strcmp(mode, \"temp\")) return;\n",
                "    const size_t prefix = temp[0] ? clientTempEmptiedAtBoot(temp) : 0;\n",
                "    if (temp[0] && !prefix && access(temp, W_OK) == 0) return;\n",
                "    const char *home = getenv(\"HOME\");\n",
                "    if (!home || home[0] != '/')\n",
                "        if (const passwd *user = getpwuid(getuid()); user && user->pw_dir) home = user->pw_dir;\n",
                "    if (!home || home[0] != '/' || clientTempEmptiedAtBoot(home) || !strncmp(home, \"/var/empty\", 10) || !strncmp(home, \"/private/var/empty\", 18)) return;\n",
                "    char name[128] = {};\n",
                "    if (prefix) {\n",
                "        strlcpy(name, temp + prefix, sizeof name);\n",
                "        name[strcspn(name, \"/\")] = 0;\n",
                "    }\n",
                "    if (!clientCacheName(name)) {\n",
                "        name[0] = 0;\n",
                "        if (CFBundleRef bundle = CFBundleGetMainBundle())\n",
                "            if (CFStringRef identifier = CFBundleGetIdentifier(bundle)) CFStringGetCString(identifier, name, sizeof name, kCFStringEncodingUTF8);\n",
                "        if (!clientCacheName(name)) strlcpy(name, getprogname(), sizeof name);\n",
                "        if (!clientCacheName(name)) return;\n",
                "    }\n",
                "    char caches[512];\n",
                "    snprintf(caches, sizeof caches, \"%s/Library/Caches\", home);\n",
                "    struct stat st = {};\n",
                "    if (stat(caches, &st) != 0 || !S_ISDIR(st.st_mode)) return;\n",
                "    char folder[512];\n",
                "    if ((size_t)snprintf(folder, sizeof folder, \"%s/%s\", caches, name) >= sizeof folder - 8) return;\n",
                "    mkdir(folder, 0700);\n",
                "    if (access(folder, W_OK) != 0) return;\n",
                "    if (strlcpy(out, folder, size) >= size - 1) {out[0] = 0; return;}\n",
                "    strlcat(out, \"/\", size);\n",
                "}\n",
                "static id clientDevice(unsigned port) {\n"
            )
            .into(),
            "add clientPersistentCache helper for $HOME/Library/Caches/<app>/m2v",
        ),
        (
            concat!(
                "    char candidates[2][512] = {};\n",
                "    if (!confstr(_CS_DARWIN_USER_CACHE_DIR, candidates[0], sizeof candidates[0] - 16)) candidates[0][0] = 0;\n",
                "    if (!confstr(_CS_DARWIN_USER_TEMP_DIR, candidates[1], sizeof candidates[1] - 16)) candidates[1][0] = 0;\n",
                "    id device = nil;\n",
                "    const char *lastError = \"\";\n",
                "    unsigned usable = 0;\n",
                "    for (unsigned i = 0; i < 2 && !device; ++i) {\n",
                "        if (!candidates[i][0]) continue;\n",
                "        strlcat(candidates[i], \"m2v\", sizeof candidates[i]);\n",
                "        mkdir(candidates[i], 0700);\n",
                "        if (access(candidates[i], W_OK) != 0) continue;\n",
                "        ++usable;\n",
                "        @try {\n",
                "            device = native_bridge_metal_open(turnip, candidates[i], registryID, nullptr);\n",
                "        } @catch (NSException *exception) {\n",
                "            device = nil;\n",
                "            lastError = \"exception\";\n",
                "        }\n",
                "        if (!device && !lastError[0]) lastError = nmb_last_error();\n",
                "    }\n"
            ),
            concat!(
                "    char candidates[3][512] = {};\n",
                "    if (!confstr(_CS_DARWIN_USER_CACHE_DIR, candidates[0], sizeof candidates[0] - 16)) candidates[0][0] = 0;\n",
                "    if (!confstr(_CS_DARWIN_USER_TEMP_DIR, candidates[1], sizeof candidates[1] - 16)) candidates[1][0] = 0;\n",
                "    clientPersistentCache(candidates[1], candidates[2], sizeof candidates[2] - 16);\n",
                "    id device = nil;\n",
                "    const char *lastError = \"\";\n",
                "    unsigned usable = 0;\n",
                "    static const unsigned order[] = {2, 0, 1};\n",
                "    for (unsigned i : order) {\n",
                "        if (device) break;\n",
                "        if (!candidates[i][0]) continue;\n",
                "        strlcat(candidates[i], \"m2v\", sizeof candidates[i]);\n",
                "        mkdir(candidates[i], 0700);\n",
                "        if (access(candidates[i], W_OK) != 0) continue;\n",
                "        ++usable;\n",
                "        @try {\n",
                "            device = native_bridge_metal_open(turnip, candidates[i], registryID, nullptr);\n",
                "        } @catch (NSException *exception) {\n",
                "            device = nil;\n",
                "            lastError = \"exception\";\n",
                "        }\n",
                "        if (!device && !lastError[0]) lastError = nmb_last_error();\n",
                "        if (device && i == 2)\n",
                "            if (Gpu *gpu = makeGpu(port)) {\n",
                "                char text[64];\n",
                "                const char *shown = strstr(candidates[i], \"/Library/Caches/\");\n",
                "                snprintf(text, sizeof text, \"cache %.56s\", shown ? shown + 1 : candidates[i]);\n",
                "                streamText(*gpu, text);\n",
                "                delete gpu;\n",
                "            }\n",
                "    }\n"
            )
            .into(),
            "clientDevice tries persistent $HOME/Library/Caches/<app>/m2v before emptied/unwritable temp dirs",
        ),
    ]
}
