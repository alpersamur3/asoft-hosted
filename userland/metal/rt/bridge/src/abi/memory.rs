// SPDX-License-Identifier: MIT
//! Buffers and heaps. In rt the consumer takes blocks (64 KiB granules of 16 MiB units) and places buffers in them, so:
//! a buffer of more than 32 KiB takes a block of its own; a smaller one a slot of a slab (a 256 KiB block of slots of one
//! power-of-two size from 256 B), given back through the retire gate (a released slot may still be read by a command buffer
//! made before the release); a no-copy buffer is an import of the caller's pages; a heap is one block and the bridge's own
//! placement in it.

use super::device::{device_of, DeviceRef, NmbDevice};
use super::{boxed, e, get, guard, release, Options};
use metal2vulkan_runtime as rt;
use std::collections::HashMap;
use std::ffi::c_void;
use std::ptr::NonNull;
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

/// The largest buffer a slab slot holds.
const SMALL_MAX: u64 = 32 << 10;
const SMALL_MIN: u64 = 256;
const SLAB: u64 = 256 << 10;
const SIZE_CLASSES: usize = 8; // 256 B .. 32 KiB

fn size_class(length: u64) -> usize {
    let size = length.max(SMALL_MIN).next_power_of_two();
    (size.trailing_zeros() - SMALL_MIN.trailing_zeros()) as usize
}

fn class_index(class: rt::MemoryClass) -> usize {
    match class {
        rt::MemoryClass::Private => 1,
        _ => 0,
    }
}

struct Slab {
    block: rt::Block,
    free: Vec<u32>,
    slots: u32,
    empty_since: Option<Instant>,
}

/// Whether an empty slab may be returned to `rt` for a trim asking `idle_ms` ms of idle time.
/// `idle_ms == 0` (memory pressure) frees every empty slab immediately; otherwise the slab must have
/// stayed wholly empty for at least `idle_ms` so active between-frame slabs are not thrashed every 2 s.
fn slab_is_idle_enough(empty_since: Option<Instant>, now: Instant, idle_ms: u32) -> bool {
    if idle_ms == 0 {
        return true;
    }
    empty_since.is_some_and(|since| now.saturating_duration_since(since) >= Duration::from_millis(idle_ms as u64))
}

/// The slabs of every (memory class, size class).
#[derive(Default)]
pub struct SmallPools {
    pools: Mutex<[[HashMap<u64, Slab>; SIZE_CLASSES]; 2]>,
}

impl SmallPools {
    fn take(&self, device: &rt::Device, class: rt::MemoryClass, length: u64) -> Result<(u64, u64, u64), String> {
        let sc = size_class(length);
        let size = SMALL_MIN << sc;
        let mut pools = self.pools.lock().unwrap_or_else(|p| p.into_inner());
        let pool = &mut pools[class_index(class)][sc];
        if let Some((&id, slab)) = pool.iter_mut().find(|(_, s)| !s.free.is_empty()) {
            let slot = slab.free.pop().expect("a free slot");
            slab.empty_since = None;
            return Ok((id, slot as u64 * size, size));
        }
        let block = device.take_block(class, SLAB).map_err(e("small buffer slab"))?;
        let slots = (SLAB / size) as u32;
        let id = block.id.get() as u64;
        let mut slab = Slab { block, free: (1..slots).rev().collect(), slots, empty_since: None };
        slab.free.shrink_to_fit();
        pool.insert(id, slab);
        Ok((id, 0, size))
    }

    fn block(&self, class: rt::MemoryClass, length: u64, id: u64) -> Option<rt::BlockId> {
        let pools = self.pools.lock().unwrap_or_else(|p| p.into_inner());
        pools[class_index(class)][size_class(length)].get(&id).map(|s| s.block.id)
    }

    /// Gives a slot back; a slab left empty goes back to rt where its pool has another with room.
    fn give(&self, class: rt::MemoryClass, length: u64, id: u64, offset: u64) {
        let sc = size_class(length);
        let size = SMALL_MIN << sc;
        let mut pools = self.pools.lock().unwrap_or_else(|p| p.into_inner());
        let pool = &mut pools[class_index(class)][sc];
        let empty = match pool.get_mut(&id) {
            Some(slab) => {
                slab.free.push((offset / size) as u32);
                let is_empty = slab.free.len() as u32 == slab.slots;
                if is_empty {
                    slab.empty_since = Some(Instant::now());
                }
                is_empty
            }
            None => false,
        };
        if empty && pool.iter().any(|(&other, s)| other != id && !s.free.is_empty()) {
            pool.remove(&id);
        }
    }

    /// Gives empty slabs that have been idle for at least `idle_ms` ms back to rt (`0`: every empty slab
    /// immediately, for memory pressure): how many went.
    pub fn trim_idle(&self, idle_ms: u32) -> usize {
        let now = Instant::now();
        let mut pools = self.pools.lock().unwrap_or_else(|p| p.into_inner());
        let mut n = 0;
        for class in pools.iter_mut() {
            for pool in class.iter_mut() {
                let before = pool.len();
                pool.retain(|_, s| s.free.len() as u32 != s.slots || !slab_is_idle_enough(s.empty_since, now, idle_ms));
                n += before - pool.len();
            }
        }
        n
    }

    /// Gives every empty slab back to rt immediately (memory pressure): how many went.
    pub fn trim(&self) -> usize {
        self.trim_idle(0)
    }
}

/// Underlying memory identity of a buffer or texture so `nmb_command_buffer_uses_{buffer,texture}` catches
/// IOSurface aliases, texture views, textures over buffers, and overlapping heap placements (not just C pointer identity).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum MemoryKey {
    /// Standalone texture (and any views created from it).
    Root(u64),
    /// Host-mapped / IOSurface virtual address range `[start, end)` in this process.
    Host { start: u64, end: u64 },
    /// Backing Vulkan memory block range `[start, end)` (normal/slab buffers, textures over them, and heap allocations).
    Block { block: u64, start: u64, end: u64 },
}

static NEXT_ROOT_ID: AtomicU64 = AtomicU64::new(1);

pub(crate) fn next_root_key() -> MemoryKey {
    MemoryKey::Root(NEXT_ROOT_ID.fetch_add(1, Relaxed))
}

/// What a buffer gives back at its release.
pub(crate) enum Hold {
    /// A block of its own (rt gives it back once no command buffer uses it).
    Block(#[allow(dead_code)] rt::Block),
    /// A slab's slot, given back through the retire gate.
    Slot { class: rt::MemoryClass, length: u64, slab: u64, offset: u64 },
    /// A range of a heap the bridge placed (automatic heaps), given back through the gate; `None` for a placement heap's.
    Heap(Arc<HeapInner>, Option<(u64, u64)>),
}

pub struct NmbBuffer {
    pub(crate) buffer: rt::Buffer,
    pub(crate) device: DeviceRef,
    pub(crate) key: MemoryKey,
    hold: Option<Hold>,
    /// The options word it was made with (the frontend keeps its own copy for resourceOptions).
    #[allow(dead_code)]
    pub(crate) options: u64,
    purgeable: AtomicU64,
}

impl Drop for NmbBuffer {
    fn drop(&mut self) {
        let d = device_of(self.device);
        match self.hold.take() {
            Some(Hold::Slot { class, length, slab, offset }) => {
                let pools = d.pools.clone();
                d.gate.after_retire(move || pools.give(class, length, slab, offset));
            }
            Some(Hold::Heap(heap, Some(range))) => d.gate.after_retire(move || heap.free(range)),
            _ => {}
        }
    }
}

impl NmbBuffer {
    pub(crate) fn new(buffer: rt::Buffer, device: DeviceRef, hold: Hold, options: u64) -> NmbBuffer {
        let start = buffer.offset();
        let key =
            MemoryKey::Block { block: buffer.block().get() as u64, start, end: start.saturating_add(buffer.length()) };
        NmbBuffer { buffer, device, key, hold: Some(hold), options, purgeable: AtomicU64::new(2) }
    }

    pub(crate) fn new_with_key(
        buffer: rt::Buffer,
        device: DeviceRef,
        key: MemoryKey,
        hold: Hold,
        options: u64,
    ) -> NmbBuffer {
        NmbBuffer { buffer, device, key, hold: Some(hold), options, purgeable: AtomicU64::new(2) }
    }
}

/// A buffer of `length` bytes of `options`' class: zeroed, or `bytes` copied in (through Shared memory, which is the GPU's on this
/// unified device, where Private was asked with bytes).
pub(crate) fn new_buffer(d: &NmbDevice, length: u64, options: u64, bytes: Option<&[u8]>) -> Result<NmbBuffer, String> {
    let o = Options(options);
    let class = if bytes.is_some() { rt::MemoryClass::Shared } else { o.class() };
    let length = length.max(1);
    let zero = if bytes.is_some() { None } else { Some(0) };
    let (buffer, hold) = if length <= SMALL_MAX {
        let (slab, offset, _) = d.pools.take(&d.device, class, length)?;
        let block = d.pools.block(class, length, slab).ok_or("a slab gone")?;
        let buffer = d.device.new_buffer(block, offset, length, zero).map_err(e("buffer"))?;
        (buffer, Hold::Slot { class, length, slab, offset })
    } else {
        let block = d.device.take_block(class, length).map_err(e("buffer block"))?;
        let buffer = d.device.new_buffer(block.id, 0, length, zero).map_err(e("buffer"))?;
        (buffer, Hold::Block(block))
    };
    if let Some(bytes) = bytes {
        let contents = buffer.contents().ok_or("a Shared buffer without contents")?;
        // SAFETY: the buffer holds `length` >= bytes.len() bytes, and no command buffer uses it yet.
        unsafe { std::ptr::copy_nonoverlapping(bytes.as_ptr(), contents.as_ptr(), bytes.len().min(length as usize)) };
    }
    Ok(NmbBuffer::new(buffer, d as *const NmbDevice, hold, options))
}

/// # Safety
/// `bytes` is null or holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_buffer_new(
    device: *mut NmbDevice,
    length: u64,
    options: u64,
    bytes: *const c_void,
) -> *mut NmbBuffer {
    guard(std::ptr::null_mut(), || {
        let d = get(device)?;
        // SAFETY: the caller's contract.
        let bytes =
            (!bytes.is_null()).then(|| unsafe { std::slice::from_raw_parts(bytes as *const u8, length as usize) });
        Ok(boxed(new_buffer(d, length, options, bytes)?))
    })
}

/// The C side of a no-copy deallocator: `release(context, pointer, length)`.
pub type NmbRelease = unsafe extern "C" fn(*mut c_void, *mut c_void, u64);

struct SendPtr(*mut c_void);
// SAFETY: the caller hands the context over for a call on any thread (Metal's deallocator contract).
unsafe impl Send for SendPtr {}

/// # Safety
/// `pointer` lies in mapped host pages holding `length` bytes that stay mapped until `release` runs (or the buffer is released,
/// without one). The Vulkan host-memory import rounds `[pointer, pointer + length)` out to 4096-byte boundaries, which divides
/// both Linux's 4 KiB and iOS's 16 KiB pages and stays strictly inside the OS pages `[pointer, pointer + length)` already touches.
unsafe fn no_copy(
    device: *mut NmbDevice,
    pointer: *mut c_void,
    length: u64,
    options: u64,
    release: Option<(NmbRelease, *mut c_void)>,
) -> *mut NmbBuffer {
    guard(std::ptr::null_mut(), || {
        let d = get(device)?;
        if pointer.is_null() {
            return Err("null memory".into());
        }
        if length == 0 {
            return Err("no-copy buffer: empty".into());
        }
        const ALIGN: u64 = 4096;
        let addr = pointer as u64;
        let start = addr & !(ALIGN - 1);
        let offset = addr - start;
        let import_len = offset
            .checked_add(length)
            .and_then(|end| end.checked_next_multiple_of(ALIGN))
            .ok_or("no-copy buffer: length overflow")?;
        let base = NonNull::new(start as *mut u8).ok_or("null memory")?;
        let release = release.map(|(f, context)| {
            let (context, pointer) = (SendPtr(context), SendPtr(pointer));
            Box::new(move || {
                let (context, pointer) = (context, pointer);
                // SAFETY: the caller's contract.
                unsafe { f(context.0, pointer.0, length) }
            }) as Box<dyn FnOnce() + Send>
        });
        // SAFETY: the caller's contract: the OS pages covering `[pointer, pointer + length)` are mapped readable and writable until `release` runs.
        let (block, _) =
            unsafe { d.device.import_host_memory(base, import_len, release) }.map_err(e("no-copy buffer"))?;
        let buffer = d.device.new_buffer(block.id, offset, length, None).map_err(e("no-copy buffer"))?;
        let key = MemoryKey::Host { start: addr, end: addr.saturating_add(length) };
        Ok(boxed(NmbBuffer::new_with_key(buffer, d as *const NmbDevice, key, Hold::Block(block), options)))
    })
}

/// # Safety
/// `pointer` is page aligned, holds `length` bytes and stays mapped until the buffer is released.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_buffer_new_no_copy(
    device: *mut NmbDevice,
    pointer: *mut c_void,
    length: u64,
    options: u64,
) -> *mut NmbBuffer {
    // SAFETY: the caller's contract.
    unsafe { no_copy(device, pointer, length, options, None) }
}

/// `nmb_buffer_new_no_copy` with Metal's deallocator: `release` runs once, on any thread, once rt frees its import of the pages
/// (the last buffer over them and every command buffer using them are gone). A refused call never runs it.
///
/// # Safety
/// `pointer` is page aligned, holds `length` bytes and stays mapped until `release` runs.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_buffer_new_no_copy_releasing(
    device: *mut NmbDevice,
    pointer: *mut c_void,
    length: u64,
    options: u64,
    release: Option<NmbRelease>,
    context: *mut c_void,
) -> *mut NmbBuffer {
    // SAFETY: the caller's contract.
    unsafe { no_copy(device, pointer, length, options, release.map(|f| (f, context))) }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_release(buffer: *mut NmbBuffer) {
    release(buffer)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_contents(buffer: *const NmbBuffer) -> *mut c_void {
    guard(std::ptr::null_mut(), || {
        Ok(get(buffer)?.buffer.contents().map_or(std::ptr::null_mut(), |p| p.as_ptr() as *mut c_void))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_length(buffer: *const NmbBuffer) -> u64 {
    guard(0, || Ok(get(buffer)?.buffer.length()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_gpu_address(buffer: *const NmbBuffer) -> u64 {
    guard(0, || Ok(get(buffer)?.buffer.gpu_address()))
}

/// `setPurgeableState:`: rt makes nothing purgeable, so the state is kept and answered as Metal does (the earlier state;
/// KeepCurrent, 1, asks it).
pub(crate) fn purgeable(cell: &AtomicU64, state: u64) -> u64 {
    if state == 1 {
        cell.load(Relaxed)
    } else {
        cell.swap(state, Relaxed)
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_buffer_set_purgeable_state(buffer: *const NmbBuffer, state: u64) -> u64 {
    guard(0, || Ok(purgeable(&get(buffer)?.purgeable, state)))
}

// ---- heaps ----

/// A heap's block and the bridge's placement in it.
pub struct HeapInner {
    pub(crate) block: rt::Block,
    pub(crate) size: u64,
    /// Free ranges (start, length), in order.
    free: Mutex<Vec<(u64, u64)>>,
    used: AtomicU64,
}

impl HeapInner {
    pub(crate) fn range(&self) -> rt::HeapRange {
        rt::HeapRange { block: self.block.id, offset: 0, len: self.size }
    }

    /// The first free range that holds `size` bytes at a multiple of `align`.
    pub(crate) fn place(&self, size: u64, align: u64) -> Option<u64> {
        let align = align.max(1);
        let mut free = self.free.lock().unwrap_or_else(|p| p.into_inner());
        for i in 0..free.len() {
            let (start, len) = free[i];
            let at = start.div_ceil(align) * align;
            if at + size <= start + len {
                free.remove(i);
                if at > start {
                    free.insert(i, (start, at - start));
                }
                let end = at + size;
                if end < start + len {
                    let j = if at > start { i + 1 } else { i };
                    free.insert(j, (end, start + len - end));
                }
                self.used.fetch_add(size, Relaxed);
                return Some(at);
            }
        }
        None
    }

    pub(crate) fn free(&self, (at, size): (u64, u64)) {
        let mut free = self.free.lock().unwrap_or_else(|p| p.into_inner());
        let i = free.partition_point(|&(s, _)| s < at);
        free.insert(i, (at, size));
        // Merge with the neighbours.
        if i + 1 < free.len() && free[i].0 + free[i].1 == free[i + 1].0 {
            free[i].1 += free[i + 1].1;
            free.remove(i + 1);
        }
        if i > 0 && free[i - 1].0 + free[i - 1].1 == free[i].0 {
            free[i - 1].1 += free[i].1;
            free.remove(i);
        }
        self.used.fetch_sub(size, Relaxed);
    }

    fn max_available(&self, align: u64) -> u64 {
        let align = align.max(1);
        let free = self.free.lock().unwrap_or_else(|p| p.into_inner());
        free.iter().map(|&(s, l)| (s + l).saturating_sub(s.div_ceil(align) * align)).max().unwrap_or(0)
    }
}

pub struct NmbHeap {
    pub(crate) inner: Arc<HeapInner>,
    pub(crate) device: DeviceRef,
    pub(crate) options: u64,
    purgeable: AtomicU64,
}

/// `newHeapWithDescriptor:`: type (0 automatic, 1 placement), size, resource options. Sparse heaps are not made.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new(device: *mut NmbDevice, kind: u64, size: u64, options: u64) -> *mut NmbHeap {
    guard(std::ptr::null_mut(), || {
        let d = get(device)?;
        if kind > 1 {
            return Err(format!("heap type {kind}: only automatic and placement heaps are made"));
        }
        let block = d.device.take_block(Options(options).class(), size.max(1)).map_err(e("heap"))?;
        let size = block.len;
        let inner = Arc::new(HeapInner { block, size, free: Mutex::new(vec![(0, size)]), used: AtomicU64::new(0) });
        Ok(boxed(NmbHeap { inner, device: d as *const NmbDevice, options, purgeable: AtomicU64::new(2) }))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_release(heap: *mut NmbHeap) {
    release(heap)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_size(heap: *const NmbHeap) -> u64 {
    guard(0, || Ok(get(heap)?.inner.size))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_used_size(heap: *const NmbHeap) -> u64 {
    guard(0, || Ok(get(heap)?.inner.used.load(Relaxed)))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_allocated_size(heap: *const NmbHeap) -> u64 {
    guard(0, || Ok(get(heap)?.inner.size))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_max_available_size(heap: *const NmbHeap, alignment: u64) -> u64 {
    guard(0, || Ok(get(heap)?.inner.max_available(alignment)))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_set_purgeable_state(heap: *const NmbHeap, state: u64) -> u64 {
    guard(0, || Ok(purgeable(&get(heap)?.purgeable, state)))
}

/// A buffer in the heap: an automatic heap places it, a placement heap takes `offset` (`u64::MAX`: automatic placement).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new_buffer(heap: *const NmbHeap, length: u64, options: u64, offset: u64) -> *mut NmbBuffer {
    guard(std::ptr::null_mut(), || {
        let h = get(heap)?;
        let d = device_of(h.device);
        let length = length.max(1);
        let (at, placed) = if offset == u64::MAX {
            let sa = super::device::heap_buffer(d, length, options);
            let at = h.inner.place(sa.size, sa.align).ok_or("the heap has no room")?;
            (at, Some((at, sa.size)))
        } else {
            (offset, None)
        };
        match d.device.new_heap_buffer(h.inner.range(), at, length) {
            Ok(buffer) => {
                let key = MemoryKey::Block {
                    block: h.inner.block.id.get() as u64,
                    start: at,
                    end: at.saturating_add(length),
                };
                Ok(boxed(NmbBuffer::new_with_key(buffer, h.device, key, Hold::Heap(h.inner.clone(), placed), options)))
            }
            Err(why) => {
                if let Some(range) = placed {
                    h.inner.free(range);
                }
                Err(format!("heap buffer: {why}"))
            }
        }
    })
}

/// `heapBufferSizeAndAlignWithLength:options:`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_heap_buffer_size_and_align(
    device: *const NmbDevice,
    length: u64,
    options: u64,
    out: *mut u64,
) -> bool {
    guard(false, || {
        let sa = super::device::heap_buffer(get(device)?, length, options);
        let out = super::words(out as *const u64, 2, "answer")?.as_ptr() as *mut u64;
        // SAFETY: the header's two words.
        unsafe { (*out, *out.add(1)) = (sa.size, sa.align) };
        Ok(true)
    })
}

#[cfg(test)]
mod tests {
    use super::slab_is_idle_enough;
    use std::time::{Duration, Instant};

    #[test]
    fn slab_idle_trim_honors_idle_ms() {
        let now = Instant::now();
        let just_emptied = now - Duration::from_millis(50);
        let stale = now - Duration::from_millis(2500);
        // Memory-pressure trim (idle_ms == 0) frees any empty slab immediately.
        assert!(slab_is_idle_enough(None, now, 0));
        assert!(slab_is_idle_enough(Some(just_emptied), now, 0));
        // Periodic idle trim (watchIdleMemory, 2000 ms) keeps recently emptied slabs warm and frees stale ones.
        assert!(!slab_is_idle_enough(None, now, 2000));
        assert!(!slab_is_idle_enough(Some(just_emptied), now, 2000));
        assert!(slab_is_idle_enough(Some(stale), now, 2000));
    }
}
