//! `corefp boot LOG`: the Store/FairPlay chain of one boot, from a text log —
//! the acceptance proxy for "App Store works on the booted device".  The
//! patterns are the repo's own evidence vocabulary (docs/userland.md section 4,
//! the fairplayd rows): fairplayd.H2 spawned?, its `error = 3` one-shot
//! failures, `Hang detected` on lockdownd/accountsd (droidvm's evidence without
//! FairPlayIOKit), the Store's AMS errors (AMSErrorDomain Code=...), and the
//! kernel's `oneios-jobs:` enable-list line.  Reading a text file only: point
//! it at the text of a boot (`phone log --save FILE`, or the pulled
//! ioslog.txt); what it cannot know it says so.

use std::path::Path;

use crate::selectors;

/// One pattern: its label, the needles it looks for, what a hit proves.
/// `all`: every needle must be in the line (`fairplayd` AND `error = 3`);
/// `any`: one of them is a hit.  Plain substrings with case folding.
struct Rule {
    label: &'static str,
    needles: Vec<&'static str>,
    all: bool,
    meaning: &'static str,
}

fn rules() -> Vec<Rule> {
    vec![
        Rule {
            label: "fairplayd present",
            needles: vec!["fairplayd"],
            all: false,
            meaning: "fairplayd lines exist (the daemon policy keeps fairplayd.H2 since 2026-11-23)",
        },
        Rule {
            label: "fairplayd spawn line",
            needles: vec!["successfully spawned fairplayd", "launchd: fairplayd"],
            all: false,
            meaning: "launchd spawned fairplayd this boot",
        },
        Rule {
            label: "fairplayd error = 3",
            needles: vec!["fairplayd", "error = 3"],
            all: true,
            meaning: "the one-shot failure of the hardware-group daemons (fails at once, no timeout)",
        },
        Rule {
            label: "hang: store chain",
            needles: vec!["hang detected"],
            all: false,
            meaning: "HangTracer hang lines (ioslog health's vocabulary)",
        },
        Rule {
            label: "hang: lockdownd/accountsd",
            needles: vec!["hang detected: lockdownd", "hang detected: accountsd", "hang detected: fairplayd"],
            all: false,
            meaning: "droidvm's evidence: without FairPlayIOKit these hang behind fairplayd",
        },
        Rule {
            label: "AMSErrorDomain",
            needles: vec!["amserrordomain"],
            all: false,
            meaning: "the MediaServices error domain (Code=205: no storefront/network)",
        },
        Rule {
            label: "itunescloudd",
            needles: vec!["itunescloudd"],
            all: false,
            meaning: "the iTunes Store sync daemon's lines",
        },
        Rule {
            label: "amsengagementd",
            needles: vec!["amsengagementd"],
            all: false,
            meaning: "Apple Media Services engagement (in-app messages) daemon",
        },
        Rule {
            label: "storekit",
            needles: vec!["storekit"],
            all: false,
            meaning: "StoreKit framework mention (in-app purchases)",
        },
        Rule {
            label: "App Store app (MobileStore)",
            needles: vec!["mobilestore"],
            all: false,
            meaning: "the App Store app's executable (the acceptance: an installed app runs)",
        },
        Rule {
            label: "oneios-jobs",
            needles: vec!["oneios-jobs:"],
            all: false,
            meaning: "the kernel's enable-list line (which daemons the seed's policy enables)",
        },
        Rule {
            label: "FairPlayIOKit bridge active",
            needles: vec!["oneios-fairplay: fairplayiokit started in software"],
            all: false,
            meaning: "the software FairPlayIOKit bridge's own start line (series 0118) is in the log",
        },
    ]
}

/// One `oneios-fairplay: selector N from NAME: 0x...` line the bridge logged,
/// with the software surface's name when it is one of ours.
pub struct FairplaySelector {
    pub number: u32,
    pub process: String,
    pub result: String,
    pub known: Option<&'static str>,
}

pub struct Report {
    pub hits: Vec<(String, usize, Vec<String>, String)>, /* label, count, first lines, meaning */
    pub selectors: Vec<FairplaySelector>,                /* the bridge's per-selector log lines */
    pub lines: usize,
}

/// Pull the bridge's per-selector accounting out of a log so a staged boot's
/// `oneios-fairplay: selector N from NAME: 0x...` lines become the selector map.
fn fairplay_selectors(text: &str) -> Vec<FairplaySelector> {
    let mut out = Vec::new();
    for line in text.lines() {
        let lower = line.to_lowercase();
        let Some(pos) = lower.find("oneios-fairplay: selector ") else { continue };
        let rest = &lower[pos + "oneios-fairplay: selector ".len()..];
        let num_bytes = rest.chars().take_while(|c| c.is_ascii_digit()).count();
        if num_bytes == 0 {
            continue;
        }
        let number: u32 = rest[..num_bytes].parse().unwrap_or(0);
        // ... from NAME: 0xRESULT
        let from = rest[num_bytes..].find(" from ").map(|i| i + num_bytes + 6).unwrap_or(rest.len());
        let end = rest[from..]
            .find(':')
            .map(|i| from + i)
            .unwrap_or_else(|| rest[from..].find(' ').map(|i| from + i).unwrap_or(rest.len()));
        let process = rest[from..end].trim().to_string();
        let result =
            rest[end..].trim().trim_start_matches(':').trim().split_whitespace().next().unwrap_or("").to_string();
        out.push(FairplaySelector { number, process, result, known: selectors::name(number) });
    }
    out
}

/// Scan one text log for the Store/FairPlay chain.
pub fn scan(text: &str) -> Report {
    let rules = rules();
    let mut hits: Vec<(String, usize, Vec<String>, String)> = Vec::new();
    for r in rules {
        let lower = r.needles.iter().map(|n| n.to_lowercase()).collect::<Vec<_>>();
        let mut count = 0usize;
        let mut first: Vec<String> = Vec::new();
        for line in text.lines() {
            let l = line.to_lowercase();
            let hit = if r.all { lower.iter().all(|n| l.contains(n)) } else { lower.iter().any(|n| l.contains(n)) };
            if hit {
                count += 1;
                if first.len() < 3 {
                    first.push(line.trim().to_string());
                }
            }
        }
        hits.push((r.label.to_string(), count, first, r.meaning.to_string()));
    }
    Report { hits, selectors: fairplay_selectors(text), lines: text.lines().count() }
}

pub fn main(log: &Path) -> i32 {
    let text = std::fs::read_to_string(log);
    match text {
        Err(e) => {
            eprintln!("oneios-tool corefp boot: read {}: {e}", log.display());
            1
        }
        Ok(text) => {
            let rep = scan(&text);
            println!("corefp boot {} ({} lines)", log.display(), rep.lines);
            let any = rep.hits.iter().any(|(_, c, _, _)| *c > 0);
            for (label, count, first, meaning) in rep.hits {
                println!("  {label}: {count}{}", if count == 0 { " (none)" } else { "" });
                for f in first {
                    println!("    {f}");
                }
                if count > 0 {
                    println!("    ({meaning})");
                }
            }
            if !rep.selectors.is_empty() {
                println!("  FairPlayIOKit bridge selectors logged (oneios-fairplay: selector N from NAME: 0x...):");
                for s in &rep.selectors {
                    println!(
                        "    sel {} from {}: {} {}",
                        s.number,
                        s.process,
                        s.result,
                        s.known.map(|k| format!("({k})")).unwrap_or_else(|| "(not answered by this service)".into())
                    );
                }
            }
            if !any && rep.selectors.is_empty() {
                println!("  no Store/FairPlay evidence in this log (nothing to report yet)");
            }
            0
        }
    }
}
