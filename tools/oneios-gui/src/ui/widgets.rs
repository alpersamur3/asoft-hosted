//! OpenCode Desktop's controls and chrome, adapted from `anomalyco/opencode-rune` (MIT,
//! Copyright (c) 2026 Anomaly). Each function names the opencode-rune function it comes from and
//! keeps its metrics; i18n keys, keymaps, plugin slots and project avatars are dropped.
//!
//! - `crates/opencode-ui/src/widgets.rs`: [`button`] (`button-v2`), [`badge`], [`status_row`],
//!   [`modal`], [`status_dot`];
//! - `crates/opencode-ui/src/panel_chrome.rs`: [`bar`] (`sidebar_header`), [`filter_field`]
//!   (`filter_field_frame`), [`tree_row`] (`tree_row_in`);
//! - `crates/opencode-ui/src/keymap/view.rs`: [`keycaps`] (`chips`);
//! - `crates/opencode-ui/src/toast/view.rs`: [`toast`] (`card` in `frame`);
//! - `apps/desktop/src/shell/view/titlebar.rs`: [`nav_button`];
//! - `apps/desktop/src/shell/view/sidebar.rs`: [`action_row`];
//! - `apps/desktop/src/shell/view/sidebar/rows.rs`: [`section_title`], [`group_label`]
//!   (`group_header` as a section);
//! - `apps/desktop/src/shell/view/header.rs`: [`crumbs`] (`slash`, the title);
//! - `apps/desktop/src/shell/view/home.rs`: [`list_row`], [`setup_card`] (`no_server_home`),
//!   [`empty_state`] (`empty`);
//! - `apps/desktop/src/shell/view/mod.rs`: [`surface_frame`] (the session frame).

use rune::{Anim, Color, El, Icon, TextEdit, TextStyle, Tx, col, el, icon, row, text};
use rune_kit::{Button, ButtonVariant, Loader};
use rune_theme_opencode::icons as ic;

use crate::device::{ConnectedDevice, DevicePlatform};
use crate::ui::pal::{BODY, BODY_MED, COUNT, Elevate as _, H2, Pal, SECTION, State, UI, UI_MED, kit, ring_out};

const INSTANT: Anim = Anim::INSTANT;

/// `button-v2` at size normal: 28 tall, 11 in from each side, 6 pt corners, figures at one
/// width (`button.css:21`).
#[allow(deprecated)]
pub fn button(label: impl Into<String>, variant: ButtonVariant) -> Button {
    let label = label.into();
    Button::new(label.clone())
        .variant(variant)
        .size(rune_kit::ButtonSize::Normal)
        .label_with(move |font, ink| text(label).key("label").font(font.features("\"tnum\"")).color(ink))
}

/// [`button`] built in OpenCode's kit, keyed.
pub fn btn(p: &Pal, key: &str, label: impl Into<String>, variant: ButtonVariant, glyph: Option<&'static Icon>) -> El {
    let mut b = button(label, variant);
    if let Some(g) = glyph {
        b = b.icon(g);
    }
    b.build(kit(p)).key(key.to_owned())
}

/// [`btn`], disabled when `off`.
pub fn btn_if(
    p: &Pal,
    key: &str,
    label: impl Into<String>,
    variant: ButtonVariant,
    glyph: Option<&'static Icon>,
    on: bool,
) -> El {
    let mut b = button(label, variant).disabled(!on);
    if let Some(g) = glyph {
        b = b.icon(g);
    }
    b.build(kit(p)).key(key.to_owned())
}

/// rune-kit `Badge` (16 tall, 4 in, 2 corners, a 0.5 border), as `widgets.rs` `badge` builds it.
pub fn badge(p: &Pal, label: impl Into<String>) -> El {
    rune_kit::Badge::new(label).build(kit(p)).border_layout()
}

/// A badge in a state's colours (`state-bg`, `state-border`, `state-fg`): 18 tall, 6 in.
pub fn state_badge(s: State, label: impl Into<String>) -> El {
    row()
        .role("status")
        .h(18.0)
        .px(6.0)
        .center()
        .radius(4.0)
        .fill(s.bg)
        .border(1.0, s.border)
        .child(text(label.into()).font(COUNT).color(s.fg))
}

/// `widgets.rs` `status_row`: Desktop's `Loader` beside muted words.
pub fn status_row(p: &Pal, key: &str, label: &str) -> El {
    row()
        .key(key.to_owned())
        .role("status")
        .label(label.to_owned())
        .gap(8.0)
        .center_y()
        .child(Loader::new().size(16.0).build(kit(p)))
        .child(text(label.to_owned()).font(BODY).color(p.muted))
}

/// `widgets.rs` `status_dot`: a 6 pt dot in a 16 pt box.
pub fn status_dot(color: Color) -> El {
    el().size(16.0, 16.0).center().child(el().size(6.0, 6.0).radius(3.0).fill(color))
}

/// `keymap/view.rs` `chips`: keycaps 14 tall, at least 14 wide, `layer-03`, 2 corners.
pub fn keycaps(p: &Pal, caps: &[&str]) -> El {
    const LABEL: TextStyle = TextStyle::new(11.0, 530.0).lh(11.0).tracking(0.05).features("\"tnum\", \"lnum\"");
    caps.iter().fold(row().key("keys").gap(2.0).center_y(), |r, c| {
        r.child(
            row()
                .h(14.0)
                .min_w(14.0)
                .px(4.0)
                .center()
                .radius(2.0)
                .fill(p.layer3)
                .child(text(c.to_uppercase()).font(LABEL).color(p.muted)),
        )
    })
}

/// `titlebar.rs` `nav_button`: a 36 x 28 icon button; `pressed` holds the pressed overlay.
pub fn nav_button(p: &Pal, key: &str, label: &str, glyph: &'static Icon, pressed: bool) -> El {
    let b = row()
        .key(key.to_owned())
        .role("button")
        .label(label.to_owned())
        .help(label.to_owned())
        .size(36.0, 28.0)
        .radius(6.0)
        .center()
        .hover(if pressed { Color::TRANSPARENT } else { p.hover })
        .hover_motion(INSTANT, INSTANT)
        .child(icon(glyph, 16.0).color(if pressed { p.icon } else { p.icon_muted }));
    if pressed { b.fill(p.pressed) } else { b }
}

/// `sidebar.rs` `action_row`: 28 tall, 8 in, 8 apart, 6 corners; the faint name and icon turn
/// to the base colour under the pointer, and a shortcut's keycaps fade in at the row's end.
pub fn action_row(p: &Pal, key: &str, glyph: &'static Icon, label: &str, keys: &[&str], pressed: bool) -> El {
    let ink = if pressed { p.text } else { p.faint };
    let r = row()
        .key(key.to_owned())
        .role("button")
        .label(label.to_owned())
        .h(28.0)
        .w_full()
        .px(8.0)
        .gap(8.0)
        .center_y()
        .radius(6.0)
        .hover_group()
        .hover(if pressed { Color::TRANSPARENT } else { p.hover })
        .press(if pressed { Color::TRANSPARENT } else { p.pressed })
        .hover_motion(INSTANT, INSTANT)
        .child(icon(glyph, 16.0).color(ink).group_color(p.text))
        .child(
            text(label.to_owned())
                .font(TextStyle::new(13.0, 440.0).lh(16.0))
                .color(ink)
                .group_color(p.text)
                .grow(1.0)
                .shrink()
                .min_w(0.0)
                .truncate(),
        );
    let r = if keys.is_empty() { r } else { r.child(keycaps(p, keys).group_opacity(0.0, 1.0)) };
    if pressed { r.fill(p.pressed) } else { r }
}

/// `rows.rs` `section_title`: 24 tall, 8 in, 13 on 16 at 530, muted.
pub fn section_title(p: &Pal, key: &str, label: &str) -> El {
    row()
        .key(key.to_owned())
        .role("heading")
        .label(label.to_owned())
        .w_full()
        .h(24.0)
        .px(8.0)
        .center_y()
        .child(text(label.to_owned()).font(UI_MED).color(p.muted).shrink().truncate())
}

/// `rows.rs` `group_header` as a section: 24 tall, 12 on 16 at 530 in faint, an optional end.
pub fn group_label(p: &Pal, key: &str, label: impl Into<String>, end: Option<El>) -> El {
    row()
        .key(key.to_owned())
        .role("heading")
        .w_full()
        .h(24.0)
        .pl(8.0)
        .pr(4.0)
        .gap(8.0)
        .center_y()
        .child(text(label.into()).font(SECTION).color(p.faint).grow(1.0).shrink().min_w(0.0).truncate())
        .children(end)
}

/// `panel_chrome.rs` `sidebar_header` / `header.rs`: a 48 tall bar, its title truncating first,
/// then whatever ends it.
pub fn bar(key: &str, start: El, end: Option<El>) -> El {
    row()
        .key(key.to_owned())
        .w_full()
        .h(48.0)
        .pl(16.0)
        .pr(12.0)
        .gap(8.0)
        .center_y()
        .child(start.shrink().min_w(0.0))
        .child(el().grow(1.0))
        .children(end)
}

/// `header.rs` crumbs: 13 on 16, earlier parts muted, the last at 530 in base, joined by a faint
/// `/` (`SessionHeaderSeparator`).
pub fn crumbs(p: &Pal, parts: &[&str]) -> El {
    let last = parts.len().saturating_sub(1);
    parts.iter().enumerate().fold(row().key("crumbs").center_y().shrink().min_w(0.0), |r, (i, part)| {
        let r = if i > 0 { r.child(text("/").font(UI).color(p.icon_faint).mx(6.0)) } else { r };
        r.child(if i == last {
            text(part.to_string()).font(UI_MED).color(p.text).shrink().min_w(0.0).truncate()
        } else {
            text(part.to_string()).font(UI).color(p.muted)
        })
    })
}

/// `panel_chrome.rs` `filter_field_frame`: a borderless 28 field, 8 / 4 in, 6 corners, no fill
/// until hovered or focused, then the hover overlay and, focused, a 1 px focus ring.
#[allow(clippy::too_many_arguments)]
pub fn filter_field<S: 'static>(
    p: &Pal,
    key: &str,
    edit: &TextEdit,
    placeholder: &str,
    on_edit: impl for<'a> Fn(&'a mut S) -> &'a mut TextEdit + 'static,
    clear: impl Fn(&mut S, &mut Tx) + 'static,
) -> El {
    static SEARCH: Icon = Icon {
        name: "panel-filter-search",
        view: 14.0,
        body: r#"<path d="M12.25 12.25L10.0625 10.0625M11.0833 6.41667C11.0833 8.994 8.994 11.0833 6.41667 11.0833C3.83934 11.0833 1.75 8.994 1.75 6.41667C1.75 3.83934 3.83934 1.75 6.41667 1.75C8.994 1.75 11.0833 3.83934 11.0833 6.41667Z" stroke="currentColor" stroke-linecap="square" fill="none"/>"#,
    };
    let input = rune::text_input(edit, UI)
        .key(key.to_owned())
        .label(placeholder.to_owned())
        .single_line()
        .placeholder(placeholder.to_owned(), p.faint)
        .color(p.text)
        .grow(1.0)
        .shrink()
        .min_w(0.0)
        .on_edit(on_edit);
    let clear_btn = (!edit.text.is_empty()).then(|| {
        el().key(format!("{key}-clear"))
            .size(20.0, 20.0)
            .radius(4.0)
            .center()
            .hover(p.hover)
            .hover_motion(INSTANT, INSTANT)
            .role("button")
            .label("Clear")
            .on_press_tx(clear)
            .child(icon(&ic::CLOSE, 16.0).color(p.icon_muted))
    });
    row()
        .key(format!("{key}-frame"))
        .w_full()
        .h(28.0)
        .pl(8.0)
        .pr(4.0)
        .gap(6.0)
        .center_y()
        .radius(6.0)
        .fill(if edit.focused { p.hover } else { Color::TRANSPARENT })
        .hover(p.hover)
        .hover_motion(INSTANT, INSTANT)
        .border(1.0, if edit.focused { p.border_focus } else { Color::TRANSPARENT })
        .child(icon(&SEARCH, 14.0).color(p.icon_muted))
        .child(input)
        .children(clear_btn)
}

/// A boxed single-line field (rune-kit `TextInput`'s surface): 28 tall, `layer-01`, a hairline,
/// the focus ring when focused. For the hubs' path and value inputs.
pub fn field<S: 'static>(
    p: &Pal,
    key: &str,
    edit: &TextEdit,
    placeholder: &str,
    on_edit: impl for<'a> Fn(&'a mut S) -> &'a mut TextEdit + 'static,
) -> El {
    row()
        .key(format!("{key}-box"))
        .h(28.0)
        .px(8.0)
        .center_y()
        .radius(6.0)
        .fill(p.layer1)
        .border(1.0, if edit.focused { p.border_focus } else { p.border })
        .child(
            rune::text_input(edit, UI)
                .key(key.to_owned())
                .label(placeholder.to_owned())
                .single_line()
                .placeholder(placeholder.to_owned(), p.faint)
                .color(p.text)
                .grow(1.0)
                .shrink()
                .min_w(0.0)
                .on_edit(on_edit),
        )
}

/// `panel_chrome.rs` `tree_row_in`: 28 tall, 8 in, 6 apart, 6 corners; the selected row takes
/// the pressed overlay and the base text colour, the rest muted.
pub fn tree_row(p: &Pal, key: &str, lead: El, name: &str, selected: bool) -> El {
    row()
        .key(key.to_owned())
        .role("treeitem")
        .label(name.to_owned())
        .w_full()
        .h(28.0)
        .pl(8.0)
        .pr(8.0)
        .gap(6.0)
        .center_y()
        .radius(6.0)
        .fill(if selected { p.pressed } else { Color::TRANSPARENT })
        .hover(if selected { p.pressed } else { p.hover })
        .hover_motion(INSTANT, INSTANT)
        .child(el().size(16.0, 16.0).center().child(lead))
        .child(
            text(name.to_owned())
                .font(UI)
                .color(if selected { p.text } else { p.muted })
                .grow(1.0)
                .shrink()
                .min_w(0.0)
                .truncate(),
        )
}

/// `home.rs` `list_row`: 40 tall, 12 in, 6 apart, 6 corners, the hover and pressed overlays.
pub fn list_row(p: &Pal, key: &str) -> El {
    row()
        .key(key.to_owned())
        .role("button")
        .w_full()
        .h(40.0)
        .pl(12.0)
        .pr(12.0)
        .gap(6.0)
        .center_y()
        .radius(6.0)
        .hover(p.hover)
        .press(p.pressed)
}

/// The session frame (`shell/view/mod.rs`): `bg-base`, 10 corners, `--v2-elevation-raised`.
pub fn surface_frame(p: &Pal) -> El {
    col().key("frame").radius(10.0).fill(p.bg_base).elevate(p.raised).clip_soft(0.0)
}

/// `no_server_home`'s card: `layer-02`, 10 corners, the 0.5 ring, 20 in, 14 apart; an `H2` title
/// over `BODY` muted copy.
pub fn setup_card(p: &Pal, key: &str, title: impl Into<String>, desc: impl Into<String>) -> El {
    col()
        .key(key.to_owned())
        .w_full()
        .padding(20.0)
        .gap(14.0)
        .radius(10.0)
        .fill(p.layer2)
        .box_shadow(ring_out(p.ring))
        .child(
            col()
                .w_full()
                .gap(6.0)
                .child(text(title.into()).font(H2).color(p.text))
                .child(text(desc.into()).font(BODY).color(p.muted).wrap()),
        )
}

/// `home.rs` `empty`: centred 52 below the top, 16 apart, a `UI_MED` title over `BODY` muted.
pub fn empty_state(p: &Pal, key: &str, title: &str, desc: &str) -> El {
    col()
        .key(key.to_owned())
        .w_full()
        .pl(36.0)
        .pr(24.0)
        .pt(52.0)
        .gap(16.0)
        .items_center()
        .child(text(title.to_owned()).font(UI_MED).color(p.text))
        .child(text(desc.to_owned()).font(UI.lh(20.0)).color(p.muted).mb(4.0).wrap())
}

/// `toast/view.rs` `card` in `frame`: `layer-01`, 8 corners, floating; 12 in, 12 apart; a 16 pt
/// lead, a 13 / 20 at 530 title, a 13 / 20 muted description and a 20 pt close.
pub fn toast(
    p: &Pal,
    key: &str,
    lead: Option<(&'static Icon, Color)>,
    title: &str,
    desc: Option<&str>,
    close: El,
) -> El {
    let lead = lead.map(|(g, c)| el().key("toast-icon").w(16.0).h(20.0).center().child(icon(g, 16.0).color(c)));
    let content = col()
        .key("toast-content")
        .grow(1.0)
        .shrink()
        .min_w(0.0)
        .gap(4.0)
        .child(text(title.to_owned()).key("toast-title").font(BODY_MED).color(p.text).wrap().w_full())
        .children(desc.map(|d| text(d.to_owned()).key("toast-description").font(BODY).color(p.muted).wrap().w_full()));
    col()
        .key(key.to_owned())
        .role("group")
        .label(title.to_owned())
        .w(320.0)
        .radius(8.0)
        .fill(p.layer1)
        .elevate(p.floating)
        .padding(12.0)
        .child(row().key("toast-head").w_full().gap(12.0).children(lead).child(content).child(close))
}

/// `toast/view.rs`'s close: 20 x 20, 4 corners, the hover and pressed overlays.
pub fn toast_close(p: &Pal) -> El {
    row()
        .key("toast-dismiss")
        .role("button")
        .label("Dismiss")
        .size(20.0, 20.0)
        .radius(4.0)
        .center()
        .hover(p.hover)
        .press(p.pressed)
        .child(icon(&ic::CLOSE, 16.0).color(p.icon_muted))
}

/// `widgets.rs` `modal`: the scrim over the window and the dialog at `top` (or centred), on
/// `layer-01` with 10 corners and `--v2-elevation-overlay`.
pub fn modal<S: 'static>(
    key: &str,
    p: &Pal,
    width: f32,
    top: Option<f32>,
    dialog: El,
    dismiss: impl Fn(&mut S) + 'static,
) -> Vec<El> {
    let scrim = el().key(format!("{key}-scrim")).absolute(0.0, 0.0).w_full().h_full().fill(p.scrim);
    let card = col()
        .key(format!("{key}-card"))
        .w(width)
        .radius(10.0)
        .fill(p.layer1)
        .elevate(p.overlay)
        .clip_soft(0.0)
        .on_press(|_: &mut S| {})
        .child(dialog);
    let mut layer = col().key(format!("{key}-modal")).absolute(0.0, 0.0).w_full().h_full().items_center();
    // A press outside the dialog dismisses it; the card swallows its own presses.
    layer = layer.on_press(dismiss);
    layer = match top {
        Some(t) => layer.pt(t),
        None => layer.center(),
    };
    vec![scrim, layer.child(card).raise()]
}

/// The colours a device mode paints with everywhere (rail, home, header, status bar).
///
/// Treble Boot (iOS running, no Android): success green. Samsung / OneOS: info blue.
/// Treble / Android One (Android running): purple, never read as "iOS is live". Fastboot: warning.
pub fn platform_state(p: &Pal, platform: DevicePlatform) -> State {
    match platform {
        DevicePlatform::TrebleBoot => p.success,
        DevicePlatform::SamsungOneOs => p.info,
        DevicePlatform::AndroidOneTreble => p.treble,
        DevicePlatform::Fastboot => p.warning,
        DevicePlatform::GenericAndroid => State { bg: p.layer2, border: p.border_strong, fg: p.muted },
    }
}

pub fn platform_icon(platform: DevicePlatform) -> &'static Icon {
    match platform {
        DevicePlatform::TrebleBoot => &ic::CUBE,
        DevicePlatform::SamsungOneOs => &ic::MONITOR,
        DevicePlatform::AndroidOneTreble => &ic::SERVER,
        DevicePlatform::Fastboot => &ic::WARNING,
        DevicePlatform::GenericAndroid => &ic::INFO,
    }
}

/// The device mode badge: the mode's icon and name in its state colours, 24 tall, 6 corners.
pub fn mode_badge(p: &Pal, platform: DevicePlatform) -> El {
    let s = platform_state(p, platform);
    row()
        .key("mode-badge")
        .role("status")
        .label(platform.label())
        .h(24.0)
        .px(8.0)
        .gap(6.0)
        .center_y()
        .radius(6.0)
        .fill(s.bg)
        .border(1.0, s.border)
        .child(icon(platform_icon(platform), 14.0).color(s.fg))
        .child(text(platform.label()).font(UI_MED).color(s.fg))
}

/// A plain-language headline and next step for the connected device.
pub fn mode_guidance(dev: &ConnectedDevice) -> (&'static str, &'static str) {
    use crate::device::ConnectionKind;
    if dev.connection == ConnectionKind::Adb && !dev.is_online_adb() {
        return (
            "Phone found, but ADB is not authorized",
            "Unlock the phone and accept the USB debugging prompt, then press Rescan.",
        );
    }
    match dev.platform {
        DevicePlatform::TrebleBoot if dev.xnuhost_running => (
            "iOS is running (Treble Boot)",
            "Follow the live xnuhost.log, or pull it to analyze and copy a bug report.",
        ),
        DevicePlatform::TrebleBoot => {
            ("Treble Boot GSI is up, xnuhost is not running", "Pull the last xnuhost.log to see why it stopped.")
        }
        DevicePlatform::SamsungOneOs if dev.xnuhost_running => {
            ("iOS is running beside One UI", "Follow the live log, or Return to One UI when you are done.")
        }
        DevicePlatform::SamsungOneOs => (
            "One UI is running, ready to switch",
            "Switch to iOS starts it beside Android. Return to One UI brings Android back.",
        ),
        DevicePlatform::AndroidOneTreble => (
            "Android is running (Treble / Android One)",
            "Probe the hardware first, then use the Treble hub to boot iOS.",
        ),
        DevicePlatform::Fastboot => {
            ("Phone is in Fastboot (bootloader)", "Use the Treble hub to flash or switch the slot _b GSI.")
        }
        DevicePlatform::GenericAndroid => {
            ("Android phone connected", "This phone is not recognized as a OneOS or Treble target yet.")
        }
    }
}

/// A hub section: a `SECTION` heading and a muted line over a panel on `layer-01` with the
/// 0.5 ring and 10 corners (the setup card's surface one layer down), 16 in, 12 apart.
pub fn section(p: &Pal, key: &str, title: &str, desc: &str, body: El) -> El {
    col()
        .key(key.to_owned())
        .w_full()
        .gap(8.0)
        .child(
            col()
                .key(format!("{key}-head"))
                .w_full()
                .gap(2.0)
                .px(4.0)
                .child(text(title.to_owned()).font(UI_MED).color(p.text))
                .child(text(desc.to_owned()).font(BODY).color(p.muted).wrap()),
        )
        .child(
            col()
                .key(format!("{key}-panel"))
                .w_full()
                .padding(16.0)
                .gap(12.0)
                .radius(10.0)
                .fill(if p.dark { p.layer1 } else { p.bg_base })
                .box_shadow(ring_out(p.ring))
                .child(body),
        )
}

/// A labelled input: the label above (12 at 530, faint), the field under it.
pub fn labeled(p: &Pal, key: &str, label: &str, field: El) -> El {
    col()
        .key(key.to_owned())
        .grow(1.0)
        .min_w(180.0)
        .gap(4.0)
        .child(text(label.to_owned()).font(SECTION).color(p.faint))
        .child(field.w_full())
}

/// A wrapping row of controls, 8 apart.
pub fn actions(key: &str, items: Vec<El>) -> El {
    row().key(key.to_owned()).w_full().gap(8.0).center_y().flex_wrap().children(items)
}
