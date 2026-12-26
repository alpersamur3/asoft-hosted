// SPDX-License-Identifier: MIT
//! The device: Turnip opened with no loader (crate::driver), rt's device on it, the bridge's index grants, its retire gate
//! and small-buffer pools; the device answers the frontend installs as methods; the counts of its telemetry rows.

use super::{boxed, copy_out, e, get, guard, release};
use crate::indices::Indices;
use metal2vulkan_runtime as rt;
use std::collections::BTreeSet;
use std::ffi::{c_char, c_void, CStr};
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};
use std::sync::{Arc, Mutex};

/// The order in which command buffers were made, and those not yet retired. Whatever a released object leaves (a texture or
/// sampler index, a small buffer's range, a heap's range) may be held by any command buffer made before its release, so it is
/// handed out again only once every such command buffer retired (rt's "Set 1 and index grants": the consumer keeps a released
/// ID back until then; the same holds for the bridge's own ranges of blocks).
#[derive(Default)]
pub struct RetireGate {
    next: AtomicU64,
    inner: Mutex<GateInner>,
}

#[derive(Default)]
struct GateInner {
    open: BTreeSet<u64>,
    waiting: Vec<(u64, Box<dyn FnOnce() + Send>)>,
}

impl RetireGate {
    /// A new command buffer's number, open until `close`.
    pub fn open(&self) -> u64 {
        let seq = self.next.fetch_add(1, Relaxed);
        self.inner.lock().unwrap_or_else(|p| p.into_inner()).open.insert(seq);
        seq
    }

    /// The command buffer retired (or was released never committed): runs what waited only for it and those before it.
    pub fn close(&self, seq: u64) {
        let ready = {
            let mut inner = self.inner.lock().unwrap_or_else(|p| p.into_inner());
            inner.open.remove(&seq);
            Self::take_ready(&mut inner)
        };
        for f in ready {
            f();
        }
    }

    /// Runs `f` once every command buffer made so far has retired: at once where none is open.
    pub fn after_retire(&self, f: impl FnOnce() + Send + 'static) {
        let stamp = self.next.load(Relaxed);
        let run_now = {
            let mut inner = self.inner.lock().unwrap_or_else(|p| p.into_inner());
            if inner.open.first().is_none_or(|&first| first >= stamp) {
                true
            } else {
                inner.waiting.push((stamp, Box::new(f)));
                return;
            }
        };
        if run_now {
            f();
        }
    }

    fn take_ready(inner: &mut GateInner) -> Vec<Box<dyn FnOnce() + Send>> {
        let low = inner.open.first().copied().unwrap_or(u64::MAX);
        let mut ready = Vec::new();
        let mut i = 0;
        while i < inner.waiting.len() {
            if inner.waiting[i].0 <= low {
                ready.push(inner.waiting.swap_remove(i).1);
            } else {
                i += 1;
            }
        }
        ready
    }

    /// Releases waiting for retirement.
    pub fn waiting(&self) -> usize {
        self.inner.lock().unwrap_or_else(|p| p.into_inner()).waiting.len()
    }
}

pub struct NmbDevice {
    pub(crate) device: rt::Device,
    pub(crate) indices: Arc<Indices>,
    pub(crate) gate: Arc<RetireGate>,
    pub(crate) pools: Arc<super::memory::SmallPools>,
    pub(crate) name: String,
    pub(crate) limits: ash::vk::PhysicalDeviceLimits,
    pub(crate) instance: rt::Instance,
    pub(crate) physical: rt::PhysicalDevice,
    /// The persistent cache's open (crate::shcache) and the scan of what it found.
    pub(crate) shcache: Arc<crate::shcache::Handle>,
}

static PANIC_NOTE: std::sync::atomic::AtomicPtr<c_void> = std::sync::atomic::AtomicPtr::new(std::ptr::null_mut());

/// Sends each panic's message, place and thread to `note` before the panic unwinds, then runs the hook installed before (rt's
/// threads catch no panic; on arm64e an unwind through them failed a pointer authentication, so the text is noted first).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_set_panic_note(note: Option<extern "C" fn(*const c_char)>) {
    PANIC_NOTE.store(note.map_or(std::ptr::null_mut(), |f| f as *mut c_void), std::sync::atomic::Ordering::Release);
    static HOOK: std::sync::Once = std::sync::Once::new();
    HOOK.call_once(|| {
        let earlier = std::panic::take_hook();
        std::panic::set_hook(Box::new(move |info| {
            let note = PANIC_NOTE.load(std::sync::atomic::Ordering::Acquire);
            if !note.is_null() {
                let thread = std::thread::current();
                let text = format!("rust panic on {}: {info}", thread.name().unwrap_or("?")).replace('\0', " ");
                if let Ok(text) = std::ffi::CString::new(text) {
                    // SAFETY: `note` was stored from an `extern "C" fn(*const c_char)`.
                    let note: extern "C" fn(*const c_char) = unsafe { std::mem::transmute(note) };
                    note(text.as_ptr());
                }
            }
            earlier(info);
        }));
    });
}

/// Opens the driver at `loader` (Turnip's dylib: its own instance entry, no Vulkan loader) and rt's device on its first device
/// above rt's floor, with its pipeline cache in `cache`.
pub fn open(loader: &str, cache: Option<&str>) -> Result<NmbDevice, String> {
    let driver = crate::driver::open(loader)?;
    let instance = driver.instance().map_err(e("instance"))?;
    let devices = instance.physical_devices().map_err(e("devices"))?;
    let mut refused = Vec::new();
    let mut shcache: Option<crate::shcache::Opened> = None;
    for physical in devices {
        if let Err(below) = physical.check() {
            refused.push(format!("{}: {below}", crate::driver::device_name(&instance, &physical)));
            continue;
        }
        let name = crate::driver::device_name(&instance, &physical);
        let mut options = rt::DeviceOptions::default();
        // The persistent cache (crate::shcache): the directory rt gets is the build's own under `cache`, bounded, probed
        // for writing, and none at all with asoft-shcache=0. Opened once per device, not once per physical device tried.
        let opened = shcache.get_or_insert_with(|| {
            crate::shcache::open(
                cache.map(std::path::Path::new),
                env!("NMB_RUNTIME_ID"),
                &crate::shcache::Settings::from_env(),
            )
        });
        options.pipeline_cache_dir = opened.dir.clone();
        options.pipeline_cache_cap = opened.lowering_cap;
        // rt 0005, off unless METAL2VULKAN_DONT_CARE_STORES=1 (boot word oneios-dont-care=1, an A/B of the speed only): rt
        // fixes a store as the rendering begins, and an encoder that ends its rendering early (a memory barrier, an
        // attachment read's feedback move, a copy of a texture over a buffer: RenderCommandEncoder::interrupt) begins it
        // again with LOAD. Turnip leaves a DONT_CARE store's tiles unwritten, so the draws before such a split were lost
        // (read in the code 2026-11-28 as the cause of v0.1.40's garbage band in page transitions). Stored, a split keeps them.
        // Ported onto metal2vulkan ea3ae5c as `DeviceOptions::dont_care_stores` (asoft/m2v-next, rt-port 0005).
        options.dont_care_stores =
            name.starts_with("Turnip") && std::env::var("METAL2VULKAN_DONT_CARE_STORES").is_ok_and(|v| v == "1");
        // rt 0006: the queues' global priority the plug-in asks for (high in the render server, so the compositor's frames do
        // not wait behind an app's), through whichever of the two extensions the device lists.
        options.queue_global_priority = match std::env::var("METAL2VULKAN_QUEUE_PRIORITY").as_deref() {
            Ok("low") => Some(ash::vk::QueueGlobalPriorityKHR::LOW),
            Ok("medium") => Some(ash::vk::QueueGlobalPriorityKHR::MEDIUM),
            Ok("high") => Some(ash::vk::QueueGlobalPriorityKHR::HIGH),
            Ok("realtime") => Some(ash::vk::QueueGlobalPriorityKHR::REALTIME),
            _ => None,
        };
        if options.queue_global_priority.is_some() {
            options.extensions.push(rt::DeviceExtension::new(c"VK_KHR_global_priority"));
            options.extensions.push(rt::DeviceExtension::new(c"VK_EXT_global_priority"));
        }
        // rt 0019 + 0026 + 0033: the pool's footprint of this process, set before its first device (a later set is
        // refused and changes nothing): METAL2VULKAN_BLOCK_MIB the unit (1..=64 MiB, default 16),
        // METAL2VULKAN_FREE_RESERVE_MS how long the idle reserves, the last empty texture block and the staging
        // region are kept (default 0: for the device's life, made ahead of need), METAL2VULKAN_IDLE_MS how long
        // surplus idle allocations (including > block_len long allocations) stay warm before vkFreeMemory (default
        // 250 ms; clamped 50..=60000 ms when nonzero), and METAL2VULKAN_IDLE_MAX_MIB the per-class cap on surplus
        // idle allocation bytes above which the oldest idle allocation is freed immediately (default 0: unlimited).
        let var = |name: &str| std::env::var(name).ok();
        rt::Footprint::set(rt::Footprint::parse_full(
            var("METAL2VULKAN_BLOCK_MIB").as_deref(),
            var("METAL2VULKAN_FREE_RESERVE_MS").as_deref(),
            var("METAL2VULKAN_IDLE_MS").as_deref(),
            var("METAL2VULKAN_IDLE_MAX_MIB").as_deref(),
        ));
        // A driver may refuse the priority (VK_ERROR_NOT_PERMITTED_KHR: ANV without CAP_SYS_NICE): the device is made
        // at the default one then, as Vulkan asks of an application.
        let device = match rt::Device::new(&physical, options.clone()) {
            Err(why) if options.queue_global_priority.is_some() && format!("{why}").contains("NOT_PERMITTED") => {
                options.queue_global_priority = None;
                rt::Device::new(&physical, options).map_err(e("device"))?
            }
            made => made.map_err(e("device"))?,
        };
        let indices = Arc::new(Indices::grant(&device).map_err(e("index grants"))?);
        let (_, raw) = instance.raw();
        // SAFETY: the instance listed the device.
        let limits = unsafe { raw.get_physical_device_properties(physical.raw()) }.limits;
        let opened = shcache.take().ok_or("shcache: not opened")?;
        let shcache = Arc::new(crate::shcache::Handle::new(opened));
        // What the directory holds, counted off the launch path; the rows wait for it (nmb_shcache_row).
        if let Some(dir) = shcache.opened.dir.clone() {
            crate::shcache::scan_in_background(dir, shcache.clone());
        }
        return Ok(NmbDevice {
            device,
            indices,
            gate: Arc::default(),
            pools: Arc::default(),
            name,
            limits,
            instance,
            physical,
            shcache,
        });
    }
    Err(format!("no device above metal2vulkan-rt's floor: {}", refused.join("; ")))
}

/// # Safety
/// `loader` and `cache` are C strings.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_open(loader: *const c_char, cache: *const c_char) -> *mut NmbDevice {
    guard(std::ptr::null_mut(), || {
        if loader.is_null() || cache.is_null() {
            return Err("loader and cache are required".into());
        }
        // SAFETY: the caller's contract.
        let (loader, cache) = unsafe { (CStr::from_ptr(loader), CStr::from_ptr(cache)) };
        let device = boxed(crate::boottime::timed(crate::boottime::Phase::Device, || {
            open(&loader.to_string_lossy(), Some(&cache.to_string_lossy()))
        })?);
        // The process's device, for the plug-in's rows that name none (m2v_memory_census).
        CURRENT.store(device, std::sync::atomic::Ordering::Release);
        Ok(device)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_release(device: *mut NmbDevice) {
    let _ = CURRENT.compare_exchange(
        device,
        std::ptr::null_mut(),
        std::sync::atomic::Ordering::AcqRel,
        std::sync::atomic::Ordering::Acquire,
    );
    release(device)
}

/// The device nmb_device_open made last in this process (the frontend makes one).
static CURRENT: std::sync::atomic::AtomicPtr<NmbDevice> = std::sync::atomic::AtomicPtr::new(std::ptr::null_mut());

/// Render encoders ended (abi::command), for the census's pass words.
pub(crate) static RENDER_ENCODERS: AtomicU64 = AtomicU64::new(0);

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_name(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || Ok(copy_out(&get(device)?.name, out, size)))
}

/// Metal's maxBufferLength: rt's own bound and the device's.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_max_buffer_length(device: *const NmbDevice) -> u64 {
    guard(0, || {
        let d = get(device)?;
        Ok(rt::MAX_BUFFER_LENGTH
            .min(d.limits.max_storage_buffer_range as u64)
            .max(256 << 20)
            .min(rt::MAX_BUFFER_LENGTH))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_max_threads_per_threadgroup(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        if out.is_null() {
            return Err("null size".into());
        }
        let l = &get(device)?.limits;
        let s = l.max_compute_work_group_size;
        // SAFETY: the header's three words.
        unsafe { std::slice::from_raw_parts_mut(out, 3) }.copy_from_slice(&[
            s[0].min(1024) as u64,
            s[1].min(1024) as u64,
            s[2].min(1024) as u64,
        ]);
        Ok(true)
    })
}

/// The translator source the runtime was built from (pin and patches), which keys the shader priming (PrimeShaders.h).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_runtime_build() -> *const c_char {
    concat!(env!("NMB_RUNTIME_ID"), "\0").as_ptr().cast()
}

static SCANOUT_CONVERT_AIR: &[u8] = include_bytes!(env!("NMB_SCANOUT_AIR"));
static FUNCTION_CONSTANT_AIR: &[u8] = include_bytes!(env!("NMB_FC_AIR"));
pub(crate) static FIXTURE_AIR: &[u8] = include_bytes!(env!("NMB_FIXTURE_AIR"));

fn air(bytes: &'static [u8], length: *mut usize) -> *const c_void {
    // SAFETY: the caller's contract (a writable length or null).
    if let Some(length) = unsafe { length.as_mut() } {
        *length = bytes.len();
    }
    bytes.as_ptr() as *const c_void
}

/// # Safety
/// `length` is writable or null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_scanout_convert_air(length: *mut usize) -> *const c_void {
    air(SCANOUT_CONVERT_AIR, length)
}

/// # Safety
/// `length` is writable or null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_fixture_air(length: *mut usize) -> *const c_void {
    air(FIXTURE_AIR, length)
}

/// # Safety
/// `length` is writable or null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_function_constant_air(length: *mut usize) -> *const c_void {
    air(FUNCTION_CONSTANT_AIR, length)
}

fn fill(out: *mut u64, values: &[u64]) -> bool {
    if out.is_null() {
        return false;
    }
    // SAFETY: the header's `values.len()` words.
    unsafe { std::slice::from_raw_parts_mut(out, values.len()) }.copy_from_slice(values);
    true
}

/// Pipeline makings (count, total us, longest us, waited us, failed), messages (info, warning+), shader cache hits, misses,
/// writes: from rt's metrics where it counts them, else 0.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_work_stats(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        let m = get(device)?.device.counters().metrics();
        Ok(fill(
            out,
            &[m.pipelines_created, m.pipeline_creation_nanos / 1000, 0, 0, 0, 0, 0, m.translations_loaded, 0, 0],
        ))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_shader_cache_detail(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        let m = get(device)?.device.counters().metrics();
        let mut words = [0u64; 24];
        words[0] = m.translations_loaded;
        Ok(fill(out, &words))
    })
}

#[repr(C)]
#[derive(Default)]
pub struct NmbShaderCacheStats {
    pub hits: u64,
    pub misses: u64,
    pub rejected: u64,
    pub read_failures: u64,
    pub writes: u64,
    pub write_failures: u64,
    pub evictions: u64,
    pub driver_loads: u64,
    pub driver_hits: u64,
    pub driver_misses: u64,
    pub driver_saves: u64,
    pub driver_truncated: u64,
    pub driver_mismatched: u64,
    pub driver_unchanged: u64,
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_shader_cache_stats(device: *const NmbDevice, out: *mut NmbShaderCacheStats) -> bool {
    guard(false, || {
        let d = get(device)?;
        let m = d.device.counters().metrics();
        let out = super::get_mut(out)?;
        // The old runtime's rows, from rt's counters: lowerings taken from the cache directory and made, the render
        // records that named a lowering the directory no longer held, and the pipeline blobs the device started from.
        *out = NmbShaderCacheStats {
            hits: m.translations_loaded,
            misses: m.translations,
            rejected: m.render_records_stale,
            driver_loads: d.shcache.opened.blob_files,
            ..Default::default()
        };
        Ok(true)
    })
}

/// rt's counters as the persistent cache's rows show them (crate::shcache::rows).
fn shcache_counters(d: &NmbDevice) -> crate::shcache::Counters {
    let counters = d.device.counters();
    let m = counters.metrics();
    crate::shcache::Counters {
        hits: m.translations_loaded,
        misses: m.translations,
        records_read: m.render_records_read,
        records_stale: m.render_records_stale,
        pipelines: m.pipelines_created,
        pipeline_nanos: m.pipeline_creation_nanos,
        written: m.cache_bytes_written,
        dropped: m.cache_writes_dropped,
        before_seed: m.creations_before_seed,
        looks_skipped: m.pipeline_cache_looks_skipped,
        replaced: m.pipeline_caches_replaced,
        writes_skipped: m.pipeline_cache_writes_skipped,
        cache_bytes: counters.gauges().pipeline_cache_bytes,
    }
}

/// The persistent cache's row `index` of this process's device, as text into `out` (63 characters and a NUL at most), for the
/// plug-in's kernel text rows and the iOS log: 0 what the open found (or that the cache is off or denied), 1 hits and misses
/// of the lowerings, pipelines made and bytes saved, 2 the rarer figures, 3 where the directory is (`SC dir kept|home|group|temp <name>`). Returns the row's length, 0 where there is none (no
/// device yet, a row with nothing to say, or the open's scan not finished, which only row 0 waits for).
///
/// # Safety
/// `out` holds `size` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_shcache_row(index: u32, out: *mut c_char, size: usize) -> usize {
    let device = CURRENT.load(std::sync::atomic::Ordering::Acquire);
    if device.is_null() || out.is_null() || size == 0 {
        return 0;
    }
    guard(0, || {
        let d = get(device)?;
        let h = &d.shcache;
        let found = h.shared.found();
        if index == 0 && h.opened.dir.is_some() && found.is_none() {
            return Ok(0);
        }
        let rows = crate::shcache::rows(&h.opened, found, &shcache_counters(d));
        let dir_row = crate::shcache::dir_row(&h.opened);
        let row = match index {
            3 => dir_row.as_str(),
            _ => rows.get(index as usize).map_or("", String::as_str),
        };
        if row.is_empty() {
            return Ok(0);
        }
        Ok(copy_out(row, out, size).min(size.saturating_sub(1)))
    })
}

/// Whether the persistent cache is on in this process's device: 1 on, 0 off or none yet, 2 denied (memory only).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_shcache_status() -> u32 {
    let device = CURRENT.load(std::sync::atomic::Ordering::Acquire);
    guard(0, || {
        let d = get(device)?;
        Ok(match d.shcache.opened.status {
            crate::shcache::Status::On => 1,
            crate::shcache::Status::Denied => 2,
            _ => 0,
        })
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_texture_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        let g = get(device)?.device.counters().gauges();
        Ok(fill(out, &[0, 0, 0, g.shadows, 0, 0, 0, 0]))
    })
}

/// Whether the device lists and the runtime enabled the extensions that decide how a pass reads its attachments, as eight words:
/// `VK_KHR_dynamic_rendering_local_read` listed; `VK_EXT_rasterization_order_attachment_access` listed, enabled;
/// `VK_EXT_attachment_feedback_loop_layout` listed, enabled; `VK_EXT_shader_tile_image` listed, enabled; `VK_KHR_multiview` listed.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_attach_probe(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        let text = get(device)?.device.attachment_read_probe();
        let mut words = [0u64; 8];
        for (w, c) in words.iter_mut().zip(text.chars().filter(|c| c.is_ascii_digit())) {
            *w = u64::from(c.to_digit(10).unwrap_or(0));
        }
        Ok(fill(out, &words))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_pass_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        get(device)?;
        Ok(fill(out, &[0; 10]))
    })
}

/// The MEM row: pooled bytes live and placed, empty kept, dedicated, host imports; allocated so far; pooled and dedicated blocks;
/// blocks made and released. From rt's gauges: its allocations of both classes, the placed blocks and textures, the idle bytes,
/// the textures' own allocations, the imports; the blocks live.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_memory_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        let d = get(device)?;
        let g = d.device.counters().gauges();
        let m = d.device.counters().metrics();
        let allocations = g.shared_allocation_bytes + g.private_allocation_bytes;
        let placed = g.shared_placed_bytes + g.private_placed_bytes + g.texture_block_bytes;
        let idle = g.shared_idle_bytes + g.private_idle_bytes;
        Ok(fill(
            out,
            &[
                allocations,
                placed,
                idle,
                g.texture_own_bytes,
                g.import_bytes,
                allocations + g.texture_own_bytes + g.import_bytes,
                g.blocks,
                0,
                m.consumer_allocations,
                m.allocations_freed,
            ],
        ))
    })
}

/// The old runtime's stage ring (bridge patch 0022) has no counterpart in rt: no records.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_stage_ring_read(from: u64, _out: *mut c_void, _max: usize, next: *mut u64) -> usize {
    // SAFETY: the caller's contract (writable or null).
    if let Some(next) = unsafe { next.as_mut() } {
        *next = from;
    }
    0
}

/// rt frees idle allocations itself after 250 ms (its README, "Memory blocks and buffers"); the bridge gives back its empty small
/// buffer slabs. Returns how many went.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_release_kept_memory(device: *const NmbDevice) -> usize {
    guard(0, || Ok(get(device)?.pools.trim()))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_allocation_sites(_out: *mut u64, _max: usize) -> usize {
    0
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_no_copy_remaps(out: *mut u64) -> bool {
    fill(out, &[0, 0])
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_scheduler_counts(device: *const NmbDevice, out: *mut u64) -> bool {
    guard(false, || {
        let d = get(device)?;
        let m = d.device.counters().metrics();
        let mut words = [0u64; 16];
        words[0] = m.submissions;
        words[1] = d.gate.waiting() as u64;
        Ok(fill(out, &words))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_trim_memory(device: *const NmbDevice, idle_ms: u32) -> u32 {
    guard(0, || Ok(get(device)?.pools.trim_idle(idle_ms) as u32))
}

/// The old runtime's hold-back (Droid-VM 0020) has no counterpart: rt keeps one 16 MiB reserve per class and frees the rest
/// after 250 ms idle. The bridge gives back its empty slabs.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_hold_back_memory(device: *const NmbDevice, on: bool) -> usize {
    guard(0, || Ok(if on { get(device)?.pools.trim() } else { 0 }))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_last_warning(out: *mut c_char, size: usize) -> usize {
    guard(0, || Ok(copy_out("", out, size)))
}

// ---- device answers ----

/// Apple's private counts (NSUInteger), as the old runtime (624bab3 + its 51 patches) answered them on Turnip's Adreno 750
/// (dumped on the laptop over the noop DRM shim, 2026-11-24; userland/metal/rt/README.md); `None`: no answer of the device's
/// (the selector is not installed). The limits the Vulkan device states are read from it.
const PRIVATE_COUNTS: &[(&str, Option<u64>)] = &[
    // Adreno 750 shader processors (matches NativeBridgeMetalFrontend.mm's gpuCoreCount for MPSCore).
    ("gpuCoreCount", Some(8)),
    // Matches supportsVertexAmplificationCount: (1 | 2 | 4).
    ("maxVertexAmplificationCount", Some(4)),
    ("deviceLinearTextureAlignmentBytes", Some(16)),
    ("linearTextureAlignmentBytes", Some(16)),
    ("iosurfaceTextureAlignmentBytes", Some(16)),
    ("iosurfaceReadOnlyTextureAlignmentBytes", Some(16)),
    ("maxVertexBuffers", Some(31)),
    ("maxFragmentBuffers", Some(31)),
    ("maxComputeBuffers", Some(31)),
    ("maxTileBuffers", Some(31)),
    ("maxVertexTextures", Some(128)),
    ("maxFragmentTextures", Some(128)),
    ("maxComputeTextures", Some(128)),
    ("maxTileTextures", Some(128)),
    ("maxVertexSamplers", Some(16)),
    ("maxFragmentSamplers", Some(16)),
    ("maxComputeSamplers", Some(16)),
    ("maxTileSamplers", Some(16)),
    ("maxComputeLocalMemorySizes", Some(31)),
    // Filled dynamically from VkPhysicalDeviceLimits::max_compute_shared_memory_size below.
    ("maxComputeThreadgroupMemory", Some(0)),
    ("maxComputeThreadgroupMemoryAlignmentBytes", Some(16)),
    // Adreno 750 tile/imageblock storage bits (RenderBox / CoreImage inspect this for tile-sized storage queries).
    ("maxFramebufferStorageBits", Some(512)),
    ("maxPredicatedNestingDepth", Some(4294967295)),
    ("maxRasterizationRateLayerCount", Some(2)),
    ("maxTextureWidth2D", Some(0)),
    ("maxTextureHeight2D", Some(0)),
    ("maxTextureLayers", Some(0)),
    ("maxTotalComputeThreadsPerThreadgroup", Some(0)),
    ("maxViewportCount", Some(0)),
];

/// Apple's private flags (BOOL), as above.
const PRIVATE_FLAGS: &[(&str, Option<bool>)] = &[
    ("isFramebufferReadSupported", Some(true)),
    // Filled dynamically from max_color_attachments > 4 below.
    ("isLargeMRTSupported", Some(false)),
    ("isRGB10A2GammaSupported", Some(true)),
    ("supportsBufferWithAddressRanges", Some(false)),
    ("supportsBufferWithIOSurface", Some(false)),
    ("supportsCommandBufferJump", Some(true)),
    ("supportsComputeCompressedTextureWrite", Some(false)),
    ("supportsConditionalLoadStore", Some(false)),
    ("supportsDynamicAttributeStride", Some(true)),
    // true again (rt patch 0012, 2026-11-28): a texture of an extended-range form over a buffer or a surface keeps Apple's
    // bytes there (`Buffer::new_xr_texture`: its float image is decoded from them and encoded back by a compute pass at the
    // submissions), so an XR IOSurface that a CPU or another process writes or reads is the encoding Apple's own runtime
    // leaves. v0.1.45 answered false to every process (the poster extensions' XR surfaces, which backboardd sampled through
    // RG11B10Float/RGBA16Float, were the S24 Ultra's glitches in transitions). The frontend still withholds it from the
    // render server, whose framebuffer is 8-bit.
    ("supportsExtendedXR10Formats", Some(true)),
    ("supportsFloat16BCubicFiltering", Some(false)),
    ("supportsHeapWithAddressRanges", Some(false)),
    ("supportsImageBlocks", Some(false)),
    // Adreno 750 / Turnip does not implement Apple's lossy texture compression; reporting false keeps QuartzCore/UIKit
    // off lossy-compressed surfaces when CADeviceIsVirtualized=0.
    ("supportsLossyCompression", Some(false)),
    ("supportsMemoryOrderAtomics", Some(true)),
    ("supportsNativeHardwareFP16", Some(true)),
    ("supportsNonSquareTileShaders", Some(false)),
    ("supportsProgrammableSamplePositions", Some(true)),
    ("supportsResourceDetachBacking", Some(false)),
    ("supportsSharedTextureHandles", Some(true)),
    ("supportsSIMDReduction", Some(true)),
    ("supportsSIMDShuffleAndFill", Some(true)),
    ("supportsTexture2DMultisampleArray", Some(true)),
    ("supportsTileShaders", Some(false)),
];

/// The public queries, with their kind (NMB_ANSWER_*).
const PUBLIC_ANSWERS: &[(&str, u32)] = &[
    ("maxThreadgroupMemoryLength", 0),
    ("argumentBuffersSupport", 0),
    ("readWriteTextureSupport", 0),
    ("maxColorAttachments", 0),
    ("minConstantBufferAlignmentBytes", 0),
    ("maxArgumentBufferSamplerCount", 0),
    ("deviceLinearReadOnlyTextureAlignmentBytes", 0),
    ("areRasterOrderGroupsSupported", 1),
    ("supportsRasterOrderGroups", 1),
    ("isDepth24Stencil8PixelFormatSupported", 1),
    ("areProgrammableSamplePositionsSupported", 1),
    ("supports32BitFloatFiltering", 1),
    ("supportsMemorylessRenderTargets", 1),
    ("supportsSamplerReductionMode", 1),
    ("supportsYCBCRFormats", 1),
    ("supportsYCBCRPackedFormats", 1),
    ("supportsYCBCRFormatsPQ", 1),
    ("supportsYCBCRFormatsXR", 1),
    ("supportsYCBCRFormats12", 1),
    ("supportsYCBCRPackedFormats12", 1),
    ("supportsSIMDGroup", 1),
    ("minimumLinearTextureAlignmentForPixelFormat:", 2),
    ("supportsTextureSampleCount:", 3),
    ("supportsVertexAmplificationCount:", 3),
    ("supportsRasterizationRateMapWithLayerCount:", 3),
    ("supportsFamily:", 3),
    ("supportsPrimitiveType:", 3),
    ("supportsTextureWriteRoundingMode:", 3),
];

/// The GPU families `supportsFamily:` answers true: the old bridge's TARGET_FAMILIES (Apple1, Apple2, Apple3, Common1, Common2),
/// which the OS takes its only working path through (Core Image's Metal context needs Apple2; QuartzCore splits frames where
/// Apple3 is false). The old runtime's rows met no family on the Adreno 750 by themselves.
const TARGET_FAMILIES: [i64; 5] = [1001, 1002, 1003, 3001, 3002];

fn answer_selectors() -> &'static [(std::ffi::CString, u32)] {
    static ALL: std::sync::OnceLock<Vec<(std::ffi::CString, u32)>> = std::sync::OnceLock::new();
    ALL.get_or_init(|| {
        let counts = PRIVATE_COUNTS.iter().map(|(s, _)| (*s, 0));
        let flags = PRIVATE_FLAGS.iter().map(|(s, _)| (*s, 1));
        counts
            .chain(flags)
            .chain(PUBLIC_ANSWERS.iter().copied())
            .map(|(s, kind)| (std::ffi::CString::new(s).expect("selector"), kind))
            .collect()
    })
}

/// # Safety
/// `kind` is writable or null.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_answer_selector(index: usize, kind: *mut u32) -> *const c_char {
    let Some((selector, k)) = answer_selectors().get(index) else { return std::ptr::null() };
    // SAFETY: the caller's contract.
    if let Some(kind) = unsafe { kind.as_mut() } {
        *kind = *k;
    }
    selector.as_ptr()
}

fn format_has(d: &NmbDevice, format: ash::vk::Format, feature: ash::vk::FormatFeatureFlags) -> bool {
    let (_, raw) = d.instance.raw();
    // SAFETY: the instance listed the device.
    let p = unsafe { raw.get_physical_device_format_properties(d.physical.raw(), format) };
    p.optimal_tiling_features.contains(feature)
}

static AMPLIFICATION: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(true);
thread_local! {
    // Per thread: CoreRE makes pipelines on several threads at once, and the hint is set and taken by the one thread's creation.
    static AMPLIFICATION_HINT: std::cell::Cell<u32> = const { std::cell::Cell::new(1) };
}

fn amplification_on() -> bool {
    AMPLIFICATION.load(Relaxed)
}

/// The frontend's `asoft-amp` switch (default on): on, the device answers 1 and 2 for
/// `supportsVertexAmplificationCount:` and 2 for `maxVertexAmplificationCount`, and a render
/// pipeline made after `nmb_render_pipeline_amplification` is drawn one amplification at a time;
/// off, today's answers (1, 2 and 4) and pipelines of amplification 1.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_amplification_enable(on: bool) {
    AMPLIFICATION.store(on, Relaxed);
}

/// The `maxVertexAmplificationCount` of the next render pipeline this thread's frontend makes
/// (`nmb_render_pipeline_new*` reads and clears it: Apple's descriptor struct has no field for it).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_render_pipeline_amplification(count: u64) {
    AMPLIFICATION_HINT.with(|h| h.set(if amplification_on() { count.clamp(1, 2) as u32 } else { 1 }));
}

pub(crate) fn take_amplification_hint() -> u32 {
    AMPLIFICATION_HINT.with(|h| h.replace(1))
}

/// `amplified draws, the draws they made, the layered ones` (`rt::amplified_draw_counts`).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_amplified_draw_counts(out: *mut u64) {
    if !out.is_null() {
        let counts = rt::amplified_draw_counts();
        // SAFETY: the frontend's `out` holds three words.
        unsafe { std::ptr::copy_nonoverlapping(counts.as_ptr(), out, 3) };
    }
}

fn device_answer(d: &NmbDevice, selector: &str, arg: u64) -> Result<u64, String> {
    let l = &d.limits;
    let none = || format!("the device has no answer for {selector}");
    if let Some((_, value)) = PRIVATE_COUNTS.iter().find(|(s, _)| *s == selector) {
        return Ok(match selector {
            "maxComputeThreadgroupMemory" => l.max_compute_shared_memory_size as u64,
            "maxTextureWidth2D" | "maxTextureHeight2D" => l.max_image_dimension2_d as u64,
            "maxTextureLayers" => l.max_image_array_layers as u64,
            "maxTotalComputeThreadsPerThreadgroup" => l.max_compute_work_group_invocations.min(1024) as u64,
            "maxViewportCount" => l.max_viewports as u64,
            // Two views as the runtime draws them (kit 29), the old 4 with the switch off.
            "maxVertexAmplificationCount" if amplification_on() => 2,
            _ => value.ok_or_else(none)?,
        });
    }
    if let Some((_, value)) = PRIVATE_FLAGS.iter().find(|(s, _)| *s == selector) {
        return Ok(match selector {
            "isLargeMRTSupported" => u64::from(l.max_color_attachments.min(l.max_fragment_output_attachments) > 4),
            _ => u64::from(value.ok_or_else(none)?),
        });
    }
    use ash::vk::{Format, FormatFeatureFlags as F};
    Ok(match selector {
        "maxThreadgroupMemoryLength" => l.max_compute_shared_memory_size as u64,
        "argumentBuffersSupport" => d.device.argument_buffers_support().as_raw() as u64,
        "readWriteTextureSupport" => d.device.read_write_texture_support().as_raw() as u64,
        "maxColorAttachments" => (rt::MAX_COLOR_ATTACHMENTS as u64)
            .min(l.max_color_attachments.min(l.max_fragment_output_attachments) as u64),
        // rt binds a buffer at any offset a scalar's alignment allows.
        "minConstantBufferAlignmentBytes" => 4,
        // Metal's 2048 of a tier 2 device, held to rt's sampler indices (1..3999).
        "maxArgumentBufferSamplerCount" => 2048,
        "deviceLinearReadOnlyTextureAlignmentBytes" => 16,
        "areRasterOrderGroupsSupported" | "supportsRasterOrderGroups" => {
            d.device.extensions().iter().any(|x| x.as_c_str() == ash::ext::fragment_shader_interlock::NAME) as u64
        }
        "isDepth24Stencil8PixelFormatSupported" => {
            format_has(d, Format::D24_UNORM_S8_UINT, F::DEPTH_STENCIL_ATTACHMENT) as u64
        }
        "areProgrammableSamplePositionsSupported" => 1,
        "supports32BitFloatFiltering" => {
            format_has(d, Format::R32G32B32A32_SFLOAT, F::SAMPLED_IMAGE_FILTER_LINEAR) as u64
        }
        // A Memoryless texture is a Private one here (super::Options::storage_mode).
        "supportsMemorylessRenderTargets" => 1,
        // The old runtime answered false on the Adreno 750.
        "supportsSamplerReductionMode" => 0,
        // Two-plane 8-bit and 10-bit YCbCr/RGB formats (4:2:0, 4:2:2, 4:4:4, unpacked and packed,
        // Converted, sRGB and raw Codes) are converted on the GPU via `Buffer::new_ycbcr_texture`
        // (rt patch 0011). PQ, XR and 12-bit variants stay 0 so CoreAnimation sticks to 8/10-bit SDR.
        "supportsYCBCRFormats" | "supportsYCBCRPackedFormats" => 1,
        "supportsYCBCRFormatsPQ"
        | "supportsYCBCRFormatsXR"
        | "supportsYCBCRFormats12"
        | "supportsYCBCRPackedFormats12" => 0,
        "supportsSIMDGroup" => 1,
        "minimumLinearTextureAlignmentForPixelFormat:" => {
            linear_texture_alignment(d, super::pixel_format(arg, "pixel format")?, arg)?
        }
        "supportsTextureSampleCount:" => d.device.supports_texture_sample_count(arg.min(64) as u32) as u64,
        // As the old runtime answered: 1, 2 and 4 views, rate maps of 1 and 2 layers, every primitive type and rounding mode.
        "supportsVertexAmplificationCount:" => match amplification_on() {
            true => matches!(arg, 1 | 2) as u64,
            false => matches!(arg, 1 | 2 | 4) as u64,
        },
        "supportsRasterizationRateMapWithLayerCount:" => matches!(arg, 1 | 2) as u64,
        "supportsFamily:" => TARGET_FAMILIES.contains(&(arg as i64)) as u64,
        "supportsPrimitiveType:" => (arg <= 4) as u64,
        "supportsTextureWriteRoundingMode:" => (arg <= 2) as u64,
        _ => return Err(format!("{selector} is not a device query of the bridge")),
    })
}

/// # Safety
/// `selector` is a C string; `out` is writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_device_answer(
    device: *const NmbDevice,
    selector: *const c_char,
    arg: u64,
    out: *mut u64,
) -> bool {
    guard(false, || {
        if selector.is_null() || out.is_null() {
            return Err("null selector or answer".into());
        }
        // SAFETY: the caller's contract.
        let selector = unsafe { CStr::from_ptr(selector) }.to_str().map_err(e("selector"))?;
        let answer = device_answer(get(device)?, selector, arg)?;
        // SAFETY: as above.
        unsafe { *out = answer };
        Ok(true)
    })
}

/// `vendorName`: the Vulkan device's PCI vendor, named where known.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_vendor_name(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let d = get(device)?;
        let (_, raw) = d.instance.raw();
        // SAFETY: the instance listed the device.
        let id = unsafe { raw.get_physical_device_properties(d.physical.raw()) }.vendor_id;
        let name = match id {
            0x5143 => "Qualcomm".to_string(),
            0x106b => "Apple".to_string(),
            0x10de => "NVIDIA".to_string(),
            0x1002 => "AMD".to_string(),
            0x8086 => "Intel".to_string(),
            0x13b5 => "ARM".to_string(),
            _ => format!("0x{id:04x}"),
        };
        Ok(copy_out(&name, out, size))
    })
}

/// kit 46: what the physical device offers that the visionOS build asks about, as one short line:
/// `vkf hdr<ext>/<feature> dsb<feature>/<maxFragmentDualSrcAttachments> st<a><b><c><d> rwf<read><write>`. `hdr`: VK_EXT_texture_compression_astc_hdr
/// listed / textureCompressionASTC_HDR; `dsb`: dualSrcBlend / the limit; `st`: one hex digit for each of B8G8R8A8_UNORM, B8G8R8A8_SRGB, R8G8B8A8_SRGB and
/// R8G8B8A8_UNORM (optimal tiling: 1 STORAGE_IMAGE, 2 STORAGE_READ_WITHOUT_FORMAT, 4 STORAGE_WRITE_WITHOUT_FORMAT); `rwf`: the features
/// shaderStorageImageReadWithoutFormat / WriteWithoutFormat. Device creation enables dualSrcBlend, the storage features and the HDR feature where the
/// device reports them, so these are also what the translator sees.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_feature_report(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        let d = get(device)?;
        let (_, raw) = d.instance.raw();
        let p = d.physical.raw();
        // SAFETY: the instance listed the device.
        let listed = unsafe { raw.enumerate_device_extension_properties(p) }.unwrap_or_default();
        let ext = listed.iter().any(|e| e.extension_name_as_c_str().is_ok_and(|n| n == ash::ext::texture_compression_astc_hdr::NAME));
        let mut hdr = ash::vk::PhysicalDeviceTextureCompressionASTCHDRFeatures::default();
        let bary_ext = listed.iter().any(|e| e.extension_name_as_c_str().is_ok_and(|n| n == ash::khr::fragment_shader_barycentric::NAME));
        let mut bary = ash::vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR::default();
        let mut f2 = ash::vk::PhysicalDeviceFeatures2::default().push_next(&mut hdr);
        if bary_ext {
            f2 = f2.push_next(&mut bary);
        }
        // SAFETY: the instance listed the device; the chain is ours.
        unsafe { raw.get_physical_device_features2(p, &mut f2) };
        let f = f2.features;
        let mut st = String::new();
        for format in [
            ash::vk::Format::B8G8R8A8_UNORM,
            ash::vk::Format::B8G8R8A8_SRGB,
            ash::vk::Format::R8G8B8A8_SRGB,
            ash::vk::Format::R8G8B8A8_UNORM,
        ] {
            let mut p3 = ash::vk::FormatProperties3::default();
            let mut p2 = ash::vk::FormatProperties2::default().push_next(&mut p3);
            // SAFETY: as above.
            unsafe { raw.get_physical_device_format_properties2(p, format, &mut p2) };
            let o = p3.optimal_tiling_features;
            let mut digit = 0u32;
            if o.contains(ash::vk::FormatFeatureFlags2::STORAGE_IMAGE) {
                digit |= 1;
            }
            if o.contains(ash::vk::FormatFeatureFlags2::STORAGE_READ_WITHOUT_FORMAT) {
                digit |= 2;
            }
            if o.contains(ash::vk::FormatFeatureFlags2::STORAGE_WRITE_WITHOUT_FORMAT) {
                digit |= 4;
            }
            st.push(char::from_digit(digit, 16).unwrap_or('?'));
        }
        let text = format!(
            "vkf hdr{}/{} dsb{}/{} st{} rwf{}{} bc{}/{}",
            u32::from(ext),
            hdr.texture_compression_astc_hdr,
            f.dual_src_blend,
            d.limits.max_fragment_dual_src_attachments,
            st,
            f.shader_storage_image_read_without_format,
            f.shader_storage_image_write_without_format,
            u32::from(bary_ext),
            u32::from(bary.fragment_shader_barycentric != 0),
        );
        Ok(copy_out(&text, out, size))
    })
}

/// No family rows in rt: the waived families are the five `supportsFamily:` answers true, with no rows to name.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_family_waivers(device: *const NmbDevice, out: *mut c_char, size: usize) -> usize {
    guard(0, || {
        get(device)?;
        Ok(copy_out("Apple1 0:\nApple2 0:\nApple3 0:\nCommon1 0:\nCommon2 0:\n", out, size))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_family_blockers(
    device: *const NmbDevice,
    family: i64,
    out: *mut c_char,
    size: usize,
) -> usize {
    guard(0, || {
        get(device)?;
        let text = if TARGET_FAMILIES.contains(&family) {
            String::new()
        } else {
            format!("{family}: metal2vulkan-rt states no family rows\n")
        };
        Ok(copy_out(&text, out, size))
    })
}

/// Linear texture row alignment (16 bytes for every uncompressed non-depth/stencil format).
/// rt's `minimum_linear_texture_alignment` returns Turnip's VK_IMAGE_TILING_LINEAR pitch rounding (512 bytes), which makes
/// CoreAnimation in backboardd refuse every framebuffer IOSurface (row bytes 5760 and 5888 are not 512-aligned -> black
/// screen). rt's `Buffer::new_texture` takes any whole-texel pitch (using its optimal-image over-copy path for every
/// `import_host_memory` IOSurface regardless), and 16 matches Apple Metal and the old runtime.
fn linear_texture_alignment(d: &NmbDevice, pf: rt::PixelFormat, asked: u64) -> Result<u64, String> {
    let info = d.device.pixel_format_info(pf.as_raw() as u64);
    if !info.describes_a_format() || info.flags & 0x400 != 0 || metal2vulkan::metal::format::is_depth_stencil(pf) {
        return Err(format!("pixel format {asked} is not linear"));
    }
    let _ = d.device.minimum_linear_texture_alignment(pf).map_err(e("linear texture alignment"))?;
    Ok(16)
}

/// `requiredLinearTextureBytesPerRowForDescriptor:` (Apple SPI): a row of `width` texels of `format` rounded up to its linear
/// alignment; 0 for a format no buffer can back.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_linear_bytes_per_row(device: *const NmbDevice, format: u64, width: u64) -> u64 {
    guard(0, || {
        let d = get(device)?;
        let pf = super::pixel_format(format, "pixel format")?;
        let alignment = linear_texture_alignment(d, pf, format)?;
        let info = d.device.pixel_format_info(pf.as_raw() as u64);
        // flags 0x400: a format of blocks; words[0]: the bytes of a texel.
        let texel = if info.flags & 0x400 != 0 { 0 } else { info.words[0] };
        if texel == 0 {
            return Err(format!("pixel format {format} has no texel size"));
        }
        Ok((width * texel).div_ceil(alignment) * alignment)
    })
}

/// Bytes a buffer of `length` takes and its alignment, of a heap.
pub(crate) fn heap_buffer(d: &NmbDevice, length: u64, options: u64) -> rt::SizeAndAlign {
    d.device.heap_buffer_size_and_align(length, options)
}

// Every handle class below names the device it was made on by a raw pointer it never frees: the frontend releases a device
// only after its objects (its one device lives as long as the process).
pub(crate) type DeviceRef = *const NmbDevice;

pub(crate) fn device_of<'a>(d: DeviceRef) -> &'a NmbDevice {
    // SAFETY: see DeviceRef.
    unsafe { &*d }
}

#[allow(dead_code)]
fn _assert_send() {
    fn is_send<T: Send + Sync>() {}
    is_send::<RetireGate>();
}

// The old patched runtime's telemetry the plug-in imports weakly (a static link needs them defined): the command pool row
// (m2v-spare-command-pools.patch), the placement sites (Droid-VM 0028) and the pool report (Droid-VM 0031). rt has none of
// these structures; each answers nothing, so the rows they feed stay silent.

#[unsafe(no_mangle)]
pub extern "C" fn m2v_command_pool_census(_out: *mut u64, _count: usize) -> usize {
    0
}

#[unsafe(no_mangle)]
pub extern "C" fn m2v_placement_sites(_out: *mut u8, _size: usize) -> usize {
    0
}

#[unsafe(no_mangle)]
pub extern "C" fn m2v_pool_report(_out: *mut u8, _size: usize) -> usize {
    0
}

/// The GPU memory row's census (userland/metal/CommandPoolRow.inc, the GM and RP lines), in its 16 words, from rt's gauges:
/// [0] units (16 MiB, or METAL2VULKAN_BLOCK_MIB: rt 0019) holding a block, [1] the bytes of rt's allocations, [2] the bytes placed
/// in them (blocks and textures),
/// [3] idle allocations (counted as units of the unit), [4] their bytes, [5] 0, [6] textures' allocations of their own,
/// [7], [8] 0 (rt keeps no spare image blocks: an idle allocation goes after 250 ms), [9] imports, [10] their bytes, [11] 0,
/// [12] render encoders ended, [13] their render passes begun (one each and one per split), [14] splits, [15] splits at a
/// memory barrier (rt 0008). Returns 16 once a device is open, else 0.
///
/// # Safety
/// `out` holds `count` words.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn m2v_memory_census(out: *mut u64, count: usize) -> usize {
    let device = CURRENT.load(std::sync::atomic::Ordering::Acquire);
    if device.is_null() || out.is_null() || count < 16 {
        return 0;
    }
    guard(0, || {
        let d = get(device)?;
        let g = d.device.counters().gauges();
        let m = d.device.counters().metrics();
        let idle = g.shared_idle_bytes + g.private_idle_bytes;
        let encoders = RENDER_ENCODERS.load(Relaxed);
        let words = [
            g.private_units,
            g.shared_allocation_bytes + g.private_allocation_bytes,
            // `private_placed_bytes` already includes texture blocks (`Places::place`), so use
            // `private_take_bytes` (consumer buffer/heap takes) + `texture_block_bytes` (placed
            // textures) to avoid double-counting texture bytes.
            g.shared_placed_bytes + g.private_take_bytes + g.texture_block_bytes,
            idle.div_ceil(rt::MemoryClass::Private.block_len()),
            idle,
            0,
            g.texture_own_bytes,
            0,
            0,
            g.imports,
            g.import_bytes,
            0,
            encoders,
            encoders + m.render_pass_splits,
            m.render_pass_splits,
            m.render_pass_barrier_splits,
        ];
        // SAFETY: the caller's 16 words or more.
        unsafe { std::slice::from_raw_parts_mut(out, 16) }.copy_from_slice(&words);
        Ok(16)
    })
}
