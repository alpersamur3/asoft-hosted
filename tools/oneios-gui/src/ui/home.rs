//! Home: what the phone is doing and the one thing to press next, in OpenCode's Home grammar
//! (`apps/desktop/src/shell/view/home.rs`: a centred column at most 1056 wide, 24 in; the setup
//! card; 40 pt list rows grouped under section labels).

use rune::{El, ScrollSpec, col, el, icon, row, text};
use rune_kit::ButtonVariant;
use rune_theme_opencode::icons as ic;

use crate::commands;
use crate::device::{ConnectedDevice, DevicePlatform};
use crate::ui::pal::{Pal, UI, UI_MED, UI_SMALL};
use crate::ui::widgets::{
    bar, btn, crumbs, group_label, list_row, mode_badge, mode_guidance, platform_state, setup_card, state_badge,
};
use crate::ui::{Studio, Tab};

const GRID_MAX: f32 = 1056.0;

pub fn page(s: &Studio, p: &Pal) -> El {
    let rescan = btn(
        p,
        "home-rescan",
        if s.scanning { "Scanning..." } else { "Rescan" },
        ButtonVariant::Neutral,
        Some(&ic::REFRESH),
    )
    .on_press(|s: &mut Studio| s.refresh_devices());
    let content = col()
        .key("home-grid")
        .w_full()
        .max_w(GRID_MAX)
        .px(24.0)
        .pt(8.0)
        .pb(32.0)
        .gap(28.0)
        .child(match s.active_device() {
            Some(d) => device_card(s, p, d),
            None => no_device_card(p),
        })
        .child(workflows(p))
        .child(recent_logs(s, p));
    col().key("home").w_full().h_full().child(bar("home-bar", crumbs(p, &["OneiOS", "Home"]), Some(rescan))).child(
        col()
            .key("home-scroll")
            .w_full()
            .grow(1.0)
            .min_h(0.0)
            .scroll(ScrollSpec::default())
            .child(col().key("home-content").w_full().items_center().child(content)),
    )
}

fn meta(p: &Pal, key: &str, label: &str, value: String) -> El {
    row()
        .key(key.to_owned())
        .gap(6.0)
        .center_y()
        .child(text(label.to_owned()).font(UI_SMALL).color(p.faint))
        .child(text(value).font(UI.mono()).color(p.text))
}

fn device_card(s: &Studio, p: &Pal, d: &ConnectedDevice) -> El {
    let (title, next) = mode_guidance(d);
    let xnu = s.xnuhost_remote();
    let (xnu_follow, xnu_pull) = (xnu.clone(), xnu);
    let actions: Vec<El> =
        match d.platform {
            DevicePlatform::TrebleBoot => vec![
                btn(p, "act-follow", "Follow live xnuhost.log", ButtonVariant::Contrast, Some(&ic::TERMINAL))
                    .on_press(move |s: &mut Studio| s.follow_path(xnu_follow.clone())),
                btn(p, "act-pull", "Pull and analyze", ButtonVariant::Neutral, Some(&ic::DOWNLOAD))
                    .on_press(move |s: &mut Studio| s.pull_remote(xnu_pull.clone())),
                btn(p, "act-telemetry", "Treble telemetry", ButtonVariant::Neutral, Some(&ic::WINDOW_ANALYTICS))
                    .on_press(|s: &mut Studio| {
                        let spec = commands::treble_live_telemetry(&s.paths, s.serial().as_deref());
                        s.run_hub(spec)
                    }),
                btn(p, "act-hub", "Treble hub", ButtonVariant::GhostMuted, None)
                    .on_press(|s: &mut Studio| s.tab = Tab::Treble),
            ],
            DevicePlatform::SamsungOneOs => vec![
                if d.xnuhost_running {
                    btn(p, "act-follow", "Follow live xnuhost.log", ButtonVariant::Contrast, Some(&ic::TERMINAL))
                        .on_press(|s: &mut Studio| s.follow_kind("xnuhost"))
                } else {
                    btn(p, "act-switch", "Switch to iOS", ButtonVariant::Contrast, Some(&ic::ARROW_RIGHT)).on_press(
                        |s: &mut Studio| {
                            let spec = commands::phone_switch(&s.paths, s.serial().as_deref(), None);
                            s.run_hub(spec)
                        },
                    )
                },
                btn(p, "act-return", "Return to One UI", ButtonVariant::Warning, Some(&ic::ARROW_LEFT)).on_press(
                    |s: &mut Studio| {
                        let spec = commands::phone_return(&s.paths, s.serial().as_deref());
                        s.run_hub(spec)
                    },
                ),
                btn(p, "act-status", "Phone status", ButtonVariant::Neutral, None).on_press(|s: &mut Studio| {
                    let spec = commands::phone_status(&s.paths, s.serial().as_deref());
                    s.run_hub(spec)
                }),
                btn(p, "act-hub", "Samsung hub", ButtonVariant::GhostMuted, None)
                    .on_press(|s: &mut Studio| s.tab = Tab::Samsung),
            ],
            DevicePlatform::AndroidOneTreble | DevicePlatform::GenericAndroid => vec![
                btn(p, "act-probe", "Run hardware probe", ButtonVariant::Contrast, Some(&ic::MAGNIFYING_GLASS))
                    .on_press(|s: &mut Studio| {
                        let spec = commands::phone_hw_probe(&s.paths, s.serial().as_deref(), &s.inputs.hw_out.text);
                        s.run_hub_res(spec)
                    }),
                btn(p, "act-follow", "Follow live xnuhost.log", ButtonVariant::Neutral, Some(&ic::TERMINAL))
                    .on_press(|s: &mut Studio| s.follow_kind("xnuhost")),
                btn(p, "act-hub", "Treble hub", ButtonVariant::GhostMuted, None)
                    .on_press(|s: &mut Studio| s.tab = Tab::Treble),
            ],
            DevicePlatform::Fastboot => vec![
                btn(p, "act-hub", "Open the Treble hub", ButtonVariant::Contrast, Some(&ic::CUBE))
                    .on_press(|s: &mut Studio| s.tab = Tab::Treble),
            ],
        };
    let st = platform_state(p, d.platform);
    setup_card(p, "device-card", title, next)
        .child(
            row()
                .key("device-mode")
                .w_full()
                .gap(8.0)
                .center_y()
                .flex_wrap()
                .child(mode_badge(p, d.platform))
                .child(if d.xnuhost_running {
                    state_badge(p.success, format!("xnuhost PID {}", d.xnuhost_pids))
                } else {
                    state_badge(crate::ui::pal::State { bg: p.layer1, border: p.border, fg: p.faint }, "xnuhost idle")
                })
                .child(text(d.display_name()).font(UI_MED).color(st.fg).shrink().truncate()),
        )
        .child(
            row()
                .key("device-meta")
                .w_full()
                .gap(20.0)
                .flex_wrap()
                .child(meta(p, "m-serial", "Serial", d.serial.clone()))
                .child(meta(p, "m-soc", "SoC", if d.soc.is_empty() { "unknown".into() } else { d.soc.clone() }))
                .child(meta(
                    p,
                    "m-slot",
                    "Slot",
                    if d.active_slot.is_empty() { "-".into() } else { d.active_slot.clone() },
                ))
                .child(meta(p, "m-root", "Root", d.root_status.clone()))
                .child(meta(p, "m-logs", "Phone logs", d.phone_logs.len().to_string())),
        )
        .child(row().key("device-actions").w_full().gap(8.0).flex_wrap().children(actions))
}

fn no_device_card(p: &Pal) -> El {
    setup_card(
        p,
        "device-card",
        "No phone connected",
        "Plug in a Samsung Galaxy (OneOS) or an Android One / Project Treble phone over USB with USB debugging on, then press Scan. Builds and saved logs work without a phone.",
    )
    .child(
        row()
            .key("device-actions")
            .gap(8.0)
            .child(btn(p, "act-scan", "Scan for devices", ButtonVariant::Contrast, Some(&ic::REFRESH)).on_press(|s: &mut Studio| s.refresh_devices()))
            .child(btn(p, "act-logs", "Browse saved logs", ButtonVariant::Neutral, Some(&ic::TERMINAL)).on_press(|s: &mut Studio| s.tab = Tab::Logs)),
    )
}

fn step(p: &Pal, key: &str, glyph: &'static rune::Icon, title: &str, sub: &str, tab: Tab) -> El {
    list_row(p, key)
        .child(el().size(16.0, 16.0).center().child(icon(glyph, 16.0).color(p.icon_muted)))
        .child(
            col()
                .grow(1.0)
                .shrink()
                .min_w(0.0)
                .child(text(title.to_owned()).font(UI_MED).color(p.text).truncate())
                .child(text(sub.to_owned()).font(UI_SMALL).color(p.faint).truncate()),
        )
        .child(icon(&ic::CHEVRON_RIGHT, 16.0).color(p.icon_faint))
        .on_press(move |s: &mut Studio| s.tab = tab)
}

fn workflows(p: &Pal) -> El {
    let samsung = col()
        .key("wf-samsung")
        .grow(1.0)
        .min_w(280.0)
        .gap(2.0)
        .child(group_label(p, "wf-samsung-head", "Samsung / OneOS (S24 Ultra, S25, S26, A56)", None))
        .child(step(
            p,
            "wf-s1",
            &ic::ARROW_RIGHT,
            "Switch to iOS and back",
            "phone switch, phone return, status",
            Tab::Samsung,
        ))
        .child(step(
            p,
            "wf-s2",
            &ic::DOWNLOAD,
            "Stage a runtime or kernel",
            "phone stage, phone manifest --stage",
            Tab::Samsung,
        ))
        .child(step(
            p,
            "wf-s3",
            &ic::SLIDERS,
            "Edit xnuhost.conf",
            "Switches outside image/, no re-stage",
            Tab::Samsung,
        ));
    let treble = col()
        .key("wf-treble")
        .grow(1.0)
        .min_w(280.0)
        .gap(2.0)
        .child(group_label(p, "wf-treble-head", "Treble / Android One (Mi A3 laurel_sprout)", None))
        .child(step(
            p,
            "wf-t1",
            &ic::MAGNIFYING_GLASS,
            "1. Probe the hardware",
            "phone hw, bridgectl treble, a64 selftest",
            Tab::Treble,
        ))
        .child(step(p, "wf-t2", &ic::CODE, "2. Build the non-PAC table", "a64 lower, stage to the phone", Tab::Treble))
        .child(step(
            p,
            "wf-t3",
            &ic::CUBE,
            "3. Boot iOS (Treble Boot or slot _b)",
            "Standalone launcher or the GSI",
            Tab::Treble,
        ));
    row().key("workflows").w_full().gap(24.0).flex_wrap().child(samsung).child(treble)
}

fn recent_logs(s: &Studio, p: &Pal) -> El {
    let phone = s.active_device().map(|d| d.phone_logs.clone()).unwrap_or_default();
    let phone_rows = phone.iter().take(5).fold(col().key("recent-phone").w_full().gap(2.0), |c, f| {
        let (follow, pull) = (f.remote_path.clone(), f.remote_path.clone());
        c.child(
            list_row(p, &format!("rp-{}", f.remote_path))
                .child(el().size(8.0, 8.0).radius(4.0).fill(p.success.fg))
                .child(text(f.name.clone()).font(UI_MED.mono()).color(p.text).grow(1.0).shrink().min_w(0.0).truncate())
                .child(text(format!("{} · {}", f.source_dir, f.human_size())).font(UI_SMALL).color(p.faint))
                .child(
                    btn(
                        p,
                        &format!("rp-pull-{}", f.remote_path),
                        "Pull",
                        ButtonVariant::GhostMuted,
                        Some(&ic::DOWNLOAD),
                    )
                    .on_press(move |s: &mut Studio| s.pull_remote(pull.clone())),
                )
                .on_press(move |s: &mut Studio| s.follow_path(follow.clone())),
        )
    });
    let saved_rows = s.session_logs.iter().take(6).fold(col().key("recent-saved").w_full().gap(2.0), |c, f| {
        let path = f.full_path.clone();
        c.child(
            list_row(p, &format!("rs-{}", f.rel_path))
                .child(icon(&ic::FILE_DOCUMENT, 16.0).color(p.icon_muted))
                .child(text(f.name.clone()).font(UI_MED.mono()).color(p.text).grow(1.0).shrink().min_w(0.0).truncate())
                .child(text(format!("{} · {}", f.group, f.human_size())).font(UI_SMALL).color(p.faint))
                .on_press(move |s: &mut Studio| s.open_log_file(path.clone())),
        )
    });
    let empty = |key: &str, t: &str| {
        col().key(key.to_owned()).px(12.0).py(8.0).child(text(t.to_owned()).font(UI).color(p.faint))
    };
    row()
        .key("recent")
        .w_full()
        .gap(24.0)
        .flex_wrap()
        .child(
            col()
                .key("recent-phone-col")
                .grow(1.0)
                .min_w(280.0)
                .gap(2.0)
                .child(group_label(p, "recent-phone-head", format!("Live on the phone · {}", phone.len()), None))
                .child(if phone.is_empty() {
                    empty("recent-phone-empty", "No logs under /data/local/tmp/oneios yet")
                } else {
                    phone_rows
                }),
        )
        .child(
            col()
                .key("recent-saved-col")
                .grow(1.0)
                .min_w(280.0)
                .gap(2.0)
                .child(group_label(p, "recent-saved-head", format!("Saved locally · {}", s.session_logs.len()), None))
                .child(if s.session_logs.is_empty() {
                    empty("recent-saved-empty", "Nothing in out/session-logs yet")
                } else {
                    saved_rows
                }),
        )
}
