//! A command's output as a virtualized list: a build that prints 8,000 lines builds only the
//! rows in view (`El::virtual_rows`), keyed by line number so rows survive the oldest lines
//! being dropped, and follows the end while the user is at the bottom (`stick_bottom`).

use std::borrow::Cow;

use rune::{El, GrowthSpec, ScrollSpec, col, row, text};

use crate::ui::pal::{CODE_ROW_H, Pal, TOOL_CODE, UI};
use crate::ui::widgets::state_badge;
use crate::ui::{ConsoleId, RunStatus, Studio};

pub fn status_badge(p: &Pal, status: RunStatus) -> El {
    let st = match status {
        RunStatus::Idle => crate::ui::pal::State { bg: p.layer2, border: p.border, fg: p.faint },
        RunStatus::Running => p.info,
        RunStatus::Passed => p.success,
        RunStatus::Failed(_) => p.danger,
        RunStatus::Cancelled => p.warning,
    };
    state_badge(st, status.label())
}

/// Console `id`'s lines in a `height`-tall viewport keyed `key`.
pub fn body(s: &Studio, p: &Pal, id: ConsoleId, key: &str, height: f32, empty: &str) -> El {
    let c = s.console(id);
    let frame = col().key(key.to_owned()).w_full().h(height).fill(p.bg_deep);
    if c.lines.is_empty() {
        return frame.px(16.0).py(12.0).child(text(empty.to_owned()).font(UI).color(p.faint).wrap());
    }
    let rows = col()
        .key(format!("{key}-rows"))
        .w_full()
        .growth(GrowthSpec::default())
        .virtual_rows(
            c.lines.len(),
            CODE_ROW_H,
            move |s: &Studio, i| Cow::Owned(s.console(id).lines.get(i).map_or(0, |l| l.0).to_string()),
            move |s: &Studio, i| line(s, id, i),
        )
        .virtual_rows_version(c.version)
        .virtual_rows_append_only();
    frame.child(
        col().key(format!("{key}-scroll")).w_full().grow(1.0).min_h(0.0).scroll(ScrollSpec::stick_bottom()).child(rows),
    )
}

fn line(s: &Studio, id: ConsoleId, i: usize) -> El {
    let p = s.pal();
    let Some((no, is_err, t)) = s.console(id).lines.get(i) else { return row() };
    row()
        .w_full()
        .h(CODE_ROW_H)
        .px(16.0)
        .gap(12.0)
        .center_y()
        .child(text(no.to_string()).font(TOOL_CODE).color(p.faint).w(40.0))
        .child(
            text(t.clone())
                .font(TOOL_CODE)
                .color(if *is_err { p.danger.fg } else { p.text })
                .grow(1.0)
                .shrink()
                .min_w(0.0)
                .truncate(),
        )
}
