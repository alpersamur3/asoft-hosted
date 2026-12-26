//! Project Treble / Android One (Mi A3 `laurel_sprout`): probe the hardware, build and stage the
//! non-PAC A64 table, run the standalone launcher (Treble Boot), and manage the slot `_b` GSI
//! behind a two-step arm (slot `_a` Android is never written).

use rune::{El, ScrollSpec, col, row, text};
use rune_kit::{ButtonVariant, Switch};
use rune_theme_opencode::icons as ic;

use crate::commands;
use crate::device::DevicePlatform;
use crate::ui::pal::{Pal, UI, kit};
use crate::ui::widgets::{
    actions, bar, btn, btn_if, crumbs, field, labeled, mode_badge, section, setup_card, state_badge,
};
use crate::ui::{Studio, Tab};

pub fn page(s: &Studio, p: &Pal) -> El {
    let end = s.active_device().map(|d| mode_badge(p, d.platform));
    let content = col()
        .key("treble-content")
        .w_full()
        .max_w(1056.0)
        .px(24.0)
        .pt(8.0)
        .pb(32.0)
        .gap(28.0)
        .child(live(s, p))
        .child(probe(s, p))
        .child(table(s, p))
        .child(standalone(s, p))
        .child(gsi(s, p));
    col()
        .key("treble")
        .w_full()
        .h_full()
        .child(bar("treble-bar", crumbs(p, &["OneiOS", Tab::Treble.title()]), end))
        .child(
            col()
                .key("treble-scroll")
                .w_full()
                .grow(1.0)
                .min_h(0.0)
                .scroll(ScrollSpec::default())
                .child(col().w_full().items_center().child(content)),
        )
}

/// Where the phone is now, in one card: Treble Boot (iOS live), Treble Android, or not a Treble
/// phone, with its slot and xnuhost.
fn live(s: &Studio, p: &Pal) -> El {
    let dev = s.active_device().filter(|d| d.platform.is_treble_family() || d.platform == DevicePlatform::Fastboot);
    let Some(d) = dev else {
        return setup_card(
            p,
            "treble-live",
            "No Treble phone selected",
            "Connect an Android One / Project Treble phone (Mi A3 laurel_sprout) over USB. In Fastboot, only the slot _b GSI tools apply.",
        );
    };
    let (title, desc) = match (d.platform, d.xnuhost_running) {
        (DevicePlatform::TrebleBoot, true) => (
            "Treble Boot: iOS is running",
            "Android is stopped; iOS scans out to /dev/dri/card0. Stop and restore brings Android back.",
        ),
        (DevicePlatform::TrebleBoot, false) => (
            "Treble Boot GSI is up, xnuhost is not running",
            "Pull the last log to see why it stopped, then start again.",
        ),
        (DevicePlatform::Fastboot, _) => ("Fastboot", "Flash or switch the slot _b GSI below."),
        _ => ("Android is running", "Probe, build the table, then Start the standalone launcher."),
    };
    let xnu = s.xnuhost_remote();
    let (follow, pull) = (xnu.clone(), xnu);
    setup_card(p, "treble-live", title, desc)
        .child(
            row()
                .key("treble-live-meta")
                .gap(8.0)
                .center_y()
                .flex_wrap()
                .child(mode_badge(p, d.platform))
                .child(state_badge(
                    p.info,
                    format!("slot {}", if d.active_slot.is_empty() { "-" } else { &d.active_slot }),
                ))
                .child(if d.xnuhost_running {
                    state_badge(p.success, format!("xnuhost PID {}", d.xnuhost_pids))
                } else {
                    state_badge(crate::ui::pal::State { bg: p.layer1, border: p.border, fg: p.faint }, "xnuhost idle")
                }),
        )
        .child(actions(
            "treble-live-actions",
            vec![
                btn(p, "tl-telemetry", "Live telemetry", ButtonVariant::Contrast, Some(&ic::WINDOW_ANALYTICS))
                    .on_press(|s: &mut Studio| {
                        let spec = commands::treble_live_telemetry(&s.paths, s.serial().as_deref());
                        s.run_hub(spec)
                    }),
                btn(p, "tl-follow", "Follow live xnuhost.log", ButtonVariant::Neutral, Some(&ic::TERMINAL))
                    .on_press(move |s: &mut Studio| s.follow_path(follow.clone())),
                btn(p, "tl-pull", "Pull log", ButtonVariant::GhostMuted, Some(&ic::DOWNLOAD))
                    .on_press(move |s: &mut Studio| s.pull_remote(pull.clone())),
            ],
        ))
}

fn probe(s: &Studio, p: &Pal) -> El {
    let body = col()
        .w_full()
        .gap(12.0)
        .child(labeled(
            p,
            "l-hw",
            "Output directory",
            field(p, "in-hw", &s.inputs.hw_out, "out/hw-probe", |s: &mut Studio| &mut s.inputs.hw_out),
        ))
        .child(actions(
            "probe-actions",
            vec![
                btn(p, "pr-hw", "phone hw", ButtonVariant::Neutral, Some(&ic::MAGNIFYING_GLASS)).on_press(
                    |s: &mut Studio| {
                        let spec = commands::phone_hw_probe(&s.paths, s.serial().as_deref(), &s.inputs.hw_out.text);
                        s.run_hub_res(spec)
                    },
                ),
                btn(p, "pr-bridge", "bridgectl treble", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                    let spec = commands::bridgectl_treble_probe(&s.paths, s.serial().as_deref());
                    s.run_hub(spec)
                }),
                btn(p, "pr-self", "a64 selftest", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                    let spec = commands::a64_selftest(&s.paths);
                    s.run_hub(spec)
                }),
            ],
        ));
    section(
        p,
        "tr-probe",
        "1. Probe the hardware",
        "Device tree, CPU PAC and LSE features, /dev/dri/card0, backlight and the vendor HALs.",
        body,
    )
}

fn table(s: &Studio, p: &Pal) -> El {
    let fields = row()
        .key("table-fields")
        .w_full()
        .gap(12.0)
        .flex_wrap()
        .child(labeled(
            p,
            "l-dsc",
            "dyld_shared_cache_arm64e",
            field(p, "in-dsc", &s.inputs.dsc_cache, "out/ios27-cache/...", |s: &mut Studio| &mut s.inputs.dsc_cache),
        ))
        .child(labeled(
            p,
            "l-tbl",
            "Table output",
            field(p, "in-tbl", &s.inputs.table_out, "out/treble/a64-patch-table.bin", |s: &mut Studio| {
                &mut s.inputs.table_out
            }),
        ));
    let body = col().w_full().gap(12.0).child(fields).child(actions(
        "table-actions",
        vec![
            btn(p, "tb-gen", "Build the table", ButtonVariant::Neutral, Some(&ic::CODE)).on_press(|s: &mut Studio| {
                let spec =
                    commands::a64_lower_runtime_table(&s.paths, &s.inputs.dsc_cache.text, &s.inputs.table_out.text);
                s.run_hub_res(spec)
            }),
            btn(p, "tb-stage", "Stage to the phone", ButtonVariant::GhostMuted, Some(&ic::DOWNLOAD)).on_press(
                |s: &mut Studio| {
                    let out = s.inputs.table_out.text.clone();
                    let spec = commands::stage_a64_table(&s.paths, s.serial().as_deref(), &out);
                    s.run_hub_res(spec)
                },
            ),
        ],
    ));
    section(
        p,
        "tr-table",
        "2. Non-PAC A64 table",
        "An A64T v1 sidecar for ARMv8.0-8.2 CPUs (Mi A3), built without touching its inputs, staged to config/a64-patch-table.bin.",
        body,
    )
}

fn standalone(s: &Studio, p: &Pal) -> El {
    let fields = row()
        .key("sa-fields")
        .w_full()
        .gap(12.0)
        .flex_wrap()
        .child(labeled(
            p,
            "l-cpus",
            "CPUs (optional)",
            field(p, "in-cpus", &s.inputs.cpus, "e.g. 8", |s: &mut Studio| &mut s.inputs.cpus),
        ))
        .child(labeled(
            p,
            "l-ram",
            "RAM (optional)",
            field(p, "in-ram", &s.inputs.ram, "e.g. 2560M", |s: &mut Studio| &mut s.inputs.ram),
        ));
    let body = col().w_full().gap(12.0).child(fields).child(actions(
        "sa-actions",
        vec![
            btn(p, "sa-start", "Start iOS (Treble Boot)", ButtonVariant::Contrast, Some(&ic::ARROW_RIGHT)).on_press(
                |s: &mut Studio| {
                    let (cpus, ram) = (s.inputs.cpus.text.clone(), s.inputs.ram.text.clone());
                    let spec = commands::treble_standalone(
                        &s.paths,
                        s.serial().as_deref(),
                        "start",
                        Some(&cpus),
                        Some(&ram),
                        None,
                    );
                    s.run_hub_res(spec)
                },
            ),
            btn(p, "sa-stop", "Stop and restore Android", ButtonVariant::Warning, Some(&ic::ARROW_LEFT)).on_press(
                |s: &mut Studio| {
                    let spec = commands::treble_standalone(&s.paths, s.serial().as_deref(), "stop", None, None, None);
                    s.run_hub_res(spec)
                },
            ),
            btn(p, "sa-status", "Status", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                let spec = commands::treble_standalone(&s.paths, s.serial().as_deref(), "status", None, None, None);
                s.run_hub_res(spec)
            }),
        ],
    ));
    section(
        p,
        "tr-standalone",
        "3. Standalone launcher (Treble Boot)",
        "Stops Android and its composer so iOS scans out to /dev/dri/card0 (treble-standalone.sh). Stop restores Android.",
        body,
    )
}

fn gsi(s: &Studio, p: &Pal) -> El {
    let armed = s.gsi_armed;
    let gsi_btn = |key: &str, label: &str, action: &'static str, variant: ButtonVariant| {
        btn_if(p, key, label.to_owned(), variant, None, armed).on_press(move |s: &mut Studio| {
            if !s.gsi_armed {
                return;
            }
            let spec = commands::treble_gsi(&s.paths, s.serial().as_deref(), action, s.gsi_reboot, None);
            s.run_hub_res(spec)
        })
    };
    let switches = row()
        .key("gsi-arm")
        .gap(20.0)
        .center_y()
        .flex_wrap()
        .child(
            Switch::new(armed)
                .label("Arm slot _b writes")
                .on_toggle(|s: &mut Studio| {
                    s.gsi_armed = !s.gsi_armed;
                    if !s.gsi_armed {
                        s.gsi_reboot = false;
                    }
                })
                .build(kit(p))
                .key("gsi-armed"),
        )
        .child(
            Switch::new(s.gsi_reboot)
                .label("Reboot after")
                .on_toggle(|s: &mut Studio| s.gsi_reboot = !s.gsi_reboot)
                .build(kit(p))
                .key("gsi-reboot"),
        );
    let body = col()
        .w_full()
        .gap(12.0)
        .child(
            text("Slot _a Android is never written. install-slot-b checks ro.boot.slot_suffix is _a and that vbmeta_a has AVB disabled. Reboot stays off unless you turn it on.")
                .font(UI)
                .color(p.warning.fg)
                .wrap(),
        )
        .child(switches)
        .child(actions(
            "gsi-actions",
            vec![
                gsi_btn("gsi-install", "Install to slot _b", "install-slot-b", ButtonVariant::Neutral),
                gsi_btn("gsi-ios", "Switch to iOS", "switch-ios", ButtonVariant::Neutral),
                gsi_btn("gsi-android", "Switch to Android", "switch-android", ButtonVariant::Warning),
                gsi_btn("gsi-good", "Mark boot good", "mark-good", ButtonVariant::GhostMuted),
            ],
        ))
        .child(
            row()
                .key("gsi-export")
                .w_full()
                .gap(8.0)
                .items_end()
                .flex_wrap()
                .child(labeled(p, "l-exp", "export-img output (read-only, any time)", field(p, "in-exp", &s.inputs.export_img, "out/treble/oneios-gsi.img", |s: &mut Studio| &mut s.inputs.export_img)))
                .child(btn(p, "gsi-exp", "Export image", ButtonVariant::GhostMuted, Some(&ic::DOWNLOAD)).on_press(|s: &mut Studio| {
                    let out = s.inputs.export_img.text.clone();
                    let spec = commands::treble_gsi(&s.paths, s.serial().as_deref(), "export-img", false, Some(&out));
                    s.run_hub_res(spec)
                })),
        );
    section(
        p,
        "tr-gsi",
        "4. Slot _b GSI (build-gsi.sh)",
        "Install iOS as a GSI on the other A/B slot and switch between them.",
        body,
    )
}
