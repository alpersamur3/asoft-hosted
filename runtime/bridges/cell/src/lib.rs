// SPDX-License-Identifier: MIT
//! onecell: cellular state parsing, `wifi=cell` uplink verdict, and direct Android Stable AIDL `IRadio*` v2
//! host client for Samsung S24 Ultra `rild` (`docs/cellular.md`).
//!
//! - [`props`], [`registry`], [`isub`], [`uplink`], [`Snapshot`], [`CellUplink`]: re-exported from the
//!   zero-dependency `onecell-parse` crate (shared with `oneios-tool phone sim`).
//! - [`iradio`]: frozen AOSP v2 AIDL descriptors, verified S24 Ultra hashes, transaction codes, and
//!   privacy-safe parcel codecs for `IRadio{Modem,Sim,Network,Data}`.
//! - [`client`]: read-only HAL discovery (`probe_slot`, `probe_config`) and active session binder client
//!   (`RadioClient`) with callback dispatcher, `*_ACK_EXP` wakelock acks, and clean shutdown restore.

pub use onecell_parse::{isub, props, registry, uplink, CellUplink, Snapshot};

pub mod client;
pub mod iradio;
