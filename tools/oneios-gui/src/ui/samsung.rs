//! Samsung / OneOS: switch to iOS and back, check the session, stage a runtime or kernel,
//! manage the OneOS app, and edit `xnuhost.conf` (the mutable config outside `image/`).

use rune::{El, ScrollSpec, col, el, row, text};
use rune_kit::ButtonVariant;
use rune_theme_opencode::icons as ic;

use crate::commands;
use crate::conf::{ConfEntry, SwitchSpec};
use crate::ui::pal::{Pal, UI, UI_MED, UI_SMALL};
use crate::ui::widgets::{actions, bar, btn, crumbs, field, filter_field, labeled, mode_badge, section, state_badge};
use crate::ui::{Studio, Tab};

const CURATED: &[&str] =
    &["session-mode", "wifi", "bluetooth", "haptics", "pen", "non-pac-emu", "ram-fit-terms", "timer-coalesce"];

pub fn page(s: &Studio, p: &Pal) -> El {
    let end = s.active_device().map(|d| mode_badge(p, d.platform));
    let content = col()
        .key("samsung-content")
        .w_full()
        .max_w(1056.0)
        .px(24.0)
        .pt(8.0)
        .pb(32.0)
        .gap(28.0)
        .child(session(p))
        .child(staging(s, p))
        .child(system_apps(p))
        .child(app(s, p))
        .child(conf(s, p));
    col()
        .key("samsung")
        .w_full()
        .h_full()
        .child(bar("samsung-bar", crumbs(p, &["OneiOS", Tab::Samsung.title()]), end))
        .child(
            col()
                .key("samsung-scroll")
                .w_full()
                .grow(1.0)
                .min_h(0.0)
                .scroll(ScrollSpec::default())
                .child(col().w_full().items_center().child(content)),
        )
}

fn session(p: &Pal) -> El {
    let main = actions(
        "sam-main",
        vec![
            btn(p, "sam-switch", "Switch to iOS", ButtonVariant::Contrast, Some(&ic::ARROW_RIGHT)).on_press(
                |s: &mut Studio| {
                    let vc = s.inputs.version_code.text.trim().to_string();
                    let spec = commands::phone_switch(
                        &s.paths,
                        s.serial().as_deref(),
                        (!vc.is_empty()).then_some(vc.as_str()),
                    );
                    s.run_hub(spec)
                },
            ),
            btn(p, "sam-return", "Return to One UI", ButtonVariant::Warning, Some(&ic::ARROW_LEFT)).on_press(
                |s: &mut Studio| {
                    let spec = commands::phone_return(&s.paths, s.serial().as_deref());
                    s.run_hub(spec)
                },
            ),
            btn(p, "sam-follow", "Follow live xnuhost.log", ButtonVariant::Neutral, Some(&ic::TERMINAL))
                .on_press(|s: &mut Studio| s.follow_kind("xnuhost")),
        ],
    );
    let check = actions(
        "sam-check",
        vec![
            btn(p, "sam-status", "Status", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                let spec = commands::phone_status(&s.paths, s.serial().as_deref());
                s.run_hub(spec)
            }),
            btn(p, "sam-sums", "Checksums", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                let spec = commands::phone_sums(&s.paths, s.serial().as_deref());
                s.run_hub(spec)
            }),
            btn(p, "sam-img", "Verify image", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                let spec = commands::phone_image_check(&s.paths, s.serial().as_deref());
                s.run_hub(spec)
            }),
            btn(p, "sam-disp", "Restart display", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                let spec = commands::phone_display_restart(&s.paths, s.serial().as_deref());
                s.run_hub(spec)
            }),
            btn(p, "sam-pull", "Pull iOS log", ButtonVariant::GhostMuted, Some(&ic::DOWNLOAD)).on_press(
                |s: &mut Studio| {
                    let target = s.inputs.ioslog_target.text.clone();
                    let spec = commands::phone_pull_log(&s.paths, s.serial().as_deref(), &target);
                    s.run_hub_res(spec)
                },
            ),
        ],
    );
    section(
        p,
        "sam-session",
        "Session",
        "Switch starts iOS beside One UI; Return brings Android back. The side keys always work.",
        col().w_full().gap(12.0).child(main).child(check),
    )
}

fn system_apps(p: &Pal) -> El {
    section(
        p,
        "sam-system-apps",
        "System apps",
        "In One UI, prepare stock apps before booting an upgrade or request a rebuild if stock apps show cloud icons. Switch to iOS to apply, then clear the request after checking the apps.",
        actions(
            "sam-system-app-actions",
            vec![
                btn(p, "sam-app-prepare", "Prepare upgrade", ButtonVariant::Neutral, None).on_press(
                    |s: &mut Studio| {
                        let spec = commands::phone_system_apps(
                            &s.paths,
                            s.serial().as_deref(),
                            "prepare-upgrade",
                            "Prepare system apps for upgrade",
                        );
                        s.run_hub(spec)
                    },
                ),
                btn(p, "sam-app-restore", "Restore stock app registrations", ButtonVariant::Neutral, None).on_press(
                    |s: &mut Studio| {
                        let spec = commands::phone_system_apps(
                            &s.paths,
                            s.serial().as_deref(),
                            "restore",
                            "Rebuild stock app registrations",
                        );
                        s.run_hub(spec)
                    },
                ),
                btn(p, "sam-app-clear", "Clear request", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                    let spec = commands::phone_system_apps(
                        &s.paths,
                        s.serial().as_deref(),
                        "clear",
                        "Clear system app request",
                    );
                    s.run_hub(spec)
                }),
            ],
        ),
    )
}

fn staging(s: &Studio, p: &Pal) -> El {
    let fields = row()
        .key("stage-fields")
        .w_full()
        .gap(12.0)
        .flex_wrap()
        .child(labeled(
            p,
            "l-vc",
            "versionCode for Switch (optional)",
            field(p, "in-vc", &s.inputs.version_code, "e.g. 580", |s: &mut Studio| &mut s.inputs.version_code),
        ))
        .child(labeled(
            p,
            "l-rt",
            "Runtime directory",
            field(p, "in-rt", &s.inputs.stage_runtime, "out/stage/runtime", |s: &mut Studio| {
                &mut s.inputs.stage_runtime
            }),
        ))
        .child(labeled(
            p,
            "l-mf",
            "Image files (kernel.kc, ...)",
            field(p, "in-mf", &s.inputs.stage_manifest, "out/kernel/24B156", |s: &mut Studio| {
                &mut s.inputs.stage_manifest
            }),
        ));
    let buttons = actions(
        "stage-actions",
        vec![
            btn(p, "stage-rt", "Stage runtime", ButtonVariant::Neutral, Some(&ic::DOWNLOAD)).on_press(
                |s: &mut Studio| {
                    let dir = s.inputs.stage_runtime.text.clone();
                    let spec = commands::phone_stage(&s.paths, s.serial().as_deref(), "runtime", &dir);
                    s.run_hub_res(spec)
                },
            ),
            btn(p, "stage-rt-asis", "Stage runtime as is", ButtonVariant::GhostMuted, None).on_press(
                |s: &mut Studio| {
                    let dir = s.inputs.stage_runtime.text.clone();
                    let spec = commands::phone_stage(&s.paths, s.serial().as_deref(), "runtime-asis", &dir);
                    s.run_hub_res(spec)
                },
            ),
            btn(p, "stage-mf", "Stage image files", ButtonVariant::Neutral, Some(&ic::DOWNLOAD)).on_press(
                |s: &mut Studio| {
                    let dir = s.inputs.stage_manifest.text.clone();
                    let spec = commands::phone_manifest_stage(&s.paths, s.serial().as_deref(), &dir);
                    s.run_hub_res(spec)
                },
            ),
        ],
    );
    section(
        p,
        "sam-stage",
        "Stage files",
        "Copy a runtime or a changed kernel to the phone before a test switch. Keep the kernel you replace (its sha256 is in Checksums).",
        col().w_full().gap(12.0).child(fields).child(buttons),
    )
}

fn app(s: &Studio, p: &Pal) -> El {
    let body = col()
        .w_full()
        .gap(12.0)
        .child(labeled(
            p,
            "l-apk",
            "APK path or CI tag (empty: the one built here)",
            field(p, "in-apk", &s.inputs.app_apk, "optional", |s: &mut Studio| &mut s.inputs.app_apk),
        ))
        .child(actions(
            "app-actions",
            vec![
                btn(p, "app-install", "Install or update", ButtonVariant::Neutral, Some(&ic::DOWNLOAD)).on_press(
                    |s: &mut Studio| {
                        let apk = s.inputs.app_apk.text.trim().to_string();
                        let spec = commands::app_cmd(
                            &s.paths,
                            s.serial().as_deref(),
                            "install",
                            (!apk.is_empty()).then_some(apk.as_str()),
                        );
                        s.run_hub(spec)
                    },
                ),
                btn(p, "app-scripts", "Stage scripts", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                    let spec = commands::app_cmd(&s.paths, s.serial().as_deref(), "stage-scripts", None);
                    s.run_hub(spec)
                }),
                btn(p, "app-version", "Version", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                    let spec = commands::app_cmd(&s.paths, s.serial().as_deref(), "version", None);
                    s.run_hub(spec)
                }),
                btn(p, "app-doctor", "Doctor", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
                    let spec = commands::app_cmd(&s.paths, s.serial().as_deref(), "doctor", None);
                    s.run_hub(spec)
                }),
            ],
        ));
    section(p, "sam-app", "OneOS app", "oneios-tool app: install the Android app that switches, and check it.", body)
}

fn upsert(entries: &mut Vec<ConfEntry>, key: &str, val: &str) {
    match entries.iter_mut().find(|e| e.key == key) {
        Some(e) => e.value = val.to_string(),
        None => entries.push(ConfEntry { key: key.to_string(), value: val.to_string() }),
    }
}

fn set_conf(s: &mut Studio, key: String, val: String) {
    match commands::phone_conf_set(&s.paths, s.serial().as_deref(), &key, &val) {
        Ok(spec) => {
            s.run_hub(spec);
            upsert(&mut s.conf_entries, &key, &val);
        }
        Err(e) => s.toast(e, true),
    }
}

fn unset_conf(s: &mut Studio, key: String) {
    match commands::phone_conf_unset(&s.paths, s.serial().as_deref(), &key) {
        Ok(spec) => {
            s.run_hub(spec);
            s.conf_entries.retain(|e| e.key != key);
        }
        Err(e) => s.toast(e, true),
    }
}

fn visible_switches(s: &Studio) -> Vec<&SwitchSpec> {
    let q = s.inputs.conf_filter.text.trim().to_ascii_lowercase();
    let mut v: Vec<&SwitchSpec> = if q.is_empty() {
        CURATED.iter().filter_map(|n| s.switches.iter().find(|w| w.name == *n)).collect()
    } else {
        s.switches
            .iter()
            .filter(|w| {
                crate::logs::contains_ignore_ascii_case(&w.name, &q)
                    || crate::logs::contains_ignore_ascii_case(&w.help, &q)
            })
            .take(24)
            .collect()
    };
    if v.is_empty() && q.is_empty() {
        v = s.switches.iter().take(12).collect();
    }
    v
}

fn switch_row(s: &Studio, p: &Pal, w: &SwitchSpec) -> El {
    let current = s.conf_entries.iter().find(|e| e.key == w.name).map(|e| e.value.clone());
    let options: Vec<String> = match (&w.values, w.kind.as_str()) {
        (Some(v), _) => v.clone(),
        (None, "bool") => vec!["1".into(), "0".into()],
        _ => Vec::new(),
    };
    let chips = options.iter().fold(row().key(format!("sw-{}-opts", w.name)).gap(4.0).flex_wrap(), |r, opt| {
        let on = current.as_deref() == Some(opt.as_str());
        let (k, v) = (w.name.clone(), opt.clone());
        r.child(
            btn(
                p,
                &format!("sw-{}-{}", w.name, opt),
                opt.clone(),
                if on { ButtonVariant::Contrast } else { ButtonVariant::GhostMuted },
                None,
            )
            .on_press(move |s: &mut Studio| set_conf(s, k.clone(), v.clone())),
        )
    });
    let name = w.name.clone();
    col()
        .key(format!("sw-{}", w.name))
        .w_full()
        .py(10.0)
        .gap(6.0)
        .border_sides([0.0, 0.0, 1.0, 0.0], p.border_muted)
        .child(
            row()
                .w_full()
                .gap(8.0)
                .center_y()
                .child(text(w.name.clone()).font(UI_MED.mono()).color(p.text))
                .children(current.as_ref().map(|v| state_badge(p.info, format!("= {v}"))))
                .child(text(format!("default {}", w.default.as_deref().unwrap_or("-"))).font(UI_SMALL).color(p.faint))
                .child(el().grow(1.0))
                .children(current.is_some().then(|| {
                    btn(p, &format!("sw-{}-unset", w.name), "Unset", ButtonVariant::GhostMuted, None)
                        .on_press(move |s: &mut Studio| unset_conf(s, name.clone()))
                })),
        )
        .children((!w.help.is_empty()).then(|| text(w.help.clone()).font(UI).color(p.muted).wrap()))
        .children(w.warning.as_ref().map(|warn| text(warn.clone()).font(UI_SMALL).color(p.warning.fg).wrap()))
        .child(chips)
}

fn conf(s: &Studio, p: &Pal) -> El {
    let top = actions(
        "conf-top",
        vec![
            btn(
                p,
                "conf-read",
                if s.conf_loaded { "Reload from phone" } else { "Read from phone" },
                ButtonVariant::Neutral,
                Some(&ic::REFRESH),
            )
            .on_press(|s: &mut Studio| s.refresh_phone_conf()),
            btn(p, "conf-clear", "Reset all", ButtonVariant::Danger, None).on_press(|s: &mut Studio| {
                let spec = commands::phone_conf_clear(&s.paths, s.serial().as_deref());
                s.run_hub(spec);
                s.conf_entries.clear();
            }),
        ],
    );
    let manual = row()
        .key("conf-manual")
        .w_full()
        .gap(8.0)
        .items_end()
        .flex_wrap()
        .child(labeled(
            p,
            "l-ck",
            "Key",
            field(p, "in-ck", &s.inputs.conf_key, "e.g. wifi", |s: &mut Studio| &mut s.inputs.conf_key),
        ))
        .child(labeled(
            p,
            "l-cv",
            "Value",
            field(p, "in-cv", &s.inputs.conf_val, "e.g. auto", |s: &mut Studio| &mut s.inputs.conf_val),
        ))
        .child(btn(p, "conf-set", "Set", ButtonVariant::Neutral, None).on_press(|s: &mut Studio| {
            let (k, v) = (s.inputs.conf_key.text.trim().to_string(), s.inputs.conf_val.text.trim().to_string());
            set_conf(s, k, v)
        }))
        .child(btn(p, "conf-unset", "Unset", ButtonVariant::GhostMuted, None).on_press(|s: &mut Studio| {
            let k = s.inputs.conf_key.text.trim().to_string();
            unset_conf(s, k)
        }));
    let active = if s.conf_entries.is_empty() {
        text(if s.conf_loaded {
            "No overrides: the phone runs its defaults."
        } else {
            "Read from phone to see its overrides."
        })
        .font(UI)
        .color(p.faint)
    } else {
        s.conf_entries.iter().fold(row().key("conf-active").gap(6.0).flex_wrap(), |r, e| {
            r.child(state_badge(p.info, format!("{}={}", e.key, e.value)))
        })
    };
    let table =
        visible_switches(s).into_iter().fold(col().key("conf-table").w_full(), |c, w| c.child(switch_row(s, p, w)));
    let body = col()
        .w_full()
        .gap(12.0)
        .child(top)
        .child(active)
        .child(filter_field(
            p,
            "conf-filter",
            &s.inputs.conf_filter,
            "Filter switches by name or help",
            |s: &mut Studio| &mut s.inputs.conf_filter,
            |s: &mut Studio, _| s.inputs.conf_filter = rune::TextEdit::new(""),
        ))
        .child(table)
        .child(manual);
    section(
        p,
        "sam-conf",
        "xnuhost.conf",
        "Settings of a session, kept in /data/local/tmp/oneios/config outside image/: changing one never needs a re-stage.",
        body,
    )
}
