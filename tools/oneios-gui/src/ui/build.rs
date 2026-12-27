//! Build: each target as one 40 pt row (`home.rs` `list_row` grammar) with its input, its last
//! status and a Build button, plus the fast host tests (never QEMU). Output streams into the
//! console drawer.

use rune::{El, ScrollSpec, col, el, row, text};
use rune_kit::ButtonVariant;
use rune_theme_opencode::icons as ic;

use crate::commands;
use crate::ui::console::status_badge;
use crate::ui::pal::{Pal, UI_MED, UI_SMALL};
use crate::ui::widgets::{bar, btn, crumbs, field, section};
use crate::ui::{BuildTarget, RunStatus, Studio, Tab};

pub fn page(s: &Studio, p: &Pal) -> El {
    let running = s.build.status == RunStatus::Running;
    let end = running.then(|| {
        btn(p, "build-stop", "Stop build", ButtonVariant::Danger, Some(&ic::STOP))
            .on_press(|s: &mut Studio| s.cancel(crate::ui::ConsoleId::Build))
    });
    let content = col()
        .key("build-content")
        .w_full()
        .max_w(1056.0)
        .px(24.0)
        .pt(8.0)
        .pb(32.0)
        .gap(28.0)
        .child(targets(s, p))
        .child(tests(s, p));
    col().key("build").w_full().h_full().child(bar("build-bar", crumbs(p, &["OneiOS", Tab::Build.title()]), end)).child(
        col()
            .key("build-scroll")
            .w_full()
            .grow(1.0)
            .min_h(0.0)
            .scroll(ScrollSpec::default())
            .child(col().w_full().items_center().child(content)),
    )
}

#[allow(clippy::too_many_arguments)]
fn target_row(
    s: &Studio,
    p: &Pal,
    key: &str,
    title: &str,
    sub: &str,
    input: Option<El>,
    target: BuildTarget,
    run: fn(&mut Studio),
) -> El {
    let status = s.build_status.get(&target).copied().unwrap_or(RunStatus::Idle);
    let progress = (s.active_build == Some(target) && status == RunStatus::Running)
        .then(|| {
            if target == BuildTarget::CompleteBuild {
                let lanes: Vec<String> =
                    s.build.progress_lanes.values().map(|p| p.label()).filter(|label| !label.is_empty()).collect();
                (!lanes.is_empty()).then(|| lanes.join("\n"))
            } else {
                s.build.progress.as_ref().map(|p| p.label()).filter(|label| !label.is_empty())
            }
        })
        .flatten();
    row()
        .key(key.to_owned())
        .w_full()
        .py(10.0)
        .gap(12.0)
        .center_y()
        .flex_wrap()
        .border_sides([0.0, 0.0, 1.0, 0.0], p.border_muted)
        .child(
            col()
                .w(260.0)
                .shrink()
                .min_w(0.0)
                .child(text(title.to_owned()).font(UI_MED).color(p.text).truncate())
                .child(text(sub.to_owned()).font(UI_SMALL.mono()).color(p.faint).truncate())
                .children(progress.map(|label| text(label).font(UI_SMALL).color(p.info.fg).wrap())),
        )
        .child(match input {
            Some(i) => i.grow(1.0).min_w(200.0),
            None => el().grow(1.0),
        })
        .child(status_badge(p, status))
        .child(
            btn(p, &format!("{key}-go"), "Build", ButtonVariant::Neutral, None).on_press(move |s: &mut Studio| run(s)),
        )
}

fn targets(s: &Studio, p: &Pal) -> El {
    let rows = col()
        .w_full()
        .child(target_row(
            s,
            p,
            "bt-all",
            "Complete iOS 27.2.1 build",
            "oneios-tool build all — kernel, guest components, runtime package and image",
            None,
            BuildTarget::CompleteBuild,
            |s| {
                let spec = commands::build_everything(&s.paths);
                s.run_build(BuildTarget::CompleteBuild, Ok(spec))
            },
        ))
        .child(target_row(
            s,
            p,
            "bt-tool",
            "oneios-tool",
            "cargo build --release",
            None,
            BuildTarget::OneiosTool,
            |s| {
                let spec = commands::build_oneios_tool(&s.paths);
                s.run_build(BuildTarget::OneiosTool, Ok(spec))
            },
        ))
        .child(target_row(
            s,
            p,
            "bt-runtime",
            "Runtime",
            "oneios-tool build runtime",
            Some(field(p, "in-stage", &s.inputs.build_stage, "out/stage/runtime", |s: &mut Studio| {
                &mut s.inputs.build_stage
            })),
            BuildTarget::Runtime,
            |s| {
                let spec = commands::build_runtime(&s.paths, &s.inputs.build_stage.text);
                s.run_build(BuildTarget::Runtime, spec)
            },
        ))
        .child(target_row(
            s,
            p,
            "bt-kernel",
            "Hosted XNU kernel",
            "oneios-tool build kernel --no-prelink",
            Some(field(p, "in-hosted", &s.inputs.hosted_out, "build directory name", |s: &mut Studio| {
                &mut s.inputs.hosted_out
            })),
            BuildTarget::HostedKernel,
            |s| {
                let spec = commands::build_hosted_kernel(&s.paths, &s.inputs.hosted_out.text);
                s.run_build(BuildTarget::HostedKernel, spec)
            },
        ))
        .child(target_row(
            s,
            p,
            "bt-prelink",
            "Prelink",
            "oneios-tool build kernel --kernel",
            Some(field(p, "in-prelink", &s.inputs.prelink_kernel, "hosted xnu.macho", |s: &mut Studio| {
                &mut s.inputs.prelink_kernel
            })),
            BuildTarget::Prelink,
            |s| {
                let spec = commands::build_prelink(&s.paths, &s.inputs.prelink_kernel.text);
                s.run_build(BuildTarget::Prelink, spec)
            },
        ))
        .child(target_row(
            s,
            p,
            "bt-image",
            "iOS image set",
            "oneios-tool build image",
            Some(
                row()
                    .gap(8.0)
                    .child(
                        field(p, "in-profile", &s.inputs.image_profile, "profile TOML", |s: &mut Studio| {
                            &mut s.inputs.image_profile
                        })
                        .grow(1.0),
                    )
                    .child(
                        field(p, "in-kc", &s.inputs.image_kc, "kernel.kc (empty: --no-kernel)", |s: &mut Studio| {
                            &mut s.inputs.image_kc
                        })
                        .grow(1.0),
                    ),
            ),
            BuildTarget::ImageSet,
            |s| {
                let spec = commands::build_image(&s.paths, &s.inputs.image_profile.text, &s.inputs.image_kc.text);
                s.run_build(BuildTarget::ImageSet, spec)
            },
        ))
        .child(target_row(
            s,
            p,
            "bt-apk",
            "OneOS Android app",
            "oneios-tool app build",
            None,
            BuildTarget::OneosApk,
            |s| {
                let spec = commands::app_cmd(&s.paths, s.serial().as_deref(), "build", None);
                s.run_build(BuildTarget::OneosApk, Ok(spec))
            },
        ));
    section(
        p,
        "build-targets",
        "Targets",
        "Builds run here, one at a time; the console drawer streams the output (Ctrl+J).",
        rows,
    )
}

fn tests(s: &Studio, p: &Pal) -> El {
    let rows = col()
        .w_full()
        .child(target_row(
            s,
            p,
            "bt-rt-tests",
            "Runtime host tests",
            "runtime/host-tests.sh (QEMU off)",
            None,
            BuildTarget::RuntimeHostTests,
            |s| {
                let spec = commands::test_runtime_host(&s.paths);
                s.run_build(BuildTarget::RuntimeHostTests, Ok(spec))
            },
        ))
        .child(target_row(
            s,
            p,
            "bt-k-tests",
            "Kernel host tests",
            "kernel/tests/host.sh",
            None,
            BuildTarget::KernelHostTests,
            |s| {
                let spec = commands::test_kernel_host(&s.paths);
                s.run_build(BuildTarget::KernelHostTests, Ok(spec))
            },
        ))
        .child(target_row(
            s,
            p,
            "bt-tool-tests",
            "oneios-tool tests",
            "cargo test",
            None,
            BuildTarget::OneiosToolTests,
            |s| {
                let spec = commands::test_oneios_tool(&s.paths);
                s.run_build(BuildTarget::OneiosToolTests, Ok(spec))
            },
        ));
    section(p, "build-tests", "Fast host tests", "No QEMU boot: the phone is the test.", rows)
}
