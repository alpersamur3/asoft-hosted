//! OpenCode Desktop's v2 tokens, type and elevations, adapted from `anomalyco/opencode-rune`
//! `crates/opencode-ui/src/palette.rs`, `style.rs` and `widgets.rs` (MIT, Copyright (c) 2026
//! Anomaly). The tokens come from opencode-rune's `apps/desktop/assets/theme.json`, vendored
//! unchanged as `assets/opencode-theme.json`, and resolve through `rune::Theme` the way
//! `palette.rs` `build()` resolves them. Only the fields OneiOS Studio paints with are kept;
//! plugin themes, the diff ink and the question dock are left out.

use std::sync::OnceLock;

use rune::{Color, El, Shadow, TextStyle, Theme};

/// opencode-rune `apps/desktop/assets/theme.json`, unchanged.
pub const THEME: &str = include_str!("../../assets/opencode-theme.json");

// Type (`style.rs`, `widgets.rs`, `sidebar/rows.rs`, `keymap/view.rs`).
/// `UI`: Inter 13 on 16 at 440.
pub const UI: TextStyle = TextStyle::new(13.0, 440.0).lh(16.0).tracking(-0.04);
/// `UI_MED`: 13 on 16 at 530.
pub const UI_MED: TextStyle = TextStyle::new(13.0, 530.0).lh(16.0).tracking(-0.04);
/// `UI_SMALL`: 12 on 16 at 440.
pub const UI_SMALL: TextStyle = TextStyle::new(12.0, 440.0).lh(16.0);
/// `widgets.rs` `BODY`: 13 on 20 at 440, a view's body copy.
pub const BODY: TextStyle = TextStyle::new(13.0, 440.0).lh(20.0).tracking(-0.04);
/// `widgets.rs` `BODY_MED`: 13 on 20 at 530.
pub const BODY_MED: TextStyle = TextStyle::new(13.0, 530.0).lh(20.0).tracking(-0.04);
/// `H1`: 17 on 24 at 600.
pub const H1: TextStyle = TextStyle::new(17.0, 600.0).lh(24.0);
/// `H2`: 15 on 24 at 600.
pub const H2: TextStyle = TextStyle::new(15.0, 600.0).lh(24.0);
/// `sidebar/rows.rs` `SECTION`: 12 on 16 at 530.
pub const SECTION: TextStyle = TextStyle::new(12.0, 530.0).lh(16.0);
/// `sidebar/sections/header.rs` `COUNT`: 11.5 at 500 with tabular figures.
pub const COUNT: TextStyle = TextStyle::new(11.5, 500.0).lh(16.0).features("\"tnum\"");
/// `CODE`: IBM Plex Mono 13 on 20; logs set it at 12 so 120+ columns fit.
pub const CODE: TextStyle = TextStyle::new(12.0, 440.0).mono().lh(20.0);
/// `TOOL_CODE`: 13 on 20 mono, a console's text.
pub const TOOL_CODE: TextStyle = TextStyle::new(12.0, 440.0).mono().lh(20.0);

/// The log and console row height: `CODE`'s line.
pub const CODE_ROW_H: f32 = 20.0;

/// The colours OneiOS Studio paints with, resolved once per appearance.
#[derive(Clone, Copy, Debug)]
pub struct Pal {
    pub dark: bool,
    pub bg_base: Color,
    pub bg_deep: Color,
    pub layer1: Color,
    pub layer2: Color,
    pub layer3: Color,
    pub contrast: Color,
    pub text: Color,
    pub text_contrast: Color,
    pub muted: Color,
    pub faint: Color,
    pub accent: Color,
    pub icon: Color,
    pub icon_muted: Color,
    pub icon_faint: Color,
    pub border: Color,
    pub border_muted: Color,
    pub border_strong: Color,
    pub border_focus: Color,
    pub hover: Color,
    pub pressed: Color,
    pub scrim: Color,
    pub ring: Color,
    pub bg_accent: Color,
    pub neutral: Color,
    pub neutral_ring: Color,
    pub neutral_shadow: Color,
    pub raised: [Shadow; 4],
    pub floating: [Shadow; 4],
    pub overlay: [Shadow; 4],
    pub success: State,
    pub warning: State,
    pub danger: State,
    pub info: State,
    /// A purple state for Treble / Android One (`purple-*`), so it never reads as "iOS is live".
    pub treble: State,
    pub cyan: Color,
    pub purple: Color,
}

/// `state-{bg,border,fg}-*`.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct State {
    pub bg: Color,
    pub border: Color,
    pub fg: Color,
}

/// The palette for one appearance, built once.
pub fn pal(dark: bool) -> &'static Pal {
    static DARK: OnceLock<Pal> = OnceLock::new();
    static LIGHT: OnceLock<Pal> = OnceLock::new();
    if dark { DARK.get_or_init(|| build(true)) } else { LIGHT.get_or_init(|| build(false)) }
}

fn build(dark: bool) -> Pal {
    let t = Theme::from_json(THEME, dark).unwrap_or_else(|e| panic!("opencode-theme.json: {e}"));
    let c = |n: &str| t.color(n);
    let state = |n: &str| State {
        bg: c(&format!("state-bg-{n}")),
        border: c(&format!("state-border-{n}")),
        fg: c(&format!("state-fg-{n}")),
    };
    let purple = c(if dark { "purple-400" } else { "purple-700" });
    Pal {
        dark,
        bg_base: c("background-bg-base"),
        bg_deep: c("background-bg-deep"),
        layer1: c("background-bg-layer-01"),
        layer2: c("background-bg-layer-02"),
        layer3: c("background-bg-layer-03"),
        contrast: c("background-bg-contrast"),
        text: c("text-text-base"),
        text_contrast: c("text-text-contrast"),
        muted: c("text-text-muted"),
        faint: c("text-text-faint"),
        accent: c("text-text-accent"),
        icon: c("icon-icon-base"),
        icon_muted: c("icon-icon-muted"),
        icon_faint: c("icon-icon-faint"),
        border: c("border-border-base"),
        border_muted: c("border-border-muted"),
        border_strong: c("border-border-strong"),
        border_focus: c("border-border-focus"),
        hover: c("overlay-simple-overlay-hover"),
        pressed: c("overlay-simple-overlay-pressed"),
        scrim: c("overlay-simple-overlay-scrim"),
        ring: if dark { c("alpha-light-16") } else { c("alpha-dark-8") },
        bg_accent: c("background-bg-accent"),
        neutral: c("background-bg-button-neutral"),
        neutral_ring: if dark { c("alpha-light-20") } else { c("alpha-dark-14") },
        neutral_shadow: if dark { c("alpha-dark-40") } else { c("alpha-dark-10") },
        raised: elevation(&t, dark, 2.0),
        floating: elevation(&t, dark, 8.0),
        overlay: elevation(&t, dark, 16.0),
        success: state("success"),
        warning: state("warning"),
        danger: state("danger"),
        info: state("info"),
        treble: State { bg: purple.alpha(if dark { 0.14 } else { 0.10 }), border: purple.alpha(0.45), fg: purple },
        cyan: c(if dark { "cyan-500" } else { "cyan-800" }),
        purple,
    }
}

/// `palette.rs` `elevation()`: Desktop's `--v2-elevation-raised` (`far` 2), `-floating` (8)
/// and `-overlay` (16): a far and a near drop, the 0.5 px ring outside the box, and dark's lit
/// top edge.
fn elevation(t: &Theme, dark: bool, far: f32) -> [Shadow; 4] {
    let c = |n: &str| t.color(n);
    let drop = |y: f32, blur: f32, spread: f32, color| Shadow { y, blur, spread, color, ..Shadow::default() };
    let near = far / 2.0;
    if dark {
        return [
            drop(far, far * 2.0, 0.0, c("alpha-dark-30")),
            drop(near, near * 2.0, 0.0, c("alpha-dark-30")),
            drop(0.0, 0.0, 0.5, c("alpha-light-16")),
            drop(-0.5, 0.0, 0.0, c("alpha-light-6")),
        ];
    }
    let spread = if far == 2.0 { -1.0 } else { 0.0 };
    [
        drop(far, far * 2.0, 0.0, c("alpha-dark-4")),
        drop(near, near * 2.0, spread, c("alpha-dark-8")),
        drop(0.0, 0.0, 0.5, c("alpha-dark-12")),
        Shadow::default(),
    ]
}

/// `palette.rs` `Elevate`: lifts a surface by one of Desktop's elevations.
pub trait Elevate {
    fn elevate(self, elevation: [Shadow; 4]) -> Self;
}

impl Elevate for El {
    fn elevate(self, elevation: [Shadow; 4]) -> El {
        elevation.into_iter().rev().fold(self, El::box_shadow)
    }
}

/// `Pal::ring_out`: `box-shadow: 0 0 0 0.5px c`.
pub fn ring_out(c: Color) -> Shadow {
    Shadow { spread: 0.5, color: c, ..Shadow::default() }
}

/// rune-kit's kit in OpenCode's theme, for its controls (`Switch`, `Loader`, `Badge`).
pub fn kit(p: &Pal) -> &'static rune_kit::Kit {
    rune_theme_opencode::kit(p.dark)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn both_appearances_resolve_every_token() {
        for dark in [true, false] {
            let p = pal(dark);
            assert_eq!(p.dark, dark);
            assert_ne!(p.bg_base, p.bg_deep, "the frame stands off the shell");
            assert_ne!(p.success.fg, p.info.fg);
            assert_ne!(p.treble.fg, p.success.fg, "Treble Android never reads as iOS live");
        }
        // Dark carries the lit top edge as its fourth shadow.
        assert!(pal(true).raised[3].y < 0.0);
    }
}
