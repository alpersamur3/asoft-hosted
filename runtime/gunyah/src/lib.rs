// SPDX-License-Identifier: MIT
//! Opt-in hypervisor-agnostic (`crosvm` on `/dev/kvm` primary, Qualcomm `/dev/gunyah` workaround) native EL1 XNU
//! runner for OneiOS bridged to Project Treble host HALs (Session ABI 1, clean-room MIT).
//!
//! `xnuhost` remains the untouched default on Galaxy S24 Ultra. `oneios-gunyah` provides read-only host readiness
//! probing, strict locked-firmware preflight safety, deterministic `crosvm run` command planning, and an event-driven
//! (`poll(2)` + self-pipe + `inotify`) Session ABI 1 supervisor with zero `sleep` or polling loops.

pub mod config;
pub mod crosvm;
pub mod imageset;
pub mod session;

#[cfg(test)]
mod tests;

/// Clean guest shutdown or successful probe/check/dry-run.
pub const EXIT_OK: i32 = 0;
/// Unexpected runtime or I/O failure.
pub const EXIT_ERROR: i32 = 1;
/// Preflight refusal (locked firmware, unsupported host, invalid CLI/config, missing image files).
pub const EXIT_REFUSED: i32 = 2;
/// Guest/hypervisor child exited with non-zero status.
pub const EXIT_GUEST_FAIL: i32 = 4;
