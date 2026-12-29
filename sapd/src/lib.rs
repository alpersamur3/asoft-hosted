//! sapd — the App Store's action signature, made on the phone.
//!
//! A small HTTP service around the SAP (Mescal) signing engine that ipatool
//! v2.7.0's `internal/sap` package implements. The engine runs Apple's x86-64
//! CoreFP (from a macOS 10.9 update) in the Unicorn emulator and does the SAP
//! setup handshake with Apple once; after that it signs whatever it is given,
//! so the App Store / Weather storefront chain can put a real
//! `X-Apple-ActionSignature` on its requests and the catalog can be browsed
//! without an Apple ID.
//!
//! This is a clean Rust port of the reference Go engine's protocol state
//! machine (same phases, same numbers, same honest boundary), written for
//! OneiOS: no Go in the tree, no Python, and **no Apple code in the
//! repository** — the four pinned Apple files (CoreFP, CommerceKit,
//! CommerceCore, CoreFP.icxs) and the Unicorn build output live only in
//! git-ignored `out/` (docs/sapd.md). The engine is a *signer*, not a DRM
//! bypass: it produces the signature Apple's software would produce on a
//! recognized device, and Apple's servers still decide what that signature may
//! buy. Content decryption, playback licenses and purchase bypass stay gated by
//! Apple's server-side device recognition and are not attempted.
//!
//! Layout (the reference engine's module map, ported):
//! - [`assets`]: the four pinned Apple files, fetched from Apple's update
//!   package server, verified by size and SHA-256, cached under the binary's
//!   `sapd-home` (the `xar` and `cpio` readers it needs);
//! - [`machimage`]: load Apple's x86-64 Mach-O images (fat slice, segments,
//!   symbol table, export trie, dyld rebase/bind opcodes) and relocate them
//!   into the emulated guest;
//! - [`unicorn`]: the Unicorn C API bindings (uc_*) and the engine wrapper;
//! - [`machine`]: the SAP guest — memory regions, scratch space, SysV call
//!   convention, the entry points (initialize/exchange/sign/teardown/dispose)
//!   and the shim services the Apple binaries import;
//! - [`protocol`]: the SAP setup protocol (certificate GET, setup POST);
//! - [`signer`]: `Signer` — assets + machine + initialize + setup handshake,
//!   then `sign` (the reference `signer_local.go`);
//! - [`service`]: the HTTP surface (`POST /sign`, `GET /healthz`) on
//!   `127.0.0.1:8099` only.

pub mod assets;
pub mod cpio;
pub mod httpc;
pub mod machimage;
pub mod machine;
pub mod protocol;
pub mod resolve;
pub mod service;
pub mod shims;
pub mod signer;
pub mod unicorn;
pub mod xar;

/// SAP protocol version the engine speaks (the reference `supportedVersion`).
pub const SAP_VERSION: u32 = 200;

/// The phone's SAP hardware ID: `0x02` + a marker string. The reference uses
/// `0x02 + "HKIOS"`; OneiOS uses its own marker. It is OneiOS's own identifier,
/// never an Apple device serial.
pub const SAP_HARDWARE_ID: &[u8] = &[0x02, b'O', b'N', b'E', b'I', b'O', b'S'];

/// The SAP setup endpoint (Apple's server; the reference's `SetupURL`).
pub const SAP_SETUP_URL: &str = "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy";

/// The SAP setup certificate endpoint (Apple's server; the reference's `CertificateURL`).
pub const SAP_CERTIFICATE_URL: &str = "https://s.mzstatic.com/sap/setupCert.plist";

/// The user-agent the protocol and asset fetches send.
pub const DEFAULT_USER_AGENT: &str = "OneiOS sapd/0.1 (SAP client)";

/// A result alias for the crate.
pub type Result<T> = std::result::Result<T, anyhow::Error>;

/// Round `value` up to the next multiple of `alignment` (a power of two).
pub(crate) fn align(value: u64, alignment: u64) -> u64 {
    (value + alignment - 1) & !(alignment - 1)
}
