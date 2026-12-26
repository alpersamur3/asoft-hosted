// SPDX-License-Identifier: MIT
//! `dumpsys isub` (SubscriptionManagerService): counts only. The dump prints every SIM and eSIM profile the phone
//! ever saw with its ICCID, IMSI and number (partly masked); none of that is kept here: only how many subscriptions
//! are active and stored, how many are eSIM profiles (`isEmbedded=1`), the slot of each active one and the default
//! and active data subscription ids.

/// An active subscription: where it is, and whether it is an eSIM profile.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ActiveSub {
    /// `simSlotIndex` (0-based; -1 when the dump has none)
    pub slot: i32,
    pub embedded: bool,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Subs {
    /// `Active modem count=`
    pub modems: Option<u32>,
    pub active: Vec<ActiveSub>,
    /// every subscription record of "All subscriptions:"
    pub stored: u32,
    /// of those, eSIM profiles
    pub stored_embedded: u32,
    /// `defaultDataSubId=` (-1: none)
    pub default_data_sub: Option<i64>,
    /// `activeDataSubId=`
    pub active_data_sub: Option<i64>,
    /// `Euicc enabled=`: the phone has an eUICC and EuiccManager is on
    pub euicc_enabled: Option<bool>,
}

/// The value of ` key=` inside a record line, up to the next space or `]`.
fn record_field<'a>(line: &'a str, key: &str) -> Option<&'a str> {
    let pat = format!(" {key}=");
    let at = line.find(&pat)? + pat.len();
    let rest = &line[at..];
    let end = rest.find([' ', ']']).unwrap_or(rest.len());
    Some(&rest[..end])
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Section {
    Head,
    Active,
    All,
    After,
}

impl Subs {
    /// False when no `dumpsys isub` was read (an iOS session: zygote is stopped, the service is gone): the counts are
    /// then unknown, not zero.
    pub fn known(&self) -> bool {
        self.modems.is_some() || self.euicc_enabled.is_some() || self.stored > 0 || !self.active.is_empty()
    }

    /// `N active eSIM / N stored eSIM profiles (N total stored)`, or why the counts are unknown.
    pub fn esim_counts(&self) -> String {
        if !self.known() {
            return "eSIM profile counts unknown (no dumpsys isub: Android's telephony is stopped in an iOS session; `phone sim esim` beside One UI counts them)".into();
        }
        format!(
            "{} active eSIM / {} stored eSIM profiles ({} total stored)",
            self.active_embedded(),
            self.stored_embedded,
            self.stored
        )
    }

    pub fn parse(text: &str) -> Subs {
        let mut subs = Subs::default();
        let mut section = Section::Head;
        for raw in text.lines() {
            let line = raw.trim();
            if line == "Active subscriptions:" {
                section = Section::Active;
                continue;
            }
            // Only the service's own list: SubscriptionDatabaseManager's section later in the dump prints the same
            // records again under an indented "All subscriptions:" (32 records for 16 on the owner's phone).
            if line == "All subscriptions:" {
                if matches!(section, Section::Head | Section::Active) {
                    section = Section::All;
                }
                continue;
            }
            if let Some(v) = line.strip_prefix("Euicc enabled=") {
                subs.euicc_enabled = Some(v.trim() == "true");
                continue;
            }
            let record = line.starts_with("[SubscriptionInfoInternal:");
            match section {
                Section::Head => {
                    if let Some(v) = line.strip_prefix("Active modem count=") {
                        subs.modems = v.trim().parse().ok();
                    } else if let Some(v) = line.strip_prefix("defaultDataSubId=") {
                        subs.default_data_sub = v.trim().parse().ok();
                    } else if let Some(v) = line.strip_prefix("activeDataSubId=") {
                        subs.active_data_sub = v.trim().parse().ok();
                    }
                }
                Section::Active if record => subs.active.push(ActiveSub {
                    slot: record_field(line, "simSlotIndex").and_then(|v| v.parse().ok()).unwrap_or(-1),
                    embedded: record_field(line, "isEmbedded") == Some("1"),
                }),
                Section::All if record => {
                    subs.stored += 1;
                    if record_field(line, "isEmbedded") == Some("1") {
                        subs.stored_embedded += 1;
                    }
                }
                // The first non-record, non-empty line after the records ends the list.
                Section::All if !line.is_empty() => section = Section::After,
                _ => {}
            }
        }
        subs
    }

    pub fn active_embedded(&self) -> usize {
        self.active.iter().filter(|s| s.embedded).count()
    }
}
