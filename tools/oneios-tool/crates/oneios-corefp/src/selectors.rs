//! The software FairPlayIOKit bridge's selector map, mirrored from
//! `kernel/patches/oneios-hosted/fairplay/OneiOSFairPlay.cpp` (series 0118).
//!
//! The SURFACE below is the recovered wire ABI (ABI-fairplayd.md: fairplayd.H2
//! speaks `IOConnectCallStructMethod` only, 209 call sites; four wire selectors
//! are spilled immediates — 21 the 552-byte in-place workhorse, 22/23
//! NULL-input/byref-out status queries, 26 a 16-byte in-place control op — and
//! the other ~199 selectors are obfuscator-computed, not statically readable).
//! The SHAPES are facts; WHICH operation rides each recovered number is
//! OneiOS's assignment `[U]` until the first staged boot maps fairplayd's real
//! per-operation numbers from the `oneios-fairplay: selector N from NAME` log
//! lines. No Apple numbering is invented. Selectors 6, 9 and 10 of the first
//! provisional table are retired (the bridge has never booted, so no client
//! ever used them); keyseed and verify identity keep their provisional numbers
//! because their shapes (a 32-byte key out for a caller label; a whole blob
//! in) fit none of the recovered frames and no recovered immediate
//! contradicts the small numbers. `kernel/tests/host.sh` checks this table and
//! the kernel's agree, so a remap of either breaks the other instead of
//! silently drifting.

/// Selectors 0-5 are the open/init handshake (succeed, no outputs), like
/// libaks's: a failure would make the client drop and reopen on every call.
pub const HANDSHAKE_MAX: u32 = 5;

/// Selector 7: a 32-byte key derived from the device root for a caller label
/// (KEPT OneiOS number `[U]` — the shape fits no recovered frame).
pub const KEY_SEED: u32 = 7;
/// Selector 8: verify a presented identity blob's self-signature (KEPT OneiOS
/// number `[U]` — the whole-blob input fits no recovered frame).
pub const VERIFY_IDENTITY: u32 = 8;
/// Selector 21 (the recovered 552-byte in-place workhorse): a bag-scoped
/// identity sign — the input frame `[mode][scope-len][scope][request]` parsed
/// from the shared buffer, the 140-byte `OFS1` blob written at its head,
/// out-length byref (mirrors Apple Music's
/// `sign(DataBufferView, IBag, BundleInfoWrapper, byte)`).
pub const SCOPED_SIGN: u32 = 21;
/// Selector 22 (recovered NULL-input/byref-out query): the per-device identity
/// blob — the self-signed `OFP1` certificate, 104 bytes.
pub const DEVICE_IDENTITY: u32 = 22;
/// Selector 23 (recovered NULL-input/byref-out query): hardware info — the NEW
/// operation the AppleMediaServices evidence demands (`AMSFairPlayGetHardwareInfo`:
/// a 24-byte kind-tagged struct, kind in 1..20, gating the global FairPlay
/// context). The kind VALUES are OneiOS's own allocation; the kernel's start
/// self-test sweeps all twenty.
pub const HW_INFO: u32 = 23;
/// Selector 100: adid's Anisette provisioning call into FairPlayIOKit (the S24 Ultra's
/// `in=144 out=144` at `0x10000fd80`). The 144-byte buffer is the same multiplexed FairPlay
/// kernel RPC frame the 552-byte selector 21 stages; the frame's payload gets the self-signed
/// `OFP1` device-identity certificate in place, then the consumed length and a success status at
/// the tail. A small query gets the 4-byte version/status word. It is a provisioning shape, not a
/// content key, so it is answered instead of refused.
pub const PROVISIONING: u32 = 100;

/// Selector 26 (recovered 16-byte in-place control op): the device-type answer
/// — word 0 = the OneiOS device-type code (first-word compatible with the
/// bare-uint32 `AMSFairPlayGetDeviceType` consumer), model prefix when a full
/// frame is offered; never an Apple type code.
pub const DEVICE_TYPE: u32 = 26;

/// The implemented selector map, in selector order: each recovered shape's
/// semantic assignment is ours `[U]`, and the boot log finalizes it.
pub const IMPLEMENTED: &[(u32, &str)] = &[
    (KEY_SEED, "keyseed"),
    (VERIFY_IDENTITY, "verify identity"),
    (SCOPED_SIGN, "scoped identity sign"),
    (DEVICE_IDENTITY, "device identity"),
    (HW_INFO, "hardware info"),
    (DEVICE_TYPE, "device type"),
    (PROVISIONING, "provisioning (adid)"),
];

/// The name of a selector this software bridge knows, for annotating a boot log.
/// `None` for a selector it does not implement (it answers `0xe00002c7`).
pub fn name(selector: u32) -> Option<&'static str> {
    if selector <= HANDSHAKE_MAX {
        return Some("open/init handshake");
    }
    IMPLEMENTED.iter().find(|(s, _)| *s == selector).map(|(_, n)| *n)
}
