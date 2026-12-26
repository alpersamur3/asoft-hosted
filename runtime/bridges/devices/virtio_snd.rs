// SPDX-License-Identifier: MIT
//! virtio-snd (VirtIO 1.2, 5.14) for the guest's speaker and microphone (C: devices/virtio_snd.c), as UniXNU-droidvm's
//! DroidVMVirtioSnd.c drives it: stream 0 is the output (48 kHz S16 stereo), stream 1 the input (48 kHz S16 mono),
//! periods of 240 frames. Queues: 0 control, 1 event (unused), 2 transmit, 3 receive. Output periods go to the backend
//! as they arrive (the guest's audio engine paces them); a capture thread fills the receive buffers the guest has
//! posted with what the backend recorded.

use super::virtio_net::config_word;
use crate::audio::AudioBackend;
use std::cell::{Cell, RefCell};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Arc, Weak};
use std::time::Duration;
use xh_core::bytes::le;
use xh_core::virtio::{self, Device, Info, Viov, Virtio};

const Q_CONTROL: u32 = 0;
const Q_EVENT: u32 = 1;
const Q_TX: u32 = 2;
const Q_RX: u32 = 3;
const R_PCM_INFO: u32 = 0x0100;
const R_PCM_SET_PARAMS: u32 = 0x0101;
const R_PCM_PREPARE: u32 = 0x0102;
const R_PCM_RELEASE: u32 = 0x0103;
const R_PCM_START: u32 = 0x0104;
const R_PCM_STOP: u32 = 0x0105;
const S_OK: u32 = 0x8000;
const S_BAD_MSG: u32 = 0x8001;
const S_NOT_SUPP: u32 = 0x8002;
const S_IO_ERR: u32 = 0x8003;
const FMT_S16: u8 = 5;
const RATE_48000: u8 = 7;
const D_OUTPUT: usize = 0;
const D_INPUT: usize = 1;
const PERIOD_FRAMES: usize = 240;
/// struct virtio_snd_pcm_info: hda_fn_nid, features (u32), formats, rates (u64), direction, channels_min/max, padding[5].
const PCM_INFO: u32 = 32;
/// struct virtio_snd_pcm_set_params: code, stream_id, buffer_bytes, period_bytes, features, channels, format, rate.
const SET_PARAMS: usize = 24;

/// The device's state.
pub struct SndDevice {
    backend: Arc<dyn AudioBackend>,
    running: [AtomicBool; 2],
    channels: [Cell<u8>; 2],
    /// Counts the capture threads: one sees a newer number and ends (a stop does not wait for it: the transport's
    /// lock, which the stop holds, is what it may be waiting on).
    capture_gen: Arc<AtomicU32>,
    capture: RefCell<Option<std::thread::JoinHandle<()>>>,
    me: RefCell<Weak<Virtio<SndDevice>>>,
    pub tx_periods: AtomicU64,
    pub rx_periods: AtomicU64,
    pub rx_dropped: AtomicU64,
}

/// The capture thread: a full period from the backend into each receive buffer the guest posted, with one line when it ends (fix-mic-open-thread, 2026-12-06; stays on, one line a recording): why
/// it ended, the periods it gave the guest, those it had no free buffer for, and how long it ran. S24 Ultra Boot 15b had
/// no line of xnuhost's side of a recording: the guest saw 0 receive periods while the helper had sent 308.
fn capture(weak: Weak<Virtio<SndDevice>>, backend: Arc<dyn AudioBackend>, gen: Arc<AtomicU32>, mine: u32) {
    let t0 = std::time::Instant::now();
    let (mut given, mut no_buffer, mut reads) = (0u64, 0u64, 0u64);
    let why = capture_loop(&weak, &*backend, &gen, mine, &mut given, &mut no_buffer, &mut reads);
    crate::br_info!(
        "virtio-snd: microphone capture ended ({why}) after {:.1} s: {given} periods to the guest, {no_buffer} with no free buffer, {reads} reads from the helper",
        t0.elapsed().as_secs_f64()
    );
}

fn capture_loop(
    weak: &Weak<Virtio<SndDevice>>,
    backend: &dyn AudioBackend,
    gen: &AtomicU32,
    mine: u32,
    given: &mut u64,
    no_buffer: &mut u64,
    reads: &mut u64,
) -> &'static str {
    let mut pcm = [0i16; PERIOD_FRAMES];
    let mut have = 0usize;
    loop {
        // The backend blocks until frames are recorded (or returns 0 on poll timeout / -EPIPE on helper exit).
        let got = backend.read(&mut pcm[have..]);
        if got > 0 {
            *reads += 1;
        }
        let Some(dev) = weak.upgrade() else { return "the device is gone" };
        let g = dev.lock();
        if gen.load(Ordering::Acquire) != mine || !g.running[D_INPUT].load(Ordering::Acquire) {
            return "the guest stopped it";
        }
        if got == -libc::EPIPE {
            return "the helper closed its socket";
        }
        if got <= 0 {
            drop(g);
            drop(dev);
            if got < 0 {
                std::thread::sleep(Duration::from_millis(5));
            }
            continue;
        }
        have += (got as usize).min(PERIOD_FRAMES - have);
        if have < PERIOD_FRAMES {
            continue; // accumulate a complete 240-frame period instead of zero-padding gaps
        }
        have = 0;
        let mut iov = [Viov::EMPTY; 4];
        let Some((head, n)) = dev.pop(Q_RX, &mut iov) else {
            g.rx_dropped.fetch_add(1, Ordering::Relaxed);
            *no_buffer += 1;
            continue;
        };
        // header (readable), data (writable), status (writable, 8 bytes: status, latency)
        let channels = usize::from(g.channels[D_INPUT].get().max(1));
        let mut written = 0u32;
        let parts = &iov[..n];
        for (i, part) in parts.iter().enumerate().filter(|(_, p)| p.writable()) {
            if i + 1 < n {
                // the data part
                let frames = (part.len() as usize / (2 * channels)).min(PERIOD_FRAMES);
                let bytes = frames * channels * 2;
                if channels == 1 {
                    #[cfg(target_endian = "little")]
                    {
                        // SAFETY: `pcm[..frames]` is a live slice of little-endian `i16` samples.
                        let raw = unsafe { std::slice::from_raw_parts(pcm.as_ptr().cast::<u8>(), bytes) };
                        part.write_at(0, raw);
                    }
                    #[cfg(not(target_endian = "little"))]
                    {
                        let mut out = [0u8; PERIOD_FRAMES * 2];
                        for (dst, &s) in out[..bytes].chunks_exact_mut(2).zip(&pcm[..frames]) {
                            dst.copy_from_slice(&s.to_le_bytes());
                        }
                        part.write_at(0, &out[..bytes]);
                    }
                } else if channels == 2 {
                    let mut out = [0u8; PERIOD_FRAMES * 4];
                    for (dst, &s) in out[..bytes].as_chunks_mut::<4>().0.iter_mut().zip(&pcm[..frames]) {
                        let le = s.to_le_bytes();
                        dst[0] = le[0];
                        dst[1] = le[1];
                        dst[2] = le[0];
                        dst[3] = le[1];
                    }
                    part.write_at(0, &out[..bytes]);
                } else {
                    let mut out = Vec::with_capacity(bytes);
                    for &s in &pcm[..frames] {
                        for _ in 0..channels {
                            out.extend_from_slice(&s.to_le_bytes());
                        }
                    }
                    part.write_at(0, &out);
                }
                written += bytes as u32;
            } else if part.len() >= 8 {
                let mut status = [0u8; 8];
                status[..4].copy_from_slice(&S_OK.to_le_bytes());
                part.write_at(0, &status);
                written += 8;
            }
        }
        g.rx_periods.fetch_add(1, Ordering::Relaxed);
        *given += 1;
        dev.push(Q_RX, head, written);
    }
}

impl SndDevice {
    /// Gives back the receive buffers the guest posted (a stopped stream returns what it holds).
    fn return_rx(dev: &Virtio<SndDevice>) {
        let mut iov = [Viov::EMPTY; 4];
        while let Some((head, _)) = dev.pop(Q_RX, &mut iov) {
            dev.push(Q_RX, head, 0);
        }
    }

    fn pcm_command(&self, dev: &Virtio<SndDevice>, code: u32, stream: u32) -> u32 {
        if stream > 1 {
            return S_BAD_MSG;
        }
        let output = stream == 0;
        let d = if output { D_OUTPUT } else { D_INPUT };
        match code {
            R_PCM_PREPARE | R_PCM_RELEASE => S_OK,
            R_PCM_START => {
                if self.running[d].load(Ordering::Acquire) {
                    return S_OK;
                }
                let channels = match self.channels[d].get() {
                    0 if output => 2,
                    0 => 1,
                    n => n,
                };
                if self.backend.start(output, 48000, channels.into()).is_err() {
                    return S_IO_ERR;
                }
                self.running[d].store(true, Ordering::Release);
                // A thread that ended by itself (the helper closed its socket) no longer counts: it was kept and stopped
                // every later recording from getting a capture thread.
                if !output && self.capture.borrow().as_ref().is_none_or(|t| t.is_finished()) {
                    let mine = self.capture_gen.fetch_add(1, Ordering::AcqRel) + 1;
                    let (weak, backend, gen) =
                        (self.me.borrow().clone(), Arc::clone(&self.backend), Arc::clone(&self.capture_gen));
                    match xh_core::thread::spawn("snd-capture", move || capture(weak, backend, gen, mine)) {
                        Ok(t) => *self.capture.borrow_mut() = Some(t),
                        Err(e) => {
                            // was silent: the guest's microphone then ran with every period empty
                            crate::br_error!("virtio-snd: microphone: no capture thread: {e}");
                            self.running[d].store(false, Ordering::Release);
                            let _ = self.backend.stop(output);
                            return S_IO_ERR;
                        }
                    }
                }
                S_OK
            }
            R_PCM_STOP => {
                if !self.running[d].load(Ordering::Acquire) {
                    return S_OK;
                }
                self.running[d].store(false, Ordering::Release);
                let _ = self.backend.stop(output);
                if !output {
                    // The capture thread ends at its next period (it takes the device's lock, which this holds).
                    self.capture_gen.fetch_add(1, Ordering::AcqRel);
                    self.capture.borrow_mut().take();
                    SndDevice::return_rx(dev);
                }
                S_OK
            }
            _ => S_NOT_SUPP,
        }
    }

    fn control(&self, dev: &Virtio<SndDevice>, iov: &[Viov]) -> Option<u32> {
        let mut request = [0u8; 64];
        let size = virtio::read_chain(iov, 0, &mut request);
        let reply = iov.iter().find(|p| p.writable())?;
        if reply.len() < 4 || size < 4 {
            return Some(0);
        }
        let code = le::u32(&request, 0);
        let mut status = S_NOT_SUPP;
        let mut written = 4u32;
        if code == R_PCM_INFO && size >= 16 {
            let (first, count, each) = (le::u32(&request, 4), le::u32(&request, 8), le::u32(&request, 12));
            if u64::from(first) + u64::from(count) > 2
                || each < PCM_INFO
                || u64::from(reply.len()) < 4 + u64::from(count) * u64::from(each)
            {
                status = S_BAD_MSG;
            } else {
                reply.fill(0, 0, (4 + count * each) as usize);
                for i in 0..count {
                    let output = first + i == 0;
                    let mut info = [0u8; PCM_INFO as usize];
                    info[8..16].copy_from_slice(&(1u64 << FMT_S16).to_le_bytes());
                    info[16..24].copy_from_slice(&(1u64 << RATE_48000).to_le_bytes());
                    info[24] = if output { D_OUTPUT as u8 } else { D_INPUT as u8 };
                    info[25] = if output { 2 } else { 1 };
                    info[26] = info[25];
                    reply.write_at((4 + i * each) as usize, &info);
                }
                written = 4 + count * each;
                status = S_OK;
            }
        } else if code == R_PCM_SET_PARAMS && size >= SET_PARAMS {
            let stream = le::u32(&request, 4);
            let (channels, format, rate) = (request[20], request[21], request[22]);
            let output = stream == 0;
            status = if stream > 1 || format != FMT_S16 || rate != RATE_48000 || channels != if output { 2 } else { 1 }
            {
                S_NOT_SUPP
            } else {
                self.channels[if output { D_OUTPUT } else { D_INPUT }].set(channels);
                S_OK
            };
        } else if (R_PCM_PREPARE..=R_PCM_STOP).contains(&code) && size >= 8 {
            status = self.pcm_command(dev, code, le::u32(&request, 4));
        }
        reply.write_at(0, &status.to_le_bytes());
        Some(written)
    }

    fn transmit(&self, iov: &[Viov]) -> Option<u32> {
        // Header { stream_id } then PCM (readable), then the status (writable).
        let mut stream = None;
        let mut stack_pcm = [0i16; 1024];
        for part in iov {
            if part.writable() {
                if part.len() >= 8 {
                    let mut status = [0u8; 8];
                    status[..4].copy_from_slice(&S_OK.to_le_bytes());
                    part.write_at(0, &status);
                    return Some(8);
                }
                continue;
            }
            let offset = if stream.is_none() {
                let mut header = [0; 4];
                if part.read_at(0, &mut header) != header.len() {
                    return Some(0);
                }
                stream = Some(u32::from_le_bytes(header));
                header.len()
            } else {
                0
            };
            if stream == Some(0) && self.running[D_OUTPUT].load(Ordering::Acquire) {
                let sample_count = ((part.len() as usize - offset) / 4) * 2;
                if sample_count == 0 {
                    continue;
                }
                let mut heap_pcm;
                let pcm = if sample_count <= stack_pcm.len() {
                    &mut stack_pcm[..sample_count]
                } else {
                    heap_pcm = vec![0i16; sample_count];
                    &mut heap_pcm[..]
                };
                read_output_pcm(part, offset, pcm);
                let _ = self.backend.write(pcm);
                self.tx_periods.fetch_add(1, Ordering::Relaxed);
            }
        }
        Some(0)
    }
}

// Copy into host-owned aligned storage directly, never borrow guest memory as i16. Each call receives
// complete stereo frames within one descriptor, just as before; a short tail is deliberately ignored.
fn read_output_pcm(part: &Viov, offset: usize, pcm: &mut [i16]) {
    // SAFETY: all bit patterns are valid i16s; the byte view covers only this initialized, exclusive
    // host slice and ends before the samples are read. Viov::read_at bounds the guest read.
    let bytes = unsafe { std::slice::from_raw_parts_mut(pcm.as_mut_ptr().cast::<u8>(), std::mem::size_of_val(pcm)) };
    let copied = part.read_at(offset, bytes);
    debug_assert_eq!(copied, bytes.len());
    #[cfg(not(target_endian = "little"))]
    for sample in pcm {
        *sample = i16::from_le(*sample);
    }
}

impl Device for SndDevice {
    fn config_read(&self, _dev: &Virtio<Self>, offset: u32, size: u32) -> u32 {
        const CONFIG: [u8; 12] = [0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0]; // jacks, streams, chmaps
        config_word(&CONFIG, offset, size)
    }

    fn handle(&self, dev: &Virtio<Self>, queue: u32, _head: u16, iov: &[Viov]) -> Option<u32> {
        match queue {
            Q_CONTROL => self.control(dev, iov),
            Q_TX => self.transmit(iov),
            _ => Some(0),
        }
    }

    fn reset(&self, dev: &Virtio<Self>) {
        let _ = self.pcm_command(dev, R_PCM_STOP, 0);
        let _ = self.pcm_command(dev, R_PCM_STOP, 1);
    }
}

/// "droidvm,virtio-snd": one output stream (48 kHz S16 stereo) and one input stream (48 kHz S16 mono), 240-frame
/// periods, as DroidVMVirtioSnd.c asks. None when the device cannot be made.
pub fn create(base: u64, spi: u32, backend: Arc<dyn AudioBackend>) -> Option<Arc<Virtio<SndDevice>>> {
    let info = Info { device_id: 25, nqueues: 4, manual: 1 << Q_EVENT | 1 << Q_RX, ..Info::default() };
    let device = SndDevice {
        backend,
        running: Default::default(),
        channels: Default::default(),
        capture_gen: Arc::new(AtomicU32::new(0)),
        capture: RefCell::new(None),
        me: RefCell::new(Weak::new()),
        tx_periods: AtomicU64::new(0),
        rx_periods: AtomicU64::new(0),
        rx_dropped: AtomicU64::new(0),
    };
    let dev = Virtio::create(base, spi, info, device, "virtio-snd").ok()?;
    *dev.lock().me.borrow_mut() = Arc::downgrade(&dev);
    Some(dev)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::hint::black_box;
    use std::sync::{Condvar, Mutex};
    use std::time::Instant;
    use xh_core::virtio::testing::{install, Driver, GuestRam, RING_BYTES};

    #[derive(Default)]
    struct BenchAudio {
        tx_frames: AtomicU64,
        rx_gate: (Mutex<(usize, bool)>, Condvar),
    }

    impl BenchAudio {
        fn grant_rx(&self, n: usize) {
            let mut g = self.rx_gate.0.lock().unwrap();
            g.0 += n;
            self.rx_gate.1.notify_one();
        }
    }

    impl AudioBackend for BenchAudio {
        fn start(&self, output: bool, rate: u32, channels: u32) -> Result<(), i32> {
            if rate == 48000 && channels == if output { 2 } else { 1 } {
                if !output {
                    let mut g = self.rx_gate.0.lock().unwrap();
                    g.1 = false;
                }
                Ok(())
            } else {
                Err(libc::EINVAL)
            }
        }

        fn stop(&self, output: bool) -> Result<(), i32> {
            if !output {
                let mut g = self.rx_gate.0.lock().unwrap();
                g.1 = true;
                self.rx_gate.1.notify_all();
            }
            Ok(())
        }

        fn write(&self, pcm: &[i16]) -> usize {
            black_box(pcm[0]);
            self.tx_frames.fetch_add((pcm.len() / 2) as u64, Ordering::Relaxed);
            pcm.len() / 2
        }

        fn read(&self, pcm: &mut [i16]) -> i32 {
            let mut g = self.rx_gate.0.lock().unwrap();
            while g.0 == 0 && !g.1 {
                g = self.rx_gate.1.wait(g).unwrap();
            }
            if g.1 {
                return 0;
            }
            g.0 -= 1;
            drop(g);
            for (i, s) in pcm.iter_mut().enumerate() {
                *s = (i as i16).wrapping_mul(17);
            }
            pcm.len() as i32
        }
    }

    fn u32s(words: &[u32]) -> Vec<u8> {
        words.iter().flat_map(|w| w.to_le_bytes()).collect()
    }

    #[test]
    fn transmit_preserves_stereo_frames_and_completion() {
        #[derive(Default)]
        struct Sink(Mutex<Vec<Vec<i16>>>);
        impl AudioBackend for Sink {
            fn start(&self, _: bool, _: u32, _: u32) -> Result<(), i32> {
                Ok(())
            }
            fn stop(&self, _: bool) -> Result<(), i32> {
                Ok(())
            }
            fn read(&self, _: &mut [i16]) -> i32 {
                0
            }
            fn write(&self, pcm: &[i16]) -> usize {
                self.0.lock().unwrap().push(pcm.to_vec());
                pcm.len() / 2
            }
        }
        install();
        let sink = Arc::new(Sink::default());
        let dev = create(0, 45, Arc::clone(&sink) as Arc<dyn AudioBackend>).unwrap();
        let snd = dev.lock();
        let mut pcm = vec![i16::MIN, -1234, i16::MAX, 257];
        let large = (0..1280).map(|n| (n as i16).wrapping_mul(97)).collect::<Vec<_>>();
        let mut header_and_pcm = 0u32.to_le_bytes().to_vec();
        header_and_pcm.extend(pcm.iter().flat_map(|s| s.to_le_bytes()));
        header_and_pcm.push(0xff); // not part of a full stereo frame
        let mut large_bytes = large.iter().flat_map(|s| s.to_le_bytes()).collect::<Vec<_>>();
        let mut status = [0xff; 8];
        fn part(buf: &mut [u8], writable: bool) -> Viov {
            // SAFETY: the caller keeps each slice live and unaliased for the synchronous transfer.
            // Only the separate status buffer is device-writable.
            unsafe { Viov::from_raw(buf.as_mut_ptr(), buf.len() as u32, writable) }
        }

        assert_eq!(snd.transmit(&[part(&mut header_and_pcm[..3], false), part(&mut status, true)]), Some(0));
        assert_eq!(status, [0xff; 8]);
        assert_eq!(snd.transmit(&[part(&mut header_and_pcm, false), part(&mut status, true)]), Some(8));
        assert!(sink.0.lock().unwrap().is_empty());
        snd.running[D_OUTPUT].store(true, Ordering::Release);
        assert_eq!(
            snd.transmit(&[part(&mut header_and_pcm, false), part(&mut large_bytes, false), part(&mut status, true)]),
            Some(8)
        );
        assert_eq!(status, [0, 0x80, 0, 0, 0, 0, 0, 0]);
        assert_eq!(*sink.0.lock().unwrap(), [std::mem::take(&mut pcm), large]);
        assert_eq!(snd.tx_periods.load(Ordering::Relaxed), 2);
    }

    #[test]
    #[ignore]
    fn bench_snd_transmit_capture() {
        const TX_ITERS: usize = 50_000;
        const RX_ITERS: usize = 50_000;
        const RX_BATCH: usize = 32;
        const QN: u16 = 128; // >= RX_BATCH * 3 descriptors
        const BUF: usize = 0x10000;

        install();
        let audio = Arc::new(BenchAudio::default());
        let dev = create(0, 42, Arc::clone(&audio) as Arc<dyn AudioBackend>).unwrap();

        let ram = GuestRam::new(BUF + 0x40000);
        assert!(4 * RING_BYTES as usize <= BUF);
        let mut drv = Driver::up(dev.clone(), 0, 4, QN, ram.pa(0)).unwrap();

        let slot_off = |i: usize| BUF + i * 0x800; // 2 KiB per slot
        let slot_pa = |i: usize| ram.pa(slot_off(i));

        let control = |drv: &mut Driver, request: &[u8], reply_len: u32| -> u32 {
            ram.write(slot_off(0), request);
            ram.fill(slot_off(1), 0, reply_len as usize);
            drv.post(Q_CONTROL, &[(slot_pa(0), request.len() as u32, false), (slot_pa(1), reply_len, true)]);
            assert!(drv.reap(Q_CONTROL).is_some_and(|(_, n)| n >= 4));
            ram.u32(slot_off(1))
        };

        let set_params = |stream: u32, period_bytes: u32, channels: u8| {
            let mut p = u32s(&[R_PCM_SET_PARAMS, stream, 15360, period_bytes, 0]);
            p.extend([channels, FMT_S16, RATE_48000, 0]);
            p
        };

        // Configure & start output stream 0 (stereo 48 kHz S16, 960 B / 5 ms period)
        assert_eq!(control(&mut drv, &set_params(0, 960, 2), 4), S_OK);
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_PREPARE, 0]), 4), S_OK);
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_START, 0]), 4), S_OK);

        // Prepare TX period buffers (slots 2, 3, 4)
        let period: Vec<i16> = (0..480).map(|i| (i as i16).wrapping_mul(31)).collect();
        let pcm_bytes: Vec<u8> = period.iter().flat_map(|s| s.to_le_bytes()).collect();
        assert_eq!(pcm_bytes.len(), 960);
        ram.write(slot_off(2), &0u32.to_le_bytes());
        ram.write(slot_off(3), &pcm_bytes);
        let tx_parts = [(slot_pa(2), 4, false), (slot_pa(3), 960, false), (slot_pa(4), 8, true)];

        // Warmup TX
        for _ in 0..500 {
            drv.post(Q_TX, &tx_parts);
            assert_eq!(drv.reap(Q_TX).map(|(_, n)| n), Some(8));
        }

        // Benchmark 50,000 TX periods (960 B each)
        let t_tx = Instant::now();
        for _ in 0..TX_ITERS {
            drv.post(Q_TX, &tx_parts);
            let used = drv.reap(Q_TX).map(|(_, n)| n);
            black_box(used);
        }
        let tx_elapsed = t_tx.elapsed();
        assert!(dev.lock().tx_periods.load(Ordering::Relaxed) >= TX_ITERS as u64);
        assert!(audio.tx_frames.load(Ordering::Relaxed) >= (TX_ITERS * PERIOD_FRAMES) as u64);

        // Configure & start input stream 1 (mono 48 kHz S16, 480 B / 5 ms period)
        assert_eq!(control(&mut drv, &set_params(1, 480, 1), 4), S_OK);
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_PREPARE, 1]), 4), S_OK);
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_START, 1]), 4), S_OK);

        // Prepare RX_BATCH distinct RX descriptor chains (slots 8..8 + RX_BATCH * 3)
        let mut rx_chains = Vec::with_capacity(RX_BATCH);
        for b in 0..RX_BATCH {
            let base = 8 + b * 3;
            ram.write(slot_off(base), &1u32.to_le_bytes());
            rx_chains.push([(slot_pa(base), 4, false), (slot_pa(base + 1), 480, true), (slot_pa(base + 2), 8, true)]);
        }

        let run_rx_batch = |drv: &mut Driver, n: usize| {
            for chain in &rx_chains[..n] {
                drv.post(Q_RX, chain);
            }
            audio.grant_rx(n);
            let mut reaped = 0;
            while reaped < n {
                if let Some((_, len)) = drv.reap(Q_RX) {
                    black_box(len);
                    reaped += 1;
                } else {
                    std::hint::spin_loop();
                }
            }
        };

        // Warmup RX
        run_rx_batch(&mut drv, RX_BATCH);

        // Benchmark 50,000 RX capture periods
        let t_rx = Instant::now();
        let mut left = RX_ITERS;
        while left > 0 {
            let n = left.min(RX_BATCH);
            run_rx_batch(&mut drv, n);
            left -= n;
        }
        let rx_elapsed = t_rx.elapsed();

        assert_eq!(control(&mut drv, &u32s(&[R_PCM_STOP, 1]), 4), S_OK);
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_STOP, 0]), 4), S_OK);
        assert!(dev.lock().rx_periods.load(Ordering::Relaxed) >= RX_ITERS as u64);
        assert_eq!(dev.lock().rx_dropped.load(Ordering::Relaxed), 0);

        let tx_ms = tx_elapsed.as_secs_f64() * 1e3;
        let rx_ms = rx_elapsed.as_secs_f64() * 1e3;
        let total_ms = tx_ms + rx_ms;
        let tx_mb_s = (TX_ITERS * 960) as f64 / tx_elapsed.as_secs_f64() / 1e6;
        let rx_mb_s = (RX_ITERS * 480) as f64 / rx_elapsed.as_secs_f64() / 1e6;
        println!(
            "BENCH bench_snd_transmit_capture: {TX_ITERS} TX ({tx_ms:.2} ms, {tx_mb_s:.1} MB/s) + \
             {RX_ITERS} RX ({rx_ms:.2} ms, {rx_mb_s:.1} MB/s) = {total_ms:.2} ms"
        );
    }

    #[test]
    fn capture_accumulates_partial_reads_without_zero_padding_and_exits_on_epipe() {
        struct ChunkedAudio {
            chunks: Mutex<std::collections::VecDeque<Result<Vec<i16>, i32>>>,
            cv: Condvar,
        }
        impl AudioBackend for ChunkedAudio {
            fn start(&self, _output: bool, _rate: u32, _channels: u32) -> Result<(), i32> {
                Ok(())
            }
            fn stop(&self, _output: bool) -> Result<(), i32> {
                self.cv.notify_all();
                Ok(())
            }
            fn write(&self, pcm: &[i16]) -> usize {
                pcm.len() / 2
            }
            fn read(&self, pcm: &mut [i16]) -> i32 {
                let mut q = self.chunks.lock().unwrap();
                while q.is_empty() {
                    q = self.cv.wait(q).unwrap();
                }
                match q.pop_front().unwrap() {
                    Ok(v) => {
                        let n = v.len().min(pcm.len());
                        pcm[..n].copy_from_slice(&v[..n]);
                        n as i32
                    }
                    Err(e) => -e,
                }
            }
        }

        install();
        // Three short chunks (96 + 96 + 48 = 240 frames) carrying a continuous ramp, then EPIPE.
        let mut q = std::collections::VecDeque::new();
        q.push_back(Ok((1..=96i16).collect()));
        q.push_back(Ok((97..=192i16).collect()));
        q.push_back(Ok((193..=240i16).collect()));
        q.push_back(Err(libc::EPIPE));
        let audio = Arc::new(ChunkedAudio { chunks: Mutex::new(q), cv: Condvar::new() });
        let dev = create(0, 43, Arc::clone(&audio) as Arc<dyn AudioBackend>).unwrap();

        const BUF: usize = 0x10000;
        let ram = GuestRam::new(BUF + 0x10000);
        let mut drv = Driver::up(dev.clone(), 0, 4, 32, ram.pa(0)).unwrap();
        let slot_off = |i: usize| BUF + i * 0x800;
        let slot_pa = |i: usize| ram.pa(slot_off(i));

        let control = |drv: &mut Driver, request: &[u8]| -> u32 {
            ram.write(slot_off(0), request);
            ram.fill(slot_off(1), 0, 4);
            drv.post(Q_CONTROL, &[(slot_pa(0), request.len() as u32, false), (slot_pa(1), 4, true)]);
            assert!(drv.reap(Q_CONTROL).is_some_and(|(_, n)| n >= 4));
            ram.u32(slot_off(1))
        };

        let mut params = u32s(&[R_PCM_SET_PARAMS, 1, 7680, 480, 0]);
        params.extend([1u8, FMT_S16, RATE_48000, 0]);
        assert_eq!(control(&mut drv, &params), S_OK);
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_PREPARE, 1])), S_OK);

        // Post one RX chain (stream_id, 480-byte data buffer, 8-byte status) before starting capture.
        ram.write(slot_off(2), &1u32.to_le_bytes());
        ram.fill(slot_off(3), 0, 480);
        ram.fill(slot_off(4), 0, 8);
        drv.post(Q_RX, &[(slot_pa(2), 4, false), (slot_pa(3), 480, true), (slot_pa(4), 8, true)]);
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_START, 1])), S_OK);

        let deadline = Instant::now() + Duration::from_secs(2);
        let mut got = None;
        while Instant::now() < deadline {
            if let Some(r) = drv.reap(Q_RX) {
                got = Some(r);
                break;
            }
            std::thread::sleep(Duration::from_millis(1));
        }
        assert_eq!(got.map(|(_, n)| n), Some(488));
        assert_eq!(ram.u32(slot_off(4)), S_OK);
        let bytes = ram.read(slot_off(3), 480);
        let samples: Vec<i16> = bytes.as_chunks::<2>().0.iter().copied().map(i16::from_le_bytes).collect();
        let expected: Vec<i16> = (1..=240i16).collect();
        assert_eq!(samples, expected, "short capture reads must accumulate cleanly without zero-padding");
        assert_eq!(dev.lock().rx_periods.load(Ordering::Relaxed), 1);
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_STOP, 1])), S_OK);
    }

    /// The phone's path end to end: the real AudioHelper socket backend, a fake helper on the other end that answers
    /// AU_START(input) with 240-frame AU_PCM packets as oneios-audio does, and DroidVMVirtioSnd.c's order (16 receive
    /// chains posted, then START, each period reposted as the engine takes it, then STOP). S24 Ultra Boot 15b
    /// (2026-12-06): the helper sent 308 periods and then lost every one ("xnuhost behind"), the guest saw 0 rx periods.
    #[test]
    fn helper_capture_reaches_the_guest_and_stop_reaches_the_helper() {
        use crate::audio::proto::{au_message, AuHeader, AU_HEADER, AU_PCM, AU_START, AU_STOP};
        use crate::audio::AudioHelper;
        use crate::proto::wire::Wire;
        use std::os::fd::AsRawFd;

        install();
        let (mine, theirs) = xh_core::fd::socket_pair(libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC).unwrap();
        let helper = Arc::new(AudioHelper::from_fd(mine));
        let stopped = Arc::new(AtomicBool::new(false));
        let sent = Arc::new(AtomicU64::new(0));
        let fake = {
            let (stopped, sent) = (Arc::clone(&stopped), Arc::clone(&sent));
            std::thread::spawn(move || {
                let fd = theirs.as_raw_fd();
                let mut buf = [0u8; 4096];
                let mut capturing = false;
                let mut n = 0i16;
                let deadline = Instant::now() + Duration::from_secs(5);
                while Instant::now() < deadline {
                    // SAFETY: a valid buffer of its length on an open socket.
                    let got = unsafe { libc::recv(fd, buf.as_mut_ptr().cast(), buf.len(), libc::MSG_DONTWAIT) };
                    if got >= AU_HEADER as isize {
                        let h = AuHeader::read_from(&buf);
                        if h.output == 0 && h.kind == AU_START {
                            capturing = true;
                        }
                        if h.output == 0 && h.kind == AU_STOP {
                            stopped.store(true, Ordering::Release);
                            return;
                        }
                    }
                    if capturing {
                        let pcm: Vec<i16> = (0..240)
                            .map(|_| {
                                n = n.wrapping_add(1);
                                n
                            })
                            .collect();
                        let pkt = au_message(
                            AuHeader { kind: AU_PCM, output: 0, channels: 1, value: 240, ..Default::default() },
                            &pcm,
                        );
                        // SAFETY: a valid buffer of its length on an open socket.
                        let r = unsafe {
                            libc::send(fd, pkt.as_ptr().cast(), pkt.len(), libc::MSG_DONTWAIT | libc::MSG_NOSIGNAL)
                        };
                        if r > 0 {
                            sent.fetch_add(1, Ordering::Relaxed);
                        }
                    }
                    std::thread::sleep(Duration::from_millis(5));
                }
            })
        };
        let dev = create(0, 44, Arc::clone(&helper) as Arc<dyn AudioBackend>).unwrap();

        const BUF: usize = 0x10000;
        const SLOTS: usize = 16;
        let ram = GuestRam::new(BUF + 0x20000);
        let mut drv = Driver::up(dev.clone(), 0, 4, 64, ram.pa(0)).unwrap();
        let slot_off = |i: usize| BUF + i * 0x800;
        let slot_pa = |i: usize| ram.pa(slot_off(i));
        let control = |drv: &mut Driver, request: &[u8]| -> u32 {
            ram.write(slot_off(0), request);
            ram.fill(slot_off(1), 0, 4);
            drv.post(Q_CONTROL, &[(slot_pa(0), request.len() as u32, false), (slot_pa(1), 4, true)]);
            assert!(drv.reap(Q_CONTROL).is_some_and(|(_, n)| n >= 4));
            ram.u32(slot_off(1))
        };
        let mut params = u32s(&[R_PCM_SET_PARAMS, 1, 480 * SLOTS as u32, 480, 0]);
        params.extend([1u8, FMT_S16, RATE_48000, 0]);
        assert_eq!(control(&mut drv, &params), S_OK);
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_PREPARE, 1])), S_OK);
        // Each receive slot: stream id (4), data (480), status (8), at slots 2 + 3 s ...
        let post_slot = |drv: &mut Driver, s: usize| {
            let base = 2 + 3 * s;
            ram.write(slot_off(base), &1u32.to_le_bytes());
            drv.post(Q_RX, &[(slot_pa(base), 4, false), (slot_pa(base + 1), 480, true), (slot_pa(base + 2), 8, true)]);
        };
        for s in 0..SLOTS {
            post_slot(&mut drv, s);
        }
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_START, 1])), S_OK);

        let mut periods = 0;
        let deadline = Instant::now() + Duration::from_secs(2);
        while periods < 40 && Instant::now() < deadline {
            match drv.reap(Q_RX) {
                Some((_, n)) => {
                    assert_eq!(n, 488);
                    periods += 1;
                    post_slot(&mut drv, periods % SLOTS);
                }
                None => std::thread::sleep(Duration::from_millis(1)),
            }
        }
        assert_eq!(control(&mut drv, &u32s(&[R_PCM_STOP, 1])), S_OK);
        fake.join().unwrap();
        assert!(
            periods >= 40,
            "the guest got {periods} periods of the {} the helper sent",
            sent.load(Ordering::Relaxed)
        );
        assert!(stopped.load(Ordering::Acquire), "the helper never got AU_STOP(input)");
    }
}
