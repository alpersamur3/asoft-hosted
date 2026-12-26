//! OneiOS Studio: the desktop companion for OneiOS, on Rune with OpenCode's theme.
// A release build on Windows is a GUI app: no console window beside it (debug builds keep one for logs).
#![cfg_attr(all(windows, not(debug_assertions)), windows_subsystem = "windows")]

use oneios_gui::ui::{self, Studio, shell};
use rune::AppSpec;

fn main() {
    rune::run(AppSpec::<Studio> {
        min_size: Some((980.0, 640.0)),
        fonts: rune_theme_opencode::FONTS,
        families: rune_theme_opencode::FAMILIES,
        setup: Some(ui::setup),
        poll: Some(ui::poll),
        on_key: Some(ui::on_key),
        ..AppSpec::new("OneiOS Studio", (1420.0, 880.0), ui::init, shell::view)
    });
}
