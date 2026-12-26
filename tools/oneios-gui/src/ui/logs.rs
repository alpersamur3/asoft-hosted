//! Logs: OpenCode's file panel (`panel_chrome.rs`: a 48 pt header, the borderless filter field,
//! 28 pt tree rows) beside a log viewport.
//!
//! The viewport is `El::virtual_rows` over the cached [`LogView`](crate::logs::LogView): only the
//! rows in view are built, keyed by line number, appended without rekeying the list
//! (`virtual_rows_append_only`) and rekeyed only when the filter, the search or the file changes
//! (`virtual_rows_version`). No view walks the 30,000-line buffer.

use std::borrow::Cow;

use rune::{El, GrowthSpec, ScrollSpec, Tx, col, el, icon, row, text};
use rune_kit::{ButtonVariant, Switch};
use rune_theme_opencode::icons as ic;

use crate::commands;
use crate::logs::{BugReportContext, LogFilter, LogSeverity, format_bug_report};
use crate::ui::pal::{CODE, CODE_ROW_H, COUNT, Pal, State, UI, UI_MED, UI_SMALL, kit};
use crate::ui::widgets::{bar, btn, btn_if, field, filter_field, group_label, state_badge, tree_row};
use crate::ui::{ConsoleId, Studio, console};

const PANEL_W: f32 = 280.0;

pub fn page(s: &Studio, p: &Pal) -> El {
    row().key("logs").w_full().h_full().child(files(s, p)).child(viewer(s, p))
}

// ---- The file panel -------------------------------------------------------------------------

fn files(s: &Studio, p: &Pal) -> El {
    let following = s.logs.live.is_some();
    let phone = s.active_device().map(|d| d.phone_logs.clone()).unwrap_or_default();
    let quick = ["xnuhost", "ioslog", "dmesg", "display", "treble-init"].iter().fold(
        row().key("quick").w_full().px(8.0).gap(4.0).flex_wrap(),
        |r, k| {
            let on = following && s.logs.remote.is_none() && s.logs.live_kind == *k;
            r.child(
                btn(
                    p,
                    &format!("quick-{k}"),
                    *k,
                    if on { ButtonVariant::Contrast } else { ButtonVariant::GhostMuted },
                    None,
                )
                .on_press(move |s: &mut Studio| s.follow_kind(k)),
            )
        },
    );
    let phone_rows = phone.iter().fold(col().key("phone-files").w_full().gap(2.0), |c, f| {
        let selected = following && s.logs.remote.as_deref() == Some(f.remote_path.as_str());
        let (follow, pull) = (f.remote_path.clone(), f.remote_path.clone());
        let lead = el().size(8.0, 8.0).radius(4.0).fill(if selected { p.success.fg } else { p.icon_faint });
        c.child(
            tree_row(p, &format!("pf-{}", f.remote_path), lead, &f.name, selected)
                .child(text(f.source_dir.clone()).font(UI_SMALL).color(p.faint))
                .child(
                    el().key(format!("pf-pull-{}", f.remote_path))
                        .role("button")
                        .label("Pull")
                        .help("Pull to out/session-logs and open")
                        .size(20.0, 20.0)
                        .radius(4.0)
                        .center()
                        .hover(p.hover)
                        .on_press(move |s: &mut Studio| s.pull_remote(pull.clone()))
                        .child(icon(&ic::DOWNLOAD, 14.0).color(p.icon_muted)),
                )
                .on_press(move |s: &mut Studio| s.follow_path(follow.clone())),
        )
    });
    let saved_rows = s.session_logs.iter().take(200).fold(col().key("saved-files").w_full().gap(2.0), |c, f| {
        let selected = s.logs.file.as_ref() == Some(&f.full_path);
        let path = f.full_path.clone();
        c.child(
            tree_row(
                p,
                &format!("sf-{}", f.rel_path),
                icon(&ic::FILE_DOCUMENT, 16.0).color(if selected { p.icon } else { p.icon_muted }),
                &f.name,
                selected,
            )
            .child(text(f.group.clone()).font(UI_SMALL).color(p.faint).shrink().truncate())
            .on_press(move |s: &mut Studio| s.open_log_file(path.clone())),
        )
    });
    let refresh = el()
        .key("saved-refresh")
        .role("button")
        .label("Rescan saved logs")
        .size(20.0, 20.0)
        .radius(4.0)
        .center()
        .hover(p.hover)
        .on_press(|s: &mut Studio| s.refresh_session_logs())
        .child(icon(&ic::REFRESH, 14.0).color(p.icon_muted));
    let custom = row()
        .key("custom-open")
        .w_full()
        .px(8.0)
        .gap(6.0)
        .center_y()
        .child(
            field(p, "in-logpath", &s.inputs.log_path, "Open a .log path...", |s: &mut Studio| &mut s.inputs.log_path)
                .grow(1.0)
                .min_w(0.0),
        )
        .child(btn(p, "open-path", "Open", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
            let raw = s.inputs.log_path.text.trim().to_string();
            if raw.is_empty() {
                return;
            }
            let path = std::path::PathBuf::from(&raw);
            let path = if path.is_absolute() { path } else { s.paths.root.join(path) };
            s.open_log_file(path)
        }));
    let list = col()
        .key("files-scroll")
        .w_full()
        .grow(1.0)
        .min_h(0.0)
        .px(8.0)
        .gap(4.0)
        .scroll(ScrollSpec::default())
        .child(group_label(p, "phone-head", format!("On the phone · {}", phone.len()), None))
        .child(quick)
        .child(if phone.is_empty() {
            text("No logs in /data/local/tmp/oneios/{logs,session}").font(UI).color(p.faint).px(8.0).py(4.0).wrap()
        } else {
            phone_rows
        })
        .child(el().h(8.0))
        .child(group_label(p, "saved-head", format!("Saved locally · {}", s.session_logs.len()), Some(refresh)))
        .child(if s.session_logs.is_empty() {
            text("Pull a phone log or save a snapshot to keep one here.").font(UI).color(p.faint).px(8.0).py(4.0).wrap()
        } else {
            saved_rows
        });
    col()
        .key("files")
        .w(PANEL_W)
        .h_full()
        .border_sides([0.0, 1.0, 0.0, 0.0], p.border_muted)
        .child(bar("files-bar", text("Logs").font(UI_MED).color(p.text), None))
        .child(list)
        .child(col().key("files-foot").w_full().py(8.0).child(custom))
}

// ---- The viewer -----------------------------------------------------------------------------

fn viewer(s: &Studio, p: &Pal) -> El {
    let l = &s.logs;
    let total = l.entries.len();
    let shown = l.view.indices.len();
    let (state, st) = if l.live.is_some() {
        ("LIVE", p.success)
    } else if l.loading {
        ("LOADING", p.info)
    } else if l.file.is_some() {
        ("FILE", p.info)
    } else if total > 0 {
        ("BUFFER", p.warning)
    } else {
        ("IDLE", State { bg: p.layer2, border: p.border, fg: p.faint })
    };
    let selected = l.selected.len();
    let can_snapshot = l.live.is_some() || (l.file.is_none() && total > 0);
    let head = row()
        .key("viewer-title")
        .gap(8.0)
        .center_y()
        .shrink()
        .min_w(0.0)
        .child(state_badge(st, state))
        .child(text(l.source.clone()).font(UI_MED.mono()).color(p.text).shrink().min_w(0.0).truncate())
        .child(
            text(if shown == total { format!("{total} lines") } else { format!("{shown} of {total} lines") })
                .font(COUNT)
                .color(p.faint),
        );
    let mut end = row().key("viewer-actions").gap(6.0).center_y();
    if l.live.is_some() {
        end = end.child(
            btn(p, "live-stop", "Stop", ButtonVariant::GhostMuted, Some(&ic::STOP))
                .on_press(|s: &mut Studio| s.stop_live()),
        );
    }
    if can_snapshot {
        end = end.child(
            btn(p, "snapshot", "Save snapshot", ButtonVariant::GhostMuted, Some(&ic::DOWNLOAD))
                .on_press(|s: &mut Studio| s.save_snapshot()),
        );
    }
    end = end
        .child(
            btn_if(
                p,
                "copy-sel",
                if selected == 0 { "Copy selected".to_string() } else { format!("Copy {selected}") },
                ButtonVariant::GhostMuted,
                Some(&ic::COPY),
                selected > 0,
            )
            .on_press_tx(|s: &mut Studio, tx: &mut Tx| {
                let t = s.selected_text();
                s.copy(t, "selected lines", tx)
            }),
        )
        .child(btn(p, "copy-shown", "Copy shown", ButtonVariant::GhostMuted, None).on_press_tx(
            |s: &mut Studio, tx: &mut Tx| {
                let t = s.shown_text();
                s.copy(t, "shown lines", tx)
            },
        ))
        .child(btn(p, "copy-all", "Copy all", ButtonVariant::GhostMuted, None).on_press_tx(
            |s: &mut Studio, tx: &mut Tx| {
                let t = s.full_text();
                s.copy(t, "full log", tx)
            },
        ))
        .child(btn(p, "bug-report", "Bug report", ButtonVariant::Contrast, Some(&ic::FILE_DOCUMENT)).on_press_tx(
            |s: &mut Studio, tx: &mut Tx| {
                let analyzer = s.analyzer.text();
                let q = s.logs.view.query_lower().to_string();
                let device = s.active_device().cloned();
                let entries = s.logs.entries.make_contiguous();
                let md = format_bug_report(&BugReportContext {
                    device: device.as_ref(),
                    log_source: &s.logs.source,
                    active_filter: s.logs.filter,
                    search_query: &q,
                    entries,
                    analyzer_summary: (!analyzer.is_empty()).then_some(analyzer.as_str()),
                });
                s.copy(md, "Markdown bug report", tx)
            },
        ));
    col()
        .key("viewer")
        .grow(1.0)
        .min_w(0.0)
        .h_full()
        .child(bar("viewer-bar", head, Some(end)))
        .child(filters(s, p))
        .child(analyzers(s, p))
        .child(viewport(s, p))
        .children(l.show_analyzer.then(|| analyzer_panel(s, p)))
}

fn filters(s: &Studio, p: &Pal) -> El {
    let counts = s.logs.view.counts;
    let chips = LogFilter::ALL_CHIPS.iter().enumerate().fold(
        row().key("chips").gap(4.0).flex_wrap().shrink().min_w(0.0),
        |r, (i, &f)| {
            let on = s.logs.filter == f;
            let variant = match (on, f) {
                (true, LogFilter::ErrorsFaults) => ButtonVariant::Danger,
                (true, _) => ButtonVariant::Contrast,
                _ => ButtonVariant::GhostMuted,
            };
            r.child(
                btn(p, &format!("chip-{i}"), format!("{} {}", f.label(), counts[i]), variant, None)
                    .on_press(move |s: &mut Studio| s.set_log_filter(f)),
            )
        },
    );
    let mut right = row().key("filter-right").gap(12.0).center_y().child(
        Switch::new(s.logs.follow)
            .label("Follow")
            .on_toggle_tx(|s: &mut Studio, tx: &mut Tx| {
                s.logs.follow = !s.logs.follow;
                if s.logs.follow {
                    tx.scroll_to_bottom("log-scroll");
                }
            })
            .build(kit(p))
            .key("follow"),
    );
    if !s.logs.selected.is_empty() {
        right = right.child(btn(p, "clear-sel", "Clear selection", ButtonVariant::GhostMuted, None).on_press(
            |s: &mut Studio| {
                s.logs.selected.clear();
                s.logs.anchor = None;
            },
        ));
    }
    right = right.child(
        btn(p, "clear-buf", "Clear", ButtonVariant::GhostMuted, Some(&ic::TRASH))
            .on_press(|s: &mut Studio| s.clear_log()),
    );
    row()
        .key("filters")
        .w_full()
        .px(12.0)
        .pb(8.0)
        .gap(12.0)
        .center_y()
        .flex_wrap()
        .border_sides([0.0, 0.0, 1.0, 0.0], p.border_muted)
        .child(el().key("search-box").w(280.0).child(filter_field(
            p,
            "log-search",
            &s.inputs.log_search,
            "Search lines",
            |s: &mut Studio| &mut s.inputs.log_search,
            |s: &mut Studio, _| s.inputs.log_search = rune::TextEdit::new(""),
        )))
        .child(chips)
        .child(el().grow(1.0))
        .child(right)
}

fn analyzers(s: &Studio, p: &Pal) -> El {
    let has_file = s.logs.file.is_some();
    const SUBS: [(&str, &str); 8] = [
        ("summary", "Summary"),
        ("timeline", "Timeline"),
        ("gpu", "GPU"),
        ("cpu", "CPU"),
        ("display", "Display"),
        ("perf", "Perf"),
        ("stacks", "Stacks"),
        ("panic", "Panic"),
    ];
    let strip = SUBS.iter().fold(
        row()
            .key("analyze")
            .w_full()
            .px(12.0)
            .py(6.0)
            .gap(4.0)
            .center_y()
            .flex_wrap()
            .child(text("Analyze").font(UI_SMALL).color(p.faint).mr(4.0)),
        |r, (sub, label)| {
            r.child(btn_if(p, &format!("an-{sub}"), *label, ButtonVariant::GhostMuted, None, has_file).on_press(
                move |s: &mut Studio| {
                    let Some(path) = s.logs.file.clone() else {
                        s.toast("Pull a phone log or save a snapshot first: analyzers read a file.", true);
                        return;
                    };
                    let spec = commands::log_analyze(&s.paths, sub, &path.display().to_string());
                    s.run_analyzer(spec)
                },
            ))
        },
    );
    let strip = strip.child(el().grow(1.0)).child(
        btn(
            p,
            "ioslog-toggle",
            "iOS log",
            if s.logs.show_ioslog { ButtonVariant::Neutral } else { ButtonVariant::GhostMuted },
            Some(&ic::CHEVRON_DOWN),
        )
        .on_press(|s: &mut Studio| s.logs.show_ioslog = !s.logs.show_ioslog),
    );
    let live_ioslog = s.logs.live.is_some() && s.logs.remote.is_none() && s.logs.live_kind == "ioslog";
    let ioslog = s.logs.show_ioslog.then(|| {
        ["health", "keyboard", "haptics"].iter().fold(
            row()
                .key("ioslog")
                .w_full()
                .px(12.0)
                .pb(6.0)
                .gap(6.0)
                .center_y()
                .flex_wrap()
                .child(
                    field(
                        p,
                        "in-ioslog",
                        &s.inputs.ioslog_target,
                        "data.img, .logarchive or a pulled dir",
                        |s: &mut Studio| &mut s.inputs.ioslog_target,
                    )
                    .w(300.0),
                )
                .child(btn(p, "ioslog-pull", "phone pull-log", ButtonVariant::Neutral, Some(&ic::DOWNLOAD)).on_press(
                    |s: &mut Studio| {
                        let out = s.inputs.ioslog_target.text.clone();
                        let spec = commands::phone_pull_log(&s.paths, s.serial().as_deref(), &out);
                        s.run_analyzer(spec)
                    },
                ))
                .child(
                    btn(
                        p,
                        "ioslog-live",
                        "Live iOS log",
                        if live_ioslog { ButtonVariant::Contrast } else { ButtonVariant::Neutral },
                        None,
                    )
                    .on_press(|s: &mut Studio| s.follow_kind("ioslog")),
                ),
            |r, sub| {
                r.child(
                    btn(p, &format!("ioslog-{sub}"), format!("ioslog {sub}"), ButtonVariant::GhostMuted, None)
                        .on_press(move |s: &mut Studio| {
                            let target = s.inputs.ioslog_target.text.clone();
                            let spec = commands::ioslog_analyze(&s.paths, sub, &target);
                            s.run_analyzer(spec)
                        }),
                )
            },
        )
    });
    col().key("analyzers").w_full().border_sides([0.0, 0.0, 1.0, 0.0], p.border_muted).child(strip).children(ioslog)
}

fn viewport(s: &Studio, p: &Pal) -> El {
    let l = &s.logs;
    let frame = col().key("log-frame").w_full().grow(1.0).min_h(0.0).fill(p.bg_deep);
    if l.view.indices.is_empty() {
        let (title, desc) = if l.loading {
            ("Loading the log...", "Reading and classifying it off the UI thread.")
        } else if l.entries.is_empty() {
            (
                "Pick a log on the left",
                "A phone log streams live; a saved one opens. Click a line to select it, Shift+click for a range.",
            )
        } else {
            ("No line matches", "Change the filter or clear the search.")
        };
        return frame.child(crate::ui::widgets::empty_state(p, "log-empty", title, desc));
    }
    let rows = col()
        .key("log-rows")
        .w_full()
        .growth(GrowthSpec::default())
        .virtual_rows(
            l.view.indices.len(),
            CODE_ROW_H,
            |s: &Studio, i| {
                let no = s.logs.view.entry_index(i).and_then(|e| s.logs.entries.get(e)).map_or(0, |e| e.line_no);
                Cow::Owned(no.to_string())
            },
            log_row,
        )
        .virtual_rows_version(l.version)
        .virtual_rows_append_only()
        .virtual_overscan(0.5, 0.25);
    let spec = if l.follow { ScrollSpec::stick_bottom() } else { ScrollSpec::default() };
    frame.child(col().key("log-scroll").w_full().grow(1.0).min_h(0.0).scroll(spec).child(rows))
}

/// One visible log line: a 2 pt severity bar (a diff's changed-line bar), its number and its text.
fn log_row(s: &Studio, i: usize) -> El {
    let p = s.pal();
    let Some(e) = s.logs.view.entry_index(i).and_then(|idx| s.logs.entries.get(idx)) else { return row() };
    let no = e.line_no;
    let selected = s.logs.selected.contains(&no);
    let (ink, bar_c, fill) = match e.severity {
        LogSeverity::Error => (p.danger.fg, p.danger.border, p.danger.bg.alpha(0.55)),
        LogSeverity::Warning => (p.warning.fg, p.warning.border, p.warning.bg.alpha(0.35)),
        LogSeverity::Info => (
            if e.flags.gpu_metal {
                p.cyan
            } else if e.flags.non_pac {
                p.purple
            } else if e.flags.display_kms {
                p.success.fg
            } else {
                p.text
            },
            rune::Color::TRANSPARENT,
            rune::Color::TRANSPARENT,
        ),
    };
    row()
        .w_full()
        .h(CODE_ROW_H)
        .pr(16.0)
        .gap(12.0)
        .center_y()
        .fill(if selected { p.info.bg } else { fill })
        .hover(if selected { p.info.bg } else { p.hover })
        .on_press_tx(move |s: &mut Studio, tx: &mut Tx| s.click_line(no, tx.mods().shift))
        .child(el().w(2.0).h_full().fill(if selected { p.border_focus } else { bar_c }))
        .child(text(no.to_string()).font(CODE).color(if selected { p.accent } else { p.faint }).w(48.0))
        .child(text(e.text.to_string()).font(CODE).color(ink).grow(1.0).shrink().min_w(0.0).truncate())
}

fn analyzer_panel(s: &Studio, p: &Pal) -> El {
    let c = &s.analyzer;
    let head = row()
        .key("an-head")
        .w_full()
        .h(40.0)
        .pl(12.0)
        .pr(8.0)
        .gap(8.0)
        .center_y()
        .border_sides([1.0, 0.0, 0.0, 0.0], p.border)
        .child(text(c.title.clone()).font(UI_MED).color(p.text).shrink().truncate())
        .child(console::status_badge(p, c.status))
        .child(el().grow(1.0))
        .children((c.status == crate::ui::RunStatus::Running).then(|| {
            btn(p, "an-stop", "Stop", ButtonVariant::Danger, Some(&ic::STOP))
                .on_press(|s: &mut Studio| s.cancel(ConsoleId::Analyzer))
        }))
        .child(btn(p, "an-copy", "Copy", ButtonVariant::GhostMuted, Some(&ic::COPY)).on_press_tx(
            |s: &mut Studio, tx: &mut Tx| {
                let t = s.analyzer.text();
                s.copy(t, "analyzer report", tx)
            },
        ))
        .child(
            btn(p, "an-close", "Close", ButtonVariant::GhostMuted, None)
                .on_press(|s: &mut Studio| s.logs.show_analyzer = false),
        );
    col().key("an-panel").w_full().child(head).child(console::body(
        s,
        p,
        ConsoleId::Analyzer,
        "an-lines",
        200.0,
        "Running the analyzer...",
    ))
}
