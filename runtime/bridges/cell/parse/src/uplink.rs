// SPDX-License-Identifier: MIT
//! The phone's default network, from `ip -4 route get 1.1.1.1` run as root: the route a root socket without a
//! mark takes, which is the uplink `runtime/bridges/net/oneios-net.sh` NATs the guest's tap to (its `uplink()`).
//! On this phone netd names its per-network tables after the interface:
//! `1.1.1.1 via 192.168.1.1 dev wlan0 table wlan0 src 192.168.1.41 uid 0` (read 2026-12-05, docs/cellular.md).

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Kind {
    /// One UI's Wi-Fi (`wlan*`)
    Wifi,
    /// a modem data interface (`rmnet_data*`, or `ril.data.intfprefix`)
    Cellular,
    /// anything else (a VPN's tun, USB tethering's rndis, Ethernet)
    Other,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Uplink {
    pub dev: String,
    /// `table NAME` when the route names one
    pub table: Option<String>,
    pub kind: Kind,
}

/// The value after the word `key` in a route line (`dev wlan0` -> `wlan0`).
fn after<'a>(words: &[&'a str], key: &str) -> Option<&'a str> {
    words.iter().position(|w| *w == key).and_then(|i| words.get(i + 1)).copied()
}

/// The kind of interface `dev`; `data_prefix` is `ril.data.intfprefix` when known.
pub fn kind_of(dev: &str, data_prefix: Option<&str>) -> Kind {
    let cellular = match data_prefix {
        Some(p) if !p.is_empty() => dev.starts_with(p),
        _ => false,
    } || dev.starts_with("rmnet")
        || dev.starts_with("ccmni")
        || dev.starts_with("seth_")
        || dev.starts_with("v4-rmnet")
        || dev.starts_with("v4-ccmni");
    if cellular {
        Kind::Cellular
    } else if dev.starts_with("wlan") {
        Kind::Wifi
    } else {
        Kind::Other
    }
}

/// The uplink of `ip -4 route get` output; None for `unreachable`, an error or no `dev`.
pub fn parse_route_get(text: &str, data_prefix: Option<&str>) -> Option<Uplink> {
    let line = text.lines().map(str::trim).find(|l| !l.is_empty())?;
    let words: Vec<&str> = line.split_whitespace().collect();
    if words.first().is_some_and(|w| matches!(*w, "unreachable" | "prohibit" | "blackhole" | "RTNETLINK")) {
        return None;
    }
    let dev = after(&words, "dev")?;
    Some(Uplink {
        dev: dev.to_owned(),
        table: after(&words, "table").map(str::to_owned),
        kind: kind_of(dev, data_prefix),
    })
}
