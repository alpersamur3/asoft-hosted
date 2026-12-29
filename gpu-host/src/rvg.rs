// SPDX-License-Identifier: LGPL-3.0-or-later
//! reims-vgpu's C API (`reims_vgpu.h`, `rvg_*`), by dlopen: the floor report needs none of it, so the
//! program runs with the library absent. The declarations restate the header's structs and
//! constants (its ABI); tests/abi_check.c compiles the header and prints the sizes this file asserts.

use std::ffi::{c_char, c_void, CStr, CString};

pub const RVG_OK: u32 = 0;
pub const RVG_GUEST_ARCH_ARM64: u32 = 1;
/// RVG_GRAPHICS_REGISTERS_SIZE: the size of BAR 0.
pub const REGISTERS_SIZE: u32 = 4096;
/// RVG_GRAPHICS_MSIX_OFFSET: the library decodes BAR 0 below this offset only.
pub const MSIX_OFFSET: u64 = 2048;
/// RVG_GRAPHICS_MSIX_VECTORS.
pub const MSIX_VECTORS: u32 = 1;
/// reims_vgpu_graphics::REGION_SIZE: the region the device takes, fixed by the library (1 GiB).
pub const REGION_SIZE: u64 = 1 << 30;

// BAR 0's registers (reims_graphics_wire.h, RGFX_REG_*), 32-bit reads of rvg_graphics_device_mmio_read.
pub const REG_MAGIC: u64 = 0;
pub const REG_VERSION: u64 = 4;
pub const REG_FEATURES_LO: u64 = 8;
pub const REG_FEATURES_HI: u64 = 12;
pub const REG_STATUS: u64 = 16;
pub const REG_REGION_SIZE_LO: u64 = 20;
pub const REG_REGION_SIZE_HI: u64 = 24;

#[repr(C)]
pub struct RvgGraphicsDevice {
    _private: [u8; 0],
}

pub type RaiseFn = unsafe extern "C" fn(ctx: *mut c_void, vector: u32);
pub type DestroyFn = unsafe extern "C" fn(ctx: *mut c_void);

/// RvgGraphicsCallbacks. The function pointers this host does not give are NULL.
#[repr(C)]
pub struct Callbacks {
    pub struct_size: u32,
    pub ctx: *mut c_void,
    pub destroy: Option<DestroyFn>,
    pub raise_interrupt: Option<RaiseFn>,
    pub cursor_glyph: *const c_void,
    pub cursor_show: *const c_void,
    pub cursor_move: *const c_void,
    pub route_doorbell: *const c_void,
    pub route_doorbell_page: *const c_void,
    pub cursor_glyph_at: *const c_void,
    pub cursor_show_at: *const c_void,
    pub cursor_move_at: *const c_void,
    pub pool_add: *const c_void,
    pub pool_remove: *const c_void,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct MemoryRange {
    pub physical_address: u64,
    pub physical_length: u64,
    pub host_address: *mut c_void,
}

#[repr(C)]
pub struct MemoryMap {
    pub ranges: *const MemoryRange,
    pub range_count: usize,
}

/// RvgMemoryRangeFile (non-Windows).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct MemoryRangeFile {
    pub fd: i32,
    pub flags: u32,
    pub offset: u64,
}

#[repr(C)]
pub struct DisplayCoord {
    pub x: u16,
    pub y: u16,
}

/// RvgGraphicsDeviceConfig.
#[repr(C)]
pub struct Config {
    pub struct_size: u32,
    pub callbacks: *const Callbacks,
    pub window: *const c_void,
    pub memory_map: *const MemoryMap,
    pub memory_files: *const MemoryRangeFile,
    pub guest_arch: u32,
    pub doorbell_pages: u32,
    pub display_count: u32,
    pub display_windows: *const *const c_void,
    pub pool_physical_address: u64,
    pub pool_physical_length: u64,
    pub pool_host_memory: u32,
    pub headless_mode_width: u16,
    pub headless_mode_height: u16,
    pub headless_modes: *const DisplayCoord,
    pub connected_displays: u32,
    /// The caller's file for the region (BAR 2): a shared mapping of its fd from its offset; NULL = the
    /// library's own memfd.
    pub region_file: *const MemoryRangeFile,
}

impl Config {
    pub fn zeroed() -> Config {
        // SAFETY: plain data; all-zero is each field's default (the header: "Zero is each field's
        // default"), `struct_size` is set below.
        let mut c: Config = unsafe { std::mem::zeroed() };
        c.struct_size = std::mem::size_of::<Config>() as u32;
        c
    }
}

impl Callbacks {
    pub fn zeroed() -> Callbacks {
        // SAFETY: as above.
        let mut c: Callbacks = unsafe { std::mem::zeroed() };
        c.struct_size = std::mem::size_of::<Callbacks>() as u32;
        c
    }
}

type StatusMessageFn = unsafe extern "C" fn(u32) -> *const c_char;
type CreateFn = unsafe extern "C" fn(*const Config, *mut *mut RvgGraphicsDevice) -> u32;
type ReleaseFn = unsafe extern "C" fn(*mut RvgGraphicsDevice);
type RegionFn = unsafe extern "C" fn(*const RvgGraphicsDevice, *mut u64) -> *mut c_void;
type MmioReadFn = unsafe extern "C" fn(*mut RvgGraphicsDevice, u64) -> u32;
type MmioWriteFn = unsafe extern "C" fn(*mut RvgGraphicsDevice, u64, u32);
type QuiesceFn = unsafe extern "C" fn(u64) -> bool;

/// The library's functions this host calls.
pub struct Rvg {
    handle: *mut c_void,
    pub path: String,
    status_message: StatusMessageFn,
    create: CreateFn,
    release: ReleaseFn,
    region: RegionFn,
    mmio_read: MmioReadFn,
    mmio_write: MmioWriteFn,
    quiesce: QuiesceFn,
}

// The library is thread-safe by its own header; the handle is a dlopen handle.
unsafe impl Send for Rvg {}
unsafe impl Sync for Rvg {}

impl Rvg {
    /// Opens `path` (a name or a path, as dlopen reads it) and resolves the functions.
    pub fn open(path: &str) -> Result<Rvg, String> {
        let c = CString::new(path).map_err(|_| "library path holds a NUL".to_string())?;
        // SAFETY: dlopen of a path the user or the install chose; the library's initialisers run.
        let handle = unsafe { libc::dlopen(c.as_ptr(), libc::RTLD_NOW | libc::RTLD_LOCAL) };
        if handle.is_null() {
            return Err(format!("{path}: {}", dl_error()));
        }
        macro_rules! sym {
            ($name:literal) => {{
                let n = CString::new($name).unwrap();
                // SAFETY: the handle is live.
                let p = unsafe { libc::dlsym(handle, n.as_ptr()) };
                if p.is_null() {
                    return Err(format!("{path}: no {}: {}", $name, dl_error()));
                }
                // SAFETY: the symbol is the C API function of the header, with the type declared above.
                unsafe { std::mem::transmute(p) }
            }};
        }
        Ok(Rvg {
            handle,
            path: path.to_string(),
            status_message: sym!("rvg_status_message"),
            create: sym!("rvg_graphics_device_create"),
            release: sym!("rvg_graphics_device_release"),
            region: sym!("rvg_graphics_device_region"),
            mmio_read: sym!("rvg_graphics_device_mmio_read"),
            mmio_write: sym!("rvg_graphics_device_mmio_write_taking"),
            quiesce: sym!("rvg_quiesce_for_exit"),
        })
    }

    pub fn status_message(&self, status: u32) -> String {
        // SAFETY: static NUL-terminated string.
        unsafe { CStr::from_ptr((self.status_message)(status)) }
            .to_string_lossy()
            .into_owned()
    }

    /// # Safety
    /// `config` and everything it points to live through the call.
    pub unsafe fn create(&self, config: &Config) -> Result<Device, (u32, String)> {
        let mut dev: *mut RvgGraphicsDevice = std::ptr::null_mut();
        let status = (self.create)(config, &mut dev);
        if status != RVG_OK || dev.is_null() {
            return Err((status, self.status_message(status)));
        }
        Ok(Device { rvg: self, raw: dev })
    }

    /// The library's last call before exit: whether the host may then `exit` (true) or must `_exit`.
    pub fn quiesce_for_exit(&self, timeout_ms: u64) -> bool {
        // SAFETY: plain call, no handle.
        unsafe { (self.quiesce)(timeout_ms) }
    }
}

impl Drop for Rvg {
    fn drop(&mut self) {
        // The library is left loaded: its threads and Vulkan device may outlive a handle (header,
        // "Deaths"); the process ends with `_exit` where the quiesce asks it.
        let _ = self.handle;
    }
}

fn dl_error() -> String {
    // SAFETY: dlerror's string is valid until the next dl call on this thread.
    let e = unsafe { libc::dlerror() };
    if e.is_null() {
        "unknown dlopen error".into()
    } else {
        unsafe { CStr::from_ptr(e) }.to_string_lossy().into_owned()
    }
}

/// A live graphics device; released on drop.
pub struct Device<'a> {
    rvg: &'a Rvg,
    raw: *mut RvgGraphicsDevice,
}

impl Device<'_> {
    pub fn reg(&self, offset: u64) -> u32 {
        // SAFETY: a live handle; BAR 0 below the MSI-X table.
        unsafe { (self.rvg.mmio_read)(self.raw, offset) }
    }

    /// A 32-bit write of BAR 0. May call raise_interrupt on this thread, inside the call.
    pub fn write(&self, offset: u64, value: u32) {
        // SAFETY: a live handle; BAR 0 below the MSI-X table.
        unsafe { (self.rvg.mmio_write)(self.raw, offset, value) }
    }

    pub fn region(&self) -> (*mut c_void, u64) {
        let mut size = 0u64;
        // SAFETY: a live handle, a writable size.
        let p = unsafe { (self.rvg.region)(self.raw, &mut size) };
        (p, size)
    }
}

impl Drop for Device<'_> {
    fn drop(&mut self) {
        // SAFETY: the handle is live and not used again.
        unsafe { (self.rvg.release)(self.raw) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::mem::{offset_of, size_of};

    /// The sizes tests/abi_check.c prints from the header on a 64-bit host (run by test-abi.sh).
    #[test]
    #[cfg(target_pointer_width = "64")]
    fn the_structs_are_the_headers_size() {
        assert_eq!(size_of::<Config>(), 112);
        assert_eq!(size_of::<Callbacks>(), 112);
        assert_eq!(size_of::<MemoryRange>(), 24);
        assert_eq!(size_of::<MemoryMap>(), 16);
        assert_eq!(size_of::<MemoryRangeFile>(), 16);
        assert_eq!(offset_of!(Config, guest_arch), 40);
        assert_eq!(offset_of!(Config, display_windows), 56);
        assert_eq!(offset_of!(Config, pool_physical_address), 64);
        assert_eq!(offset_of!(Config, pool_host_memory), 80);
        assert_eq!(offset_of!(Config, headless_modes), 88);
        assert_eq!(offset_of!(Config, connected_displays), 96);
        assert_eq!(offset_of!(Config, region_file), 104);
        assert_eq!(offset_of!(Callbacks, raise_interrupt), 24);
        assert_eq!(offset_of!(Callbacks, pool_remove), 104);
    }

    #[test]
    fn a_missing_library_says_so() {
        let e = Rvg::open("/nonexistent/libreims_vgpu.so").err().unwrap();
        assert!(e.contains("libreims_vgpu.so"), "{e}");
    }
}
