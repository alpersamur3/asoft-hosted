// SPDX-License-Identifier: MIT
//! Host-side cellular is not available on this platform.

pub struct Backend;
impl Backend {
    pub fn start(_simulated: bool, _send: super::Callback) -> std::io::Result<Self> {
        Err(std::io::ErrorKind::Unsupported.into())
    }
    pub fn push(&self, _kind: u16, _bytes: &[u8]) {}
    pub fn current(&self, _generation: u64) -> bool {
        false
    }
    pub fn reset(&self) {}
    pub fn close(&self) {}
}
