//! The window: OpenCode Desktop's shell grammar (`apps/desktop/src/shell/view/mod.rs`,
//! `chrome.rs`, `titlebar.rs`, `sidebar.rs`). A `bg-deep` window carries a 44 pt title bar
//! (Linux and Windows' `TITLEBAR_H`) and a 240 pt sidebar (`SIDEBAR_W`, rows inset 11 / 3:
//! `INSET_START` / `INSET_END`); the page sits in one raised, 10-cornered `bg-base` frame inset 8
//! from the window's edges. Toasts stack 32 from the right and 48 from the bottom, 320 wide
//! (`toast/view.rs`); the command palette is a Large (680) dialog over the scrim (`dialog.rs`).

use rune::{Cx, El, Tx, col, el, icon, row, text};
use rune_kit::ButtonVariant;
use rune_theme_opencode::icons as ic;

use crate::ui::pal::{BODY, Pal, UI, UI_MED, UI_SMALL};
use crate::ui::widgets::{
    action_row, btn, group_label, keycaps, list_row, modal, mode_badge, nav_button, platform_state, state_badge,
    status_dot, toast, toast_close, tree_row,
};
use crate::ui::{ConsoleId, RunStatus, Shortcut, Studio, Tab, build, console, home, logs, samsung, treble};

const TITLEBAR_H: f32 = 44.0;
const SIDEBAR_W: f32 = 240.0;
const INSET: f32 = 8.0;

/// `AppSpec::view`.
pub fn view(s: &Studio, cx: &mut Cx<Studio>) -> El {
    s.system_dark.set(cx.system_dark());
    let p = s.pal();
    let page = match s.tab {
        Tab::Home => home::page(s, p),
        Tab::Samsung => samsung::page(s, p),
        Tab::Treble => treble::page(s, p),
        Tab::Build => build::page(s, p),
        Tab::Logs => logs::page(s, p),
    };
    let frame = crate::ui::widgets::surface_frame(p)
        .grow(1.0)
        .shrink()
        .min_w(0.0)
        .min_h(0.0)
        .ml(if s.sidebar_open { 0.0 } else { INSET })
        .mt(1.0)
        .mr(INSET)
        .mb(INSET)
        .child(page.grow(1.0).min_h(0.0))
        .children(s.drawer_open.then(|| drawer(s, p)));
    let body =
        row().key("body").w_full().grow(1.0).min_h(0.0).children(s.sidebar_open.then(|| sidebar(s, p))).child(frame);
    let mut window = col()
        .key("window")
        .role("window")
        .w_full()
        .h_full()
        .fill(p.bg_deep)
        .child(titlebar(s, p))
        .child(body)
        .children(toasts(s, p));
    if s.palette_open {
        window = window.children(palette(s, p));
    }
    window
}

fn titlebar(s: &Studio, p: &Pal) -> El {
    let dev = s.active_device();
    let status = dev.map(|d| {
        let st = platform_state(p, d.platform);
        row()
            .key("titlebar-device")
            .gap(8.0)
            .center_y()
            .child(mode_badge(p, d.platform))
            .child(if d.xnuhost_running {
                state_badge(p.success, format!("xnuhost {}", d.xnuhost_pids))
            } else {
                text("xnuhost idle").font(UI_SMALL).color(p.faint)
            })
            .child(text(d.display_name()).font(UI_SMALL).color(st.fg).shrink().truncate())
    });
    row()
        .key("titlebar")
        .role("banner")
        .w_full()
        .h(TITLEBAR_H)
        .pl(14.0)
        .pr(12.0)
        .gap(8.0)
        .center_y()
        .fill(p.bg_deep)
        .window_drag()
        .child(
            nav_button(p, "nav-sidebar", "Toggle sidebar (Ctrl+B)", &ic::SIDEBAR, s.sidebar_open)
                .on_press(|s: &mut Studio| s.sidebar_open = !s.sidebar_open),
        )
        .child(
            row()
                .key("brand")
                .gap(8.0)
                .center_y()
                .child(el().size(10.0, 10.0).radius(3.0).fill(p.text))
                .child(text("OneiOS Studio").font(UI_MED).color(p.text)),
        )
        .child(el().grow(1.0))
        .children(status)
        .child(
            nav_button(p, "nav-palette", "Command palette (Ctrl+K)", &ic::MAGNIFYING_GLASS, s.palette_open)
                .on_press_tx(|s: &mut Studio, tx: &mut Tx| s.shortcut(Shortcut::Palette, tx)),
        )
        .child(
            nav_button(p, "nav-console", "Console (Ctrl+J)", &ic::CONSOLE, s.drawer_open)
                .on_press(|s: &mut Studio| s.drawer_open = !s.drawer_open),
        )
        .child(
            nav_button(p, "nav-theme", "Dark or light (Ctrl+Shift+T)", &ic::APPEARANCE, false)
                .on_press_tx(|s: &mut Studio, tx: &mut Tx| s.shortcut(Shortcut::Theme, tx)),
        )
}

fn tab_icon(t: Tab) -> &'static rune::Icon {
    match t {
        Tab::Home => &ic::MONITOR,
        Tab::Samsung => &ic::WORKSPACE,
        Tab::Treble => &ic::CUBE,
        Tab::Build => &ic::CODE,
        Tab::Logs => &ic::TERMINAL,
    }
}

fn sidebar(s: &Studio, p: &Pal) -> El {
    let nav = Tab::ALL.iter().fold(col().key("nav").w_full().gap(2.0), |c, &t| {
        let live = t == Tab::Logs && s.logs.live.is_some();
        let r = action_row(p, &format!("nav-{}", t.key()), tab_icon(t), t.title(), &["Ctrl", t.key()], s.tab == t)
            .on_press(move |s: &mut Studio| s.tab = t);
        c.child(if live { r.child(status_dot(p.success.fg)) } else { r })
    });
    let rescan = el()
        .key("rail-rescan")
        .role("button")
        .label("Rescan devices")
        .help("Rescan ADB and Fastboot (Ctrl+R)")
        .size(20.0, 20.0)
        .radius(4.0)
        .center()
        .hover(p.hover)
        .on_press(|s: &mut Studio| s.refresh_devices())
        .child(icon(&ic::REFRESH, 14.0).color(if s.scanning { p.icon } else { p.icon_muted }));
    let devices = if s.scan.devices.is_empty() {
        col()
            .key("no-devices")
            .w_full()
            .px(8.0)
            .py(6.0)
            .child(text(if s.scanning { "Scanning USB..." } else { "No phone on USB" }).font(UI).color(p.faint))
    } else {
        let sel = s.serial();
        s.scan.devices.iter().fold(col().key("devices").w_full().gap(2.0), |c, d| {
            let st = platform_state(p, d.platform);
            let serial = d.serial.clone();
            let selected = sel.as_deref() == Some(d.serial.as_str());
            let lead = el().size(8.0, 8.0).radius(4.0).fill(st.fg);
            let r = tree_row(p, &format!("dev-{}", d.serial), lead, &d.display_name(), selected)
                .child(text(d.platform.short_badge()).font(UI_SMALL).color(st.fg))
                .on_press(move |s: &mut Studio| s.selected_serial = Some(serial.clone()));
            c.child(r)
        })
    };
    col()
        .key("sidebar")
        .role("navigation")
        .w(SIDEBAR_W)
        .h_full()
        .pl(11.0)
        .pr(3.0)
        .pt(4.0)
        .pb(INSET)
        .gap(16.0)
        .fill(p.bg_deep)
        .child(nav)
        .child(
            col()
                .key("devices-section")
                .w_full()
                .gap(2.0)
                .child(group_label(p, "devices-head", format!("Devices · {}", s.scan.devices.len()), Some(rescan)))
                .child(devices),
        )
        .child(el().grow(1.0))
        .child(
            text(s.paths.root.display().to_string())
                .key("repo")
                .font(UI_SMALL.mono())
                .color(p.faint)
                .px(8.0)
                .truncate(),
        )
}

/// The bottom console: the hub's or the build's output, 220 tall, a 36 pt bar over it.
fn drawer(s: &Studio, p: &Pal) -> El {
    let id = if s.drawer_build { ConsoleId::Build } else { ConsoleId::Hub };
    let c = s.console(id);
    let seg = |key: &str, label: &str, on: bool, build: bool| {
        btn(p, key, label, if on { ButtonVariant::Neutral } else { ButtonVariant::GhostMuted }, None)
            .on_press(move |s: &mut Studio| s.drawer_build = build)
    };
    let bar = row()
        .key("drawer-bar")
        .w_full()
        .h(40.0)
        .pl(12.0)
        .pr(8.0)
        .gap(8.0)
        .center_y()
        .border_sides([1.0, 0.0, 0.0, 0.0], p.border)
        .child(seg("drawer-hub", "Phone", !s.drawer_build, false))
        .child(seg("drawer-build", "Build", s.drawer_build, true))
        .child(text(c.title.clone()).font(UI_MED).color(p.text).shrink().min_w(0.0).truncate())
        .child(console::status_badge(p, c.status))
        .child(el().grow(1.0))
        .children((c.status == RunStatus::Running).then(|| {
            btn(p, "drawer-stop", "Stop", ButtonVariant::Danger, Some(&ic::STOP))
                .on_press(move |s: &mut Studio| s.cancel(id))
        }))
        .child(btn(p, "drawer-copy", "Copy", ButtonVariant::GhostMuted, Some(&ic::COPY)).on_press_tx(
            move |s: &mut Studio, tx: &mut Tx| {
                let t = s.console(id).text();
                s.copy(t, "console output", tx);
            },
        ))
        .child(btn(p, "drawer-clear", "Clear", ButtonVariant::GhostMuted, None).on_press(
            move |s: &mut Studio| match id {
                ConsoleId::Hub => s.hub.clear(),
                ConsoleId::Build => s.build.clear(),
                ConsoleId::Analyzer => s.analyzer.clear(),
            },
        ))
        .child(
            nav_button(p, "drawer-close", "Close console", &ic::CLOSE, false)
                .on_press(|s: &mut Studio| s.drawer_open = false),
        );
    col()
        .key("drawer")
        .w_full()
        .child(bar)
        .children((!c.preview.is_empty()).then(|| {
            text(format!("$ {}", c.preview))
                .key("drawer-cmd")
                .font(UI_SMALL.mono())
                .color(p.faint)
                .px(16.0)
                .pb(4.0)
                .truncate()
        }))
        .children(
            (id == ConsoleId::Build && c.status == RunStatus::Running)
                .then(|| {
                    if c.progress_lanes.is_empty() {
                        c.progress.as_ref().map(|progress| progress.label())
                    } else {
                        Some(c.progress_lanes.values().map(|progress| progress.label()).collect::<Vec<_>>().join("\n"))
                    }
                })
                .flatten()
                .filter(|label| !label.is_empty())
                .map(|label| {
                    text(label).key("drawer-progress").font(UI_SMALL).color(p.info.fg).px(16.0).pb(4.0).wrap()
                }),
        )
        .child(console::body(
            s,
            p,
            id,
            "drawer-lines",
            220.0,
            "Run a phone, Treble or build command to stream its output here.",
        ))
}

fn toasts(s: &Studio, p: &Pal) -> Option<El> {
    if s.toasts.is_empty() {
        return None;
    }
    let stack = s.toasts.iter().fold(
        col().key("toast-stack").role("region").label("Notifications").gap(8.0).items_end(),
        |c, t| {
            let id = t.id;
            let lead = if t.error { (&ic::CIRCLE_EXCLAMATION, p.danger.fg) } else { (&ic::CIRCLE_CHECK, p.success.fg) };
            c.child(toast(
                p,
                &format!("toast-{id}"),
                Some(lead),
                &t.title,
                None,
                toast_close(p).on_press(move |s: &mut Studio| s.dismiss_toast(id)),
            ))
        },
    );
    Some(stack.pin(None, None, Some(32.0), Some(48.0)).raise())
}

/// What the palette can run.
#[derive(Clone, Copy)]
enum Action {
    Tab(Tab),
    Follow(&'static str),
    PullXnuhost,
    Scan,
    TrebleTelemetry,
    PhoneStatus,
    SwitchToIos,
    ReturnToOneUi,
    BuildTool,
    RuntimeTests,
    KernelTests,
    Console,
    Sidebar,
    Theme,
}

const ENTRIES: &[(&str, &str, Option<&str>, Action)] = &[
    ("Follow live xnuhost.log", "Stream xnuhost.log from logs/ or session/", None, Action::Follow("xnuhost")),
    ("Follow live treble-init.log", "Stream the Treble GSI boot log", None, Action::Follow("treble-init")),
    ("Follow live display.log", "Stream the KMS / display helper log", None, Action::Follow("display")),
    ("Follow kernel dmesg", "Stream the Linux kernel log over ADB", None, Action::Follow("dmesg")),
    ("Pull xnuhost.log", "Copy it to out/session-logs/ and open it", None, Action::PullXnuhost),
    ("Home", "The phone, its mode and the next step", Some("1"), Action::Tab(Tab::Home)),
    ("Samsung / OneOS", "Switch, return, staging, the OneOS app, xnuhost.conf", Some("2"), Action::Tab(Tab::Samsung)),
    (
        "Treble / Android One",
        "Probe, non-PAC table, standalone launcher, slot _b GSI",
        Some("3"),
        Action::Tab(Tab::Treble),
    ),
    ("Build", "Build targets and fast host tests (no QEMU)", Some("4"), Action::Tab(Tab::Build)),
    ("Logs", "Live phone logs, saved sessions, analyzers, copy", Some("5"), Action::Tab(Tab::Logs)),
    ("Rescan devices", "ADB and Fastboot, xnuhost PIDs, phone logs", Some("R"), Action::Scan),
    ("Treble Boot telemetry", "Slot, standalone prop, xnuhost PID, milestones", None, Action::TrebleTelemetry),
    ("Phone status", "oneios-tool phone status", None, Action::PhoneStatus),
    ("Switch to iOS", "oneios-tool phone switch (Samsung / OneOS)", None, Action::SwitchToIos),
    ("Return to One UI", "oneios-tool phone return", None, Action::ReturnToOneUi),
    ("Build oneios-tool", "Release build of the CLI", None, Action::BuildTool),
    ("Runtime host tests", "runtime/host-tests.sh (no QEMU)", None, Action::RuntimeTests),
    ("Kernel host tests", "kernel/tests/host.sh", None, Action::KernelTests),
    ("Toggle console", "Show or hide the command output", Some("J"), Action::Console),
    ("Toggle sidebar", "Show or hide the rail", Some("B"), Action::Sidebar),
    ("Dark or light", "Switch OpenCode's appearance", None, Action::Theme),
];

fn fuzzy(query: &str, hay: &str) -> bool {
    let mut h = hay.chars().map(|c| c.to_ascii_lowercase());
    query.chars().filter(|c| !c.is_whitespace()).all(|q| {
        let q = q.to_ascii_lowercase();
        h.any(|c| c == q)
    })
}

fn matches(query: &str) -> Vec<usize> {
    ENTRIES
        .iter()
        .enumerate()
        .filter(|(_, (t, sub, _, _))| fuzzy(query, t) || fuzzy(query, sub))
        .map(|(i, _)| i)
        .collect()
}

fn run_action(s: &mut Studio, a: Action, tx: &mut Tx) {
    s.palette_open = false;
    let serial = s.serial();
    match a {
        Action::Tab(t) => s.tab = t,
        Action::Follow(kind) => s.follow_kind(kind),
        Action::PullXnuhost => {
            let r = s.xnuhost_remote();
            s.pull_remote(r);
        }
        Action::Scan => s.refresh_devices(),
        Action::TrebleTelemetry => s.run_hub(crate::commands::treble_live_telemetry(&s.paths, serial.as_deref())),
        Action::PhoneStatus => s.run_hub(crate::commands::phone_status(&s.paths, serial.as_deref())),
        Action::SwitchToIos => s.run_hub(crate::commands::phone_switch(&s.paths, serial.as_deref(), None)),
        Action::ReturnToOneUi => s.run_hub(crate::commands::phone_return(&s.paths, serial.as_deref())),
        Action::BuildTool => {
            let spec = crate::commands::build_oneios_tool(&s.paths);
            s.run_build(crate::ui::BuildTarget::OneiosTool, Ok(spec));
        }
        Action::RuntimeTests => {
            let spec = crate::commands::test_runtime_host(&s.paths);
            s.run_build(crate::ui::BuildTarget::RuntimeHostTests, Ok(spec));
        }
        Action::KernelTests => {
            let spec = crate::commands::test_kernel_host(&s.paths);
            s.run_build(crate::ui::BuildTarget::KernelHostTests, Ok(spec));
        }
        Action::Console => s.drawer_open = !s.drawer_open,
        Action::Sidebar => s.sidebar_open = !s.sidebar_open,
        Action::Theme => s.shortcut(Shortcut::Theme, tx),
    }
}

/// Enter in the palette: run the highlighted match.
pub fn run_palette_selection(s: &mut Studio, tx: &mut Tx) {
    let m = matches(&s.inputs.palette.text);
    if let Some(&i) = m.get(s.palette_sel.min(m.len().saturating_sub(1))) {
        run_action(s, ENTRIES[i].3, tx);
    }
}

fn palette(s: &Studio, p: &Pal) -> Vec<El> {
    let m = matches(&s.inputs.palette.text);
    let sel = s.palette_sel.min(m.len().saturating_sub(1));
    let input = row()
        .key("palette-head")
        .w_full()
        .h(48.0)
        .px(16.0)
        .gap(10.0)
        .center_y()
        .border_sides([0.0, 0.0, 1.0, 0.0], p.border)
        .child(icon(&ic::MAGNIFYING_GLASS, 16.0).color(p.icon_muted))
        .child(
            rune::text_input(&s.inputs.palette, BODY)
                .key("palette-input")
                .label("Command")
                .single_line()
                .placeholder("Type a command, a tab or a log...", p.faint)
                .color(p.text)
                .grow(1.0)
                .shrink()
                .min_w(0.0)
                .on_edit(|s: &mut Studio| {
                    s.palette_sel = 0;
                    &mut s.inputs.palette
                })
                .on_submit(run_palette_selection),
        )
        .child(keycaps(p, &["Esc"]));
    let rows = m.iter().enumerate().fold(col().key("palette-rows").w_full().padding(8.0).gap(2.0), |c, (n, &i)| {
        let (title, sub, keys, action) = ENTRIES[i];
        let r = list_row(p, &format!("palette-{i}"))
            .fill(if n == sel { p.pressed } else { rune::Color::TRANSPARENT })
            .child(
                col()
                    .grow(1.0)
                    .shrink()
                    .min_w(0.0)
                    .child(text(title).font(UI_MED).color(p.text).truncate())
                    .child(text(sub).font(UI_SMALL).color(p.faint).truncate()),
            )
            .children(keys.map(|k| keycaps(p, &["Ctrl", k])))
            .on_press_tx(move |s: &mut Studio, tx: &mut Tx| run_action(s, action, tx));
        c.child(r)
    });
    let rows = if m.is_empty() {
        col().key("palette-rows").padding(16.0).child(text("No command matches").font(UI).color(p.faint))
    } else {
        rows
    };
    let dialog = col().key("palette").w_full().max_h(520.0).child(input).child(
        col().key("palette-scroll").w_full().shrink().min_h(0.0).scroll(rune::ScrollSpec::default()).child(rows),
    );
    // A press on the scrim closes it, as Desktop's outside press does.
    modal("palette", p, 680.0, Some(96.0), dialog, |s: &mut Studio| s.palette_open = false)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn palette_fuzzy_finds_logs_and_tabs() {
        assert!(matches("xnu").iter().any(|&i| ENTRIES[i].0.contains("xnuhost")));
        assert!(matches("treble").len() >= 2);
        assert_eq!(matches("").len(), ENTRIES.len());
        assert!(matches("zzzz").is_empty());
    }
}
