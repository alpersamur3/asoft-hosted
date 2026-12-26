// SPDX-License-Identifier: MIT
//! virtio-net (VirtIO 1.2, 5.1) for the guest's en0 (C: devices/virtio_net.c), as UniXNU-droidvm's DroidVMVirtioNet.c
//! drives it: VERSION_1 and MAC only, so every packet is one 12-byte virtio_net_hdr_v1 and one frame. Queue 0
//! receives (device to guest), queue 1 transmits. The frames go to a [`NetBackend`]: the tap of net/net.rs, the
//! phone's wlan0 (wifi::wlan), the stand-in radio (wifi::sim).
//!
//! The receive ring has 64 buffers and the guest's worker gives them back in a batch (its kick of queue 0). A frame
//! that finds the ring full waits for that kick, up to [`DATA_WAIT_MS`] (a frame of the Wi-Fi station's own type up to
//! [`CONTROL_WAIT_MS`]), on a condition variable: the backend's receive thread blocks and the host socket's buffer
//! holds what comes meanwhile, as a NIC's ring and its host's queue would. Until 2026-11-23 a data frame was dropped
//! at once (a TCP burst from Wi-Fi while iOS's CPUs were busy: losses, retransmits, pages slow), and a control frame
//! polled for a buffer every millisecond. A frame sent on the guest's own transmit (a DHCP answer of the tap backend,
//! on the vCPU) never waits: the vCPU is what would post the buffers.

use crate::net::{NetBackend, NetConfig, NetOpen, FRAME_MAX};
use std::cell::{Cell, RefCell};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, PoisonError, Weak};
use std::time::{Duration, Instant};
use xh_core::virtio::{self, Device, Info, Viov, Virtio};

const NET_F_MAC: u64 = 1 << 5;
const NET_HDR: usize = 12;
/// A frame of the Wi-Fi station's own type (drivers/net/oneios_wifi_proto.h: scan records, the scan's end, a join's
/// result, AWDL action/data MPDUs) is not traffic that may be dropped when the guest has no buffer free: it waits for
/// one, up to this long. A scan sends as many frames as the receive ring has buffers (64), and the one that was dropped
/// was its end. Jumbo AWDL MPDUs (up to 1600 B) travel on this ethertype up to [`CONTROL_FRAME_MAX`] (1638 B), fitting
/// inside the guest transport's 2048 B DMA buffers while regular Ethernet frames stay capped at [`FRAME_MAX`] (1514 B).
const CONTROL_TYPE: u16 = 0x88b5;
const CONTROL_FRAME_MAX: usize = crate::wifi::proto::OW_AWDL_FRAME_MAX;
pub const CONTROL_WAIT_MS: u64 = 50;
/// How long a data frame waits for the guest to give buffers back before it is dropped.
pub const DATA_WAIT_MS: u64 = 20;

fn is_control(frame: &[u8]) -> bool {
    frame.len() >= 14 && u16::from_be_bytes([frame[12], frame[13]]) == CONTROL_TYPE
}

/// The guest's kicks of the receive queue: an atomic sequence for the lock-free fast path in [`to_guest`], backed by
/// `kicks` + `more` when a frame actually waits for the guest to return buffers.
#[derive(Default)]
struct Posted {
    seq: AtomicU64,
    kicks: Mutex<u64>,
    more: Condvar,
}

/// The receive path's counts (read by the backend's report: wifi::wlan's 60 s line).
#[derive(Default)]
pub struct RxCounts {
    /// frames the guest got
    pub frames: AtomicU64,
    /// frames dropped: the ring stayed full for the whole wait (or the frame did not fit the buffer)
    pub dropped: AtomicU64,
    /// frames that found the ring full and waited (the ones that got a buffer and the ones dropped)
    pub waited: AtomicU64,
    /// the longest wait that ended with a buffer, in microseconds (since the last [`RxCounts::take_longest`])
    pub longest_us: AtomicU64,
}

impl RxCounts {
    pub(super) fn take_waits(&self) -> (u64, u64) {
        (self.waited.swap(0, Ordering::Relaxed), self.take_longest())
    }

    pub fn take_longest(&self) -> u64 {
        self.longest_us.swap(0, Ordering::Relaxed)
    }
}

#[derive(Default)]
struct BatchState {
    depth: usize,
    pending: Option<Weak<Virtio<NetDevice>>>,
}

thread_local! {
    /// Set while the device hands a guest's frame to the backend (on the vCPU): a frame for the guest made there
    /// does not wait for buffers.
    static IN_SEND: Cell<bool> = const { Cell::new(false) };
    /// Coalesces RX queue interrupts across a host receive batch (e.g. one `recvmmsg` burst).
    static RX_BATCH: RefCell<BatchState> = const { RefCell::new(BatchState { depth: 0, pending: None }) };
}

/// RAII scope that coalesces virtio-net RX interrupts: frames pushed while active use `push_quiet` and raise
/// queue 0's interrupt once on drop (or immediately before sleeping when the RX ring is full).
pub struct RxBatch(());

impl RxBatch {
    pub fn new() -> Self {
        RX_BATCH.with(|b| b.borrow_mut().depth += 1);
        Self(())
    }

    /// Raises queue 0's interrupt now if any frames were pushed quietly in the current batch.
    pub fn flush() {
        let pending = RX_BATCH.with(|b| b.borrow_mut().pending.take());
        if let Some(dev) = pending.and_then(|w| w.upgrade()) {
            dev.signal_queue(0);
        }
    }
}

impl Default for RxBatch {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for RxBatch {
    fn drop(&mut self) {
        let pending = RX_BATCH.with(|b| {
            let mut st = b.borrow_mut();
            st.depth = st.depth.saturating_sub(1);
            if st.depth == 0 {
                st.pending.take()
            } else {
                None
            }
        });
        if let Some(dev) = pending.and_then(|w| w.upgrade()) {
            dev.signal_queue(0);
        }
    }
}

/// The device's state.
pub struct NetDevice {
    mac: [u8; 6],
    backend: RefCell<Option<Box<dyn NetBackend>>>,
    posted: Arc<Posted>,
    pub rx: Arc<RxCounts>,
    pub tx_frames: AtomicU64,
}

impl Device for NetDevice {
    fn config_read(&self, _dev: &Virtio<Self>, offset: u32, size: u32) -> u32 {
        let mut config = [0u8; 12]; // mac[6], status (link up), max_virtqueue_pairs
        config[..6].copy_from_slice(&self.mac);
        config[6] = 1;
        config_word(&config, offset, size)
    }

    fn handle(&self, _dev: &Virtio<Self>, queue: u32, _head: u16, iov: &[Viov]) -> Option<u32> {
        if queue != 1 {
            return Some(0);
        }
        let size = virtio::readable_len(iov);
        if !(NET_HDR + 1..=NET_HDR + CONTROL_FRAME_MAX).contains(&size) {
            return Some(0); // empty, or larger than even a jumbo AWDL control frame
        }
        let backend = self.backend.borrow();
        let Some(backend) = backend.as_deref() else { return Some(0) };
        let len = size - NET_HDR;
        if len <= FRAME_MAX {
            let mut frame = [0; FRAME_MAX];
            let frame = &mut frame[..len];
            // The 12-byte VirtIO header is unused here; read_chain skips it even when it spans descriptors.
            if virtio::read_chain(iov, NET_HDR, frame) == len {
                self.send_frame(backend, frame);
            }
        } else {
            self.send_control_frame(backend, iov, len);
        }
        Some(0)
    }

    /// The guest gave receive buffers back (queue 0 is the device's own: `manual`).
    fn kick(&self, _dev: &Virtio<Self>, queue: u32) {
        if queue == 0 {
            let mut k = self.posted.kicks.lock().unwrap_or_else(PoisonError::into_inner);
            *k += 1;
            self.posted.seq.store(*k, Ordering::Release);
            drop(k);
            self.posted.more.notify_all();
        }
    }

    /// Queue 0 honors the guest's `VIRTQ_AVAIL_F_NO_INTERRUPT` flag so active guest RX polling avoids redundant SPIs.
    fn quiet_queues(&self) -> u32 {
        1
    }
}

impl NetDevice {
    #[cold]
    fn send_control_frame(&self, backend: &dyn NetBackend, iov: &[Viov], len: usize) {
        let mut frame = [0; CONTROL_FRAME_MAX];
        let frame = &mut frame[..len];
        if virtio::read_chain(iov, NET_HDR, frame) == len && is_control(frame) {
            self.send_frame(backend, frame);
        }
    }

    fn send_frame(&self, backend: &dyn NetBackend, frame: &[u8]) {
        self.tx_frames.fetch_add(1, Ordering::Relaxed);
        IN_SEND.with(|s| s.set(true));
        let _ = backend.send(frame);
        IN_SEND.with(|s| s.set(false));
    }
}

/// A configuration-space word: `size` bytes (at most 4) at `offset` of `config`, 0 past its end.
pub(crate) fn config_word(config: &[u8], offset: u32, size: u32) -> u32 {
    let (offset, size) = (offset as usize, size as usize);
    if offset >= config.len() || size > config.len() - offset {
        return 0;
    }
    let mut v = [0u8; 4];
    let n = size.min(4);
    v[..n].copy_from_slice(&config[offset..offset + n]);
    u32::from_le_bytes(v)
}

/// A frame for the guest (the backend's thread, or the backend's send answering DHCP on a vCPU). True when the guest
/// got it.
fn to_guest(dev: &Arc<Virtio<NetDevice>>, posted: &Posted, rx: &RxCounts, frame: &[u8]) -> bool {
    let control = is_control(frame);
    let max_len = if control { CONTROL_FRAME_MAX } else { FRAME_MAX };
    if frame.len() > max_len {
        rx.dropped.fetch_add(1, Ordering::Relaxed);
        return false;
    }
    // wifi-ring-wait=0 (docs/switches.md): no wait, the frame is dropped at once (before cbf97ea).
    let wait = if IN_SEND.with(Cell::get) || !crate::switches::wifi().ring_wait {
        Duration::ZERO
    } else {
        Duration::from_millis(if control { CONTROL_WAIT_MS } else { DATA_WAIT_MS })
    };
    let mut iov = [Viov::EMPTY; 4];
    let mut started: Option<Instant> = None;
    let (guard, head, n) = loop {
        // Lock-free sequence snapshot before inspecting the ring: `posted.kicks` is locked only when the ring is full.
        let kicks = posted.seq.load(Ordering::Acquire);
        let guard = dev.lock();
        if let Some((head, n)) = dev.pop(0, &mut iov) {
            break (guard, head, n);
        }
        drop(guard);
        // Wake the guest immediately if quiet-pushed frames are waiting in the used ring so it drains and refills.
        RxBatch::flush();
        let t0 = *started.get_or_insert_with(|| {
            rx.waited.fetch_add(1, Ordering::Relaxed);
            Instant::now()
        });
        let left = wait.saturating_sub(t0.elapsed());
        if left.is_zero() {
            rx.dropped.fetch_add(1, Ordering::Relaxed); // the guest gave no buffer back in time: as a full NIC ring
            return false;
        }
        let k = posted.kicks.lock().unwrap_or_else(PoisonError::into_inner);
        let _ = posted.more.wait_timeout_while(k, left, |k| *k == kicks).unwrap_or_else(PoisonError::into_inner);
    };
    if let Some(t0) = started {
        rx.longest_us.fetch_max(t0.elapsed().as_micros() as u64, Ordering::Relaxed);
    }
    const HDR: [u8; NET_HDR] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0]; // num_buffers = 1
    let hdr_done = virtio::write_chain(&iov[..n], 0, &HDR);
    let body_done = if hdr_done == NET_HDR { virtio::write_chain(&iov[..n], NET_HDR, frame) } else { 0 };
    let done = hdr_done + body_done;
    let ok = hdr_done == NET_HDR && body_done == frame.len();
    if ok {
        rx.frames.fetch_add(1, Ordering::Relaxed);
    } else {
        rx.dropped.fetch_add(1, Ordering::Relaxed);
    }
    let batched = RX_BATCH.with(|b| {
        let mut st = b.borrow_mut();
        if st.depth > 0 {
            if st.pending.is_none() {
                st.pending = Some(Arc::downgrade(dev));
            }
            true
        } else {
            false
        }
    });
    if batched {
        dev.push_quiet(0, head, done as u32);
    } else {
        dev.push(0, head, done as u32);
    }
    drop(guard);
    ok
}

/// "droidvm,net": the device at `base` with its SPI. `open` makes the backend with the device's receive function
/// (`Net::tap_opener()` on the phone; None: the link is up and silent). None when the device cannot be made.
pub fn create(base: u64, spi: u32, config: &NetConfig, open: Option<NetOpen>) -> Option<Arc<Virtio<NetDevice>>> {
    let info = Info { device_id: 1, features: NET_F_MAC, nqueues: 2, manual: 1 };
    let posted = Arc::new(Posted::default());
    let counts = Arc::new(RxCounts::default());
    let device = NetDevice {
        mac: config.guest_mac,
        backend: RefCell::new(None),
        posted: Arc::clone(&posted),
        rx: Arc::clone(&counts),
        tx_frames: AtomicU64::new(0),
    };
    let dev = Virtio::create(base, spi, info, device, "virtio-net").ok()?;
    *LAST.lock().unwrap_or_else(PoisonError::into_inner) = Arc::downgrade(&counts);
    if let Some(open) = open {
        let weak: Weak<Virtio<NetDevice>> = Arc::downgrade(&dev);
        let rx =
            Arc::new(move |frame: &[u8]| weak.upgrade().is_some_and(|dev| to_guest(&dev, &posted, &counts, frame)));
        let backend = open(config, rx);
        *dev.lock().backend.borrow_mut() = backend;
    }
    Some(dev)
}

/// The receive ring of the last device made (there is one en0): the frames that found it full and waited, and the
/// longest wait that got a buffer (microseconds), both since the last call (the Wi-Fi bridge's 60 s line).
pub fn take_ring_waits() -> (u64, u64) {
    let counts = LAST.lock().unwrap_or_else(PoisonError::into_inner).upgrade();
    counts.map_or((0, 0), |c| c.take_waits())
}

static LAST: Mutex<Weak<RxCounts>> = Mutex::new(Weak::new());

#[cfg(test)]
mod tests {
    use super::*;
    use crate::net::RxFn;
    use std::hint::black_box;
    use xh_core::virtio::testing::{install, Driver, GuestRam, RING_BYTES};

    struct NoopBackend(Arc<AtomicU64>);
    impl NetBackend for NoopBackend {
        fn send(&self, frame: &[u8]) -> Result<(), i32> {
            self.0.fetch_add(frame.len() as u64, Ordering::Relaxed);
            black_box(frame[0]);
            Ok(())
        }
    }

    #[test]
    fn transmits_split_header_without_changing_frame_or_jumbo_filter() {
        struct Sink(Arc<Mutex<Vec<Vec<u8>>>>);
        impl NetBackend for Sink {
            fn send(&self, frame: &[u8]) -> Result<(), i32> {
                assert!(IN_SEND.with(Cell::get));
                self.0.lock().unwrap().push(frame.to_vec());
                Ok(())
            }
        }
        install();
        let seen = Arc::new(Mutex::new(Vec::new()));
        let seen_by_backend = Arc::clone(&seen);
        let opener: NetOpen = Box::new(move |_, _| Some(Box::new(Sink(seen_by_backend))));
        let dev = create(0, 46, &NetConfig::default(), Some(opener)).unwrap();
        let ram = GuestRam::new(0x30000);
        let mut drv = Driver::up(dev.clone(), NET_F_MAC, 2, 16, ram.pa(0)).unwrap();
        let submit = |drv: &mut Driver, frame: &[u8]| {
            let start = 0x10000;
            let mut input = vec![0x99; NET_HDR];
            input.extend_from_slice(frame);
            ram.write(start, &input);
            // Header continues across parts 1 and 2, and frame continues across 2 and 3.
            drv.post(
                1,
                &[
                    (ram.pa(start), 7, false),
                    (ram.pa(start + 7), 8, false),
                    (ram.pa(start + 15), (input.len() - 15) as u32, false),
                ],
            );
            assert_eq!(drv.reap(1).map(|(_, used)| used), Some(0));
        };
        let ordinary = (0..FRAME_MAX).map(|i| (i * 17) as u8).collect::<Vec<_>>();
        submit(&mut drv, &ordinary);
        let mut jumbo = vec![0xaa; CONTROL_FRAME_MAX];
        submit(&mut drv, &jumbo); // jumbo without the reserved control EtherType: dropped
        jumbo[12..14].copy_from_slice(&CONTROL_TYPE.to_be_bytes());
        submit(&mut drv, &jumbo);
        let mut oversize = jumbo.clone();
        oversize.push(0xbb);
        submit(&mut drv, &oversize); // even a control packet has a hard limit
        assert!(!IN_SEND.with(Cell::get));
        assert_eq!(*seen.lock().unwrap(), [ordinary, jumbo]);
        assert_eq!(dev.lock().tx_frames.load(Ordering::Relaxed), 2);
    }

    #[test]
    fn rx_batch_coalesces_interrupts_and_flushes_on_drop() {
        install();
        let rx_slot: Arc<Mutex<Option<RxFn>>> = Arc::default();
        let opener: NetOpen = {
            let rx_slot = Arc::clone(&rx_slot);
            Box::new(move |_, rx| {
                *rx_slot.lock().unwrap() = Some(rx);
                Some(Box::new(NoopBackend(Arc::new(AtomicU64::new(0)))) as Box<dyn NetBackend>)
            })
        };
        let dev = create(0, 47, &NetConfig::default(), Some(opener)).unwrap();
        let guest_rx = rx_slot.lock().unwrap().take().unwrap();
        let ram = GuestRam::new(0x30000);
        let mut drv = Driver::up(dev.clone(), NET_F_MAC, 2, 16, ram.pa(0)).unwrap();
        for i in 0..4usize {
            drv.post(0, &[(ram.pa(0x10000 + i * 2048), 2048, true)]);
        }
        let frame = [0x42u8; 64];
        {
            let _batch = RxBatch::new();
            for _ in 0..4 {
                assert!(guest_rx(&frame));
            }
            // No interrupt raised yet while inside RxBatch.
            assert_eq!(dev.mmio_read(0x60, 4), 0);
        }
        // Single interrupt raised on batch drop, with all 4 frames ready in the used ring.
        assert_ne!(dev.mmio_read(0x60, 4) & 1, 0);
        for _ in 0..4 {
            assert_eq!(drv.reap(0).map(|(_, used)| used), Some((NET_HDR + frame.len()) as u32));
        }
        assert!(drv.reap(0).is_none());
    }

    #[test]
    fn rx_batch_flushes_interrupt_before_full_ring_wait() {
        install();
        let rx_slot: Arc<Mutex<Option<RxFn>>> = Arc::default();
        let opener: NetOpen = {
            let rx_slot = Arc::clone(&rx_slot);
            Box::new(move |_, rx| {
                *rx_slot.lock().unwrap() = Some(rx);
                Some(Box::new(NoopBackend(Arc::new(AtomicU64::new(0)))) as Box<dyn NetBackend>)
            })
        };
        let dev = create(0, 48, &NetConfig::default(), Some(opener)).unwrap();
        let guest_rx = rx_slot.lock().unwrap().take().unwrap();
        let ram = GuestRam::new(0x30000);
        let mut drv = Driver::up(dev.clone(), NET_F_MAC, 2, 16, ram.pa(0)).unwrap();
        for i in 0..2usize {
            drv.post(0, &[(ram.pa(0x10000 + i * 2048), 2048, true)]);
        }
        let frame = [0x55u8; 64];
        let delivered = Arc::new(std::sync::atomic::AtomicBool::new(false));
        let delivered_in_sender = Arc::clone(&delivered);
        let sender = std::thread::spawn(move || {
            let _batch = RxBatch::new();
            assert!(guest_rx(&frame));
            assert!(guest_rx(&frame));
            // Ring is now full while `_batch` is still open: sending a 3rd frame must flush the pending
            // interrupt before waiting so the guest wakes, reaps, and refills a buffer.
            let ok = guest_rx(&frame);
            delivered_in_sender.store(ok, Ordering::Release);
            ok
        });
        // Guest waits for the flushed interrupt raised by the 3rd frame's full-ring path (while `_batch` is open).
        let deadline = Instant::now() + Duration::from_secs(2);
        while dev.mmio_read(0x60, 4) & 1 == 0 {
            assert!(Instant::now() < deadline, "RxBatch::flush() did not raise interrupt before full-ring wait");
            std::thread::yield_now();
        }
        assert!(!delivered.load(Ordering::Acquire), "3rd frame must still be waiting until a buffer is returned");
        dev.mmio_write(0x64, 4, 1);
        for _ in 0..2 {
            assert_eq!(drv.reap(0).map(|(_, used)| used), Some((NET_HDR + frame.len()) as u32));
        }
        // Return one fresh RX buffer (kicking queue 0) so the blocked 3rd frame completes.
        drv.post(0, &[(ram.pa(0x14000), 2048, true)]);
        assert!(sender.join().unwrap(), "3rd frame should finish delivery after guest returns a buffer");
        assert!(dev.lock().rx.waited.load(Ordering::Relaxed) >= 1);
        assert_eq!(dev.lock().rx.dropped.load(Ordering::Relaxed), 0);
        // Batch drop raises the interrupt for the 3rd frame.
        assert_ne!(dev.mmio_read(0x60, 4) & 1, 0);
        assert_eq!(drv.reap(0).map(|(_, used)| used), Some((NET_HDR + frame.len()) as u32));
        assert!(drv.reap(0).is_none());
    }

    #[test]
    #[ignore]
    fn bench_net_tx_rx() {
        const ITERS: usize = 50_000;
        const FRAME_LEN: usize = 1400;
        const QN: u16 = 16;
        const BUF: usize = 0x10000;

        install();
        let tx_bytes = Arc::new(AtomicU64::new(0));
        let rx_slot: Arc<Mutex<Option<RxFn>>> = Arc::default();
        let config = NetConfig { guest_mac: [0x02, 0xd7, 0x01, 0x02, 0x03, 0x04], ..NetConfig::default() };
        let open: NetOpen = {
            let tx_bytes = Arc::clone(&tx_bytes);
            let rx_slot = Arc::clone(&rx_slot);
            Box::new(move |_c, rx| {
                *rx_slot.lock().unwrap() = Some(rx);
                Some(Box::new(NoopBackend(tx_bytes)) as Box<dyn NetBackend>)
            })
        };
        let dev = create(0, 41, &config, Some(open)).unwrap();
        let guest_rx = rx_slot.lock().unwrap().take().unwrap();

        let ram = GuestRam::new(BUF + 0x10000);
        assert!(2 * RING_BYTES as usize <= BUF);
        let mut drv = Driver::up(dev.clone(), NET_F_MAC, 2, QN, ram.pa(0)).unwrap();

        let mut frame = vec![0u8; FRAME_LEN];
        frame[..6].copy_from_slice(&[0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee]);
        frame[6..12].copy_from_slice(&config.guest_mac);
        frame[12] = 0x08;
        frame[13] = 0x00;
        for (i, b) in frame[14..].iter_mut().enumerate() {
            *b = (i.wrapping_mul(31) + 7) as u8;
        }

        let tx_off = BUF;
        let rx_off = BUF + 0x4000;
        let tx_pa = ram.pa(tx_off);
        let rx_pa = ram.pa(rx_off);
        let mut tx_pkt = vec![0u8; NET_HDR + FRAME_LEN];
        tx_pkt[NET_HDR..].copy_from_slice(&frame);
        ram.write(tx_off, &tx_pkt);

        // Warmup
        for _ in 0..500 {
            drv.post(1, &[(tx_pa, (NET_HDR + FRAME_LEN) as u32, false)]);
            assert_eq!(drv.reap(1).map(|(_, n)| n), Some(0));
            drv.post(0, &[(rx_pa, 2048, true)]);
            assert!(guest_rx(black_box(&frame)));
            assert_eq!(drv.reap(0).map(|(_, n)| n), Some((NET_HDR + FRAME_LEN) as u32));
        }

        // Benchmark 50,000 TX frames
        let t_tx = Instant::now();
        for _ in 0..ITERS {
            drv.post(1, &[(tx_pa, (NET_HDR + FRAME_LEN) as u32, false)]);
            let used = drv.reap(1).map(|(_, n)| n);
            black_box(used);
        }
        let tx_elapsed = t_tx.elapsed();

        // Benchmark 50,000 RX frames
        let t_rx = Instant::now();
        for _ in 0..ITERS {
            drv.post(0, &[(rx_pa, 2048, true)]);
            let ok = guest_rx(black_box(&frame));
            let used = drv.reap(0).map(|(_, n)| n);
            black_box((ok, used));
        }
        let rx_elapsed = t_rx.elapsed();

        assert!(dev.lock().tx_frames.load(Ordering::Relaxed) >= ITERS as u64);
        assert!(dev.lock().rx.frames.load(Ordering::Relaxed) >= ITERS as u64);
        assert_eq!(dev.lock().rx.dropped.load(Ordering::Relaxed), 0);

        let tx_ms = tx_elapsed.as_secs_f64() * 1e3;
        let rx_ms = rx_elapsed.as_secs_f64() * 1e3;
        let total_ms = tx_ms + rx_ms;
        let mb = (ITERS * FRAME_LEN) as f64 / 1e6;
        let tx_mb_s = mb / tx_elapsed.as_secs_f64();
        let rx_mb_s = mb / rx_elapsed.as_secs_f64();
        println!(
            "BENCH bench_net_tx_rx: {ITERS} TX ({tx_ms:.2} ms, {tx_mb_s:.1} MB/s) + \
             {ITERS} RX ({rx_ms:.2} ms, {rx_mb_s:.1} MB/s) = {total_ms:.2} ms"
        );
    }
}
