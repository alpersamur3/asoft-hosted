// SPDX-License-Identifier: MIT
//! The native modem adapter is owned by one worker. Neither guest transmit nor virtio reset
//! waits for QRTR, sends binder calls, or joins a native reader while holding a virtio lock.
use super::call_audio::{self, Call, Route};
use super::Request;
use crate::hal::aidl::Connection;
use crate::proto::*;
use std::ffi::c_void;
use std::ptr::NonNull;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{self, SyncSender};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
#[cfg(test)]
use std::time::Duration;

type RawFn = unsafe extern "C" fn(*mut c_void, *const u8, usize);
type DataFn = unsafe extern "C" fn(*mut c_void, u32, *const u8, usize);
type CallsFn = unsafe extern "C" fn(*mut c_void, i32, u32, *const RawCall);

#[repr(C)]
#[derive(Clone, Copy)]
struct RawCall {
    id: u8,
    state: u8,
    kind: u8,
    direction: u8,
    mode: u8,
}

unsafe extern "C" {
    fn oneios_qmux_new(interface: u32, simulated: bool, out: RawFn, calls: CallsFn, ctx: *mut c_void) -> *mut c_void;
    fn oneios_qmux_push(p: *mut c_void, data: *const u8, len: usize);
    fn oneios_qmux_free(p: *mut c_void);
    fn oneios_data_new(out: DataFn, ctx: *mut c_void) -> *mut c_void;
    fn oneios_data_push(p: *mut c_void, unit: u32, data: *const u8, len: usize);
    fn oneios_data_free(p: *mut c_void);
}

struct Shared {
    generation: AtomicU64,
    stopping: AtomicBool,
    send: super::Callback,
    calls: Mutex<[[Option<Call>; 2]; 2]>,
    wake: SyncSender<Event>,
}

struct Context {
    shared: Arc<Shared>,
    generation: u64,
    interface: u32,
}
impl Context {
    fn live(&self) -> bool {
        !self.shared.stopping.load(Ordering::Acquire)
            && self.generation == self.shared.generation.load(Ordering::Acquire)
    }
    fn frame(&self, kind: u16, id: u32, bytes: &[u8]) {
        if self.live() && bytes.len() <= OB_MAX_PAYLOAD as usize - 4 {
            let mut msg = id.to_le_bytes().to_vec();
            msg.extend_from_slice(bytes);
            (self.shared.send)(self.generation, kind, &msg);
        }
    }
    fn pointer(&self) -> *mut c_void {
        std::ptr::from_ref(self).cast_mut().cast()
    }
}

unsafe extern "C" fn raw(ctx: *mut c_void, bytes: *const u8, len: usize) {
    // SAFETY: the allocated Context and native frame outlive this callback; the native reader is joined before drop.
    let (ctx, bytes) = unsafe { (&*ctx.cast::<Context>(), std::slice::from_raw_parts(bytes, len)) };
    ctx.frame(OB_BB_DATA, ctx.interface, bytes);
}
unsafe extern "C" fn data(ctx: *mut c_void, unit: u32, bytes: *const u8, len: usize) {
    // SAFETY: the allocated Context and native packet outlive this callback; the native reader is joined before drop.
    let (ctx, bytes) = unsafe { (&*ctx.cast::<Context>(), std::slice::from_raw_parts(bytes, len)) };
    ctx.frame(OB_BB_PACKET, unit, bytes);
}
unsafe extern "C" fn calls(ctx: *mut c_void, sub: i32, count: u32, list: *const RawCall) {
    let Ok(sub @ 0..=1) = usize::try_from(sub) else { return };
    if count > 8 {
        return;
    }
    // SAFETY: the shim passes a live Context and its fixed eight-entry call array.
    let (ctx, list) = unsafe { (&*ctx.cast::<Context>(), std::slice::from_raw_parts(list, count as usize)) };
    if ctx.live() {
        let mut states = ctx.shared.calls.lock().unwrap_or_else(|e| e.into_inner());
        states[(ctx.interface - OB_BB_IF_QMUX1) as usize][sub] =
            list.iter().find_map(|c| Call::from_modem(sub as u8, c.state, c.mode));
        let _ = ctx.shared.wake.try_send(Event::Wake);
    }
}

struct Pipe {
    raw: NonNull<c_void>,
    _context: Box<Context>,
    packets: bool,
}
impl Pipe {
    fn open(shared: &Arc<Shared>, generation: u64, interface: u32, packets: bool, simulated: bool) -> Option<Self> {
        let ctx = Box::new(Context { shared: shared.clone(), generation, interface });
        // SAFETY: the context lives in the Pipe until after free joins the C readers.
        let ptr = unsafe {
            if packets {
                oneios_data_new(data, ctx.pointer())
            } else {
                oneios_qmux_new(interface, simulated, raw, calls, ctx.pointer())
            }
        };
        Some(Self { raw: NonNull::new(ptr)?, _context: ctx, packets })
    }
    fn push(&self, unit: u32, bytes: &[u8]) {
        // SAFETY: the live Pipe owns this pointer and calls its matching API on its worker.
        unsafe {
            if self.packets {
                oneios_data_push(self.raw.as_ptr(), unit, bytes.as_ptr(), bytes.len());
            } else {
                oneios_qmux_push(self.raw.as_ptr(), bytes.as_ptr(), bytes.len());
            }
        }
    }
}
impl Drop for Pipe {
    fn drop(&mut self) {
        // SAFETY: free joins its readers before _context is dropped; the owner drops once.
        unsafe {
            if self.packets {
                oneios_data_free(self.raw.as_ptr());
            } else {
                oneios_qmux_free(self.raw.as_ptr());
            }
        }
    }
}

enum Event {
    Packet(u64, u16, Vec<u8>),
    Wake,
}
pub struct Backend {
    shared: Arc<Shared>,
    queue: SyncSender<Event>,
    worker: Mutex<Option<JoinHandle<()>>>,
}
impl Backend {
    pub fn start(simulated: bool, send: super::Callback) -> std::io::Result<Self> {
        let (queue, recv) = mpsc::sync_channel::<Event>(128);
        let shared = Arc::new(Shared {
            generation: AtomicU64::new(0),
            stopping: AtomicBool::new(false),
            send,
            calls: Mutex::new([[None; 2]; 2]),
            wake: queue.clone(),
        });
        let state = shared.clone();
        let worker = thread::Builder::new().name("cellular-bridge".into()).spawn(move || {
            let mut generation = 0;
            let mut slots: [Option<Pipe>; 2] = [None, None];
            let mut ip = None::<Pipe>;
            let mut route = Route::default();
            let mut connection = None;
            let mut failed_audio = false;
            let mut update_audio = |desired| {
                if !simulated {
                    let result = route.update(desired, |c| {
                        if connection.is_none() {
                            connection = Connection::open(Some("/dev/binder"), None, None).ok();
                        }
                        connection
                            .as_ref()
                            .ok_or_else(|| crate::hal::aidl::CallError::from(-libc::ENODEV))
                            .and_then(|binder| call_audio::send_to_samsung(binder, c))
                    });
                    if result.is_err() && !failed_audio {
                        xh_core::loge!("cellular: call audio route failed; Android route cleanup requested");
                    }
                    failed_audio = result.is_err();
                }
            };
            while !state.stopping.load(Ordering::Acquire) {
                let message = recv.recv();
                if state.stopping.load(Ordering::Acquire) {
                    break;
                }
                let current = state.generation.load(Ordering::Acquire);
                if generation != current {
                    slots = [None, None];
                    ip = None;
                    update_audio(None);
                    generation = current;
                }
                if let Ok(Event::Packet(epoch, kind, payload)) = message {
                    if epoch != generation || state.stopping.load(Ordering::Acquire) {
                        continue;
                    }
                    let send_state = |up| {
                        let msg = ObBbState {
                            link: if up { OB_BB_LINK_UP } else { OB_BB_LINK_DOWN },
                            stage: if up { OB_BB_STAGE_AMSS } else { OB_BB_STAGE_DOWN },
                        };
                        (state.send)(generation, OB_BB_STATE, &msg.to_bytes());
                    };
                    match Request::parse(kind, &payload) {
                        Some(Request::LinkState) => send_state(slots.iter().any(Option::is_some)),
                        Some(Request::Open(interface)) => {
                            let slot = &mut slots[(interface - OB_BB_IF_QMUX1) as usize];
                            if slot.is_none() {
                                *slot = Pipe::open(&state, generation, interface, false, simulated);
                            }
                            send_state(slot.is_some());
                        }
                        Some(Request::Close(interface)) => {
                            let index = (interface - OB_BB_IF_QMUX1) as usize;
                            slots[index] = None;
                            state.calls.lock().unwrap_or_else(|e| e.into_inner())[index] = [None; 2];
                        }
                        Some(Request::Qmux { interface, bytes }) => {
                            if let Some(slot) = &slots[(interface - OB_BB_IF_QMUX1) as usize] {
                                slot.push(0, bytes);
                            }
                        }
                        Some(Request::Packet { unit, ip: bytes }) if !simulated => {
                            if ip.is_none() {
                                ip = Pipe::open(&state, generation, 0, true, false);
                            }
                            if let Some(pipe) = &ip {
                                pipe.push(unit, bytes);
                            }
                        }
                        _ => {}
                    }
                }
                let desired = state.calls.lock().unwrap_or_else(|e| e.into_inner()).iter().flatten().find_map(|c| *c);
                update_audio(desired);
            }
            drop(slots);
            drop(ip);
            update_audio(None);
        })?;
        Ok(Self { shared, queue, worker: Mutex::new(Some(worker)) })
    }
    pub fn push(&self, kind: u16, bytes: &[u8]) {
        let generation = self.shared.generation.load(Ordering::Acquire);
        if !self.shared.stopping.load(Ordering::Acquire) && bytes.len() <= OB_MAX_PAYLOAD as usize {
            let _ = self.queue.try_send(Event::Packet(generation, kind, bytes.to_vec()));
        }
    }
    pub fn current(&self, generation: u64) -> bool {
        !self.shared.stopping.load(Ordering::Acquire) && generation == self.shared.generation.load(Ordering::Acquire)
    }
    pub fn reset(&self) {
        self.shared.generation.fetch_add(1, Ordering::AcqRel);
        *self.shared.calls.lock().unwrap_or_else(|e| e.into_inner()) = [[None; 2]; 2];
        let _ = self.queue.try_send(Event::Wake);
    }
    pub fn close(&self) {
        self.shared.stopping.store(true, Ordering::Release);
        let _ = self.queue.try_send(Event::Wake);
        if let Some(worker) = self.worker.lock().unwrap_or_else(|e| e.into_inner()).take() {
            let _ = worker.join();
        }
    }
}
impl Drop for Backend {
    fn drop(&mut self) {
        self.close();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn simulated_qmux_negotiation_uses_native_adapter_and_resets() {
        let (tx, rx) = mpsc::channel();
        let backend = Backend::start(
            true,
            Box::new(move |epoch, kind, body| {
                let _ = tx.send((epoch, kind, body.to_vec()));
            }),
        )
        .unwrap();
        backend.push(OB_BB_OPEN, &ObBbIf { iface: OB_BB_IF_QMUX1 }.to_bytes());
        let (generation, kind, bytes) = rx.recv_timeout(Duration::from_secs(3)).unwrap();
        assert_eq!(kind, OB_BB_STATE);
        assert_eq!(ObBbState::parse(&bytes).unwrap().link, OB_BB_LINK_UP);
        let mut input = ObBbIf { iface: OB_BB_IF_QMUX1 }.to_bytes();
        // CTL Get Version Info, transaction 1, no TLVs. Goes only to the canned endpoint.
        input.extend_from_slice(&[1, 11, 0, 0, 0, 0, 0, 1, 0x21, 0, 0, 0]);
        backend.push(OB_BB_DATA, &input);
        let (epoch, kind, reply) = rx.recv_timeout(Duration::from_secs(3)).unwrap();
        assert_eq!((epoch, kind), (generation, OB_BB_DATA));
        assert_eq!(ObBbIf::parse(&reply).unwrap().iface, OB_BB_IF_QMUX1);
        assert_eq!(&reply[10..14], &[1, 1, 0x21, 0]);
        backend.reset();
        assert!(!backend.current(generation));
        backend.push(OB_BB_QUERY, &[]);
        let (epoch, kind, reply) = rx.recv_timeout(Duration::from_secs(3)).unwrap();
        assert_eq!((epoch, kind), (generation + 1, OB_BB_STATE));
        assert_eq!(ObBbState::parse(&reply).unwrap().link, OB_BB_LINK_DOWN);
        backend.close();
        assert!(!backend.current(epoch));
    }
}
