// SPDX-License-Identifier: MIT
//! net/: the network bridge: the guest's en0 frames to a tap (routed by net/oneios-net.sh, which stays a shell
//! script), the built-in DHCP answer, and the backend trait the virtio-net device and the Wi-Fi bridge share.

pub mod kind; // what a guest frame is, for the bridge's `net: 60 s:` counters
#[allow(clippy::module_inception)] // one C file, one module: net/net.c
pub mod net;

pub use net::{dhcp_reply, on_minute, set_dns_gateway, Net, NetBackend, NetConfig, NetOpen, RxFn, FRAME_MAX};

#[cfg(test)]
pub(crate) mod test_net; // tests/test_bridges.c's test_net
