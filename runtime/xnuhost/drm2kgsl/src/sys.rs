// SPDX-License-Identifier: MIT
//! open(2) and ioctl(2) of the GPU's device nodes (/dev/kgsl-3d0, /dev/udmabuf, /dev/dma_heap/system), for the Rust
//! side (xnuhost's gpu3d, gpu3d_kgsl) and, in host builds, also for the renderer's C (glue/oneios_sys.h). On the build
//! host a test points both at its stand-in for KGSL with [`set_hooks`], as test_drm2kgsl.c did with
//! -Wl,--wrap=open,--wrap=ioctl; on Android they are the system calls, with no table between.
use std::ffi::CStr;
use std::io;
use std::os::fd::{FromRawFd, OwnedFd, RawFd};

use libc::{c_char, c_int, c_uint, c_ulong, c_void};

/// A test's open: (path, flags, mode) -> a descriptor or -1 with errno.
pub type OpenHook = extern "C" fn(path: *const c_char, flags: c_int, mode: c_uint) -> c_int;
/// A test's ioctl: (fd, request, arg) -> the result, -1 with errno.
pub type IoctlHook = extern "C" fn(fd: c_int, request: c_ulong, arg: *mut c_void) -> c_int;

#[cfg(not(target_os = "android"))]
extern "C" {
    fn oneios_sys_set_hooks(open: Option<OpenHook>, ioctl: Option<IoctlHook>);
    fn oneios_sys_open(path: *const c_char, flags: c_int, ...) -> c_int;
    fn oneios_sys_ioctl(fd: c_int, request: c_ulong, ...) -> c_int;
}

/// Points every open and ioctl of the GPU path at these (None: the system's). Host builds only.
#[cfg(not(target_os = "android"))]
pub fn set_hooks(open: Option<OpenHook>, ioctl: Option<IoctlHook>) {
    // SAFETY: stores two function pointers (or nulls) in the C side's table.
    unsafe { oneios_sys_set_hooks(open, ioctl) }
}

/// open(2) through the hooks: an owned descriptor, or the OS error.
pub fn open(path: &CStr, flags: c_int) -> io::Result<OwnedFd> {
    // SAFETY: path is NUL-terminated; no O_CREAT, so no mode argument is read.
    #[cfg(not(target_os = "android"))]
    let fd = unsafe { oneios_sys_open(path.as_ptr(), flags, 0 as c_uint) };
    // SAFETY: as above.
    #[cfg(target_os = "android")]
    let fd = unsafe { libc::open(path.as_ptr(), flags) };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }
    // SAFETY: a new descriptor that nothing else owns.
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

/// ioctl(2) through the hooks.
///
/// # Safety
/// `arg` must be what `request` expects of it (the kernel's or the hook's reads and writes through it).
pub unsafe fn ioctl(fd: RawFd, request: c_ulong, arg: *mut c_void) -> c_int {
    // SAFETY: the caller's contract.
    #[cfg(not(target_os = "android"))]
    let r = unsafe { oneios_sys_ioctl(fd, request, arg) };
    // SAFETY: the caller's contract. (bionic's request type is c_int.)
    #[cfg(target_os = "android")]
    let r = unsafe { libc::ioctl(fd, request as _, arg) };
    r
}

#[cfg(all(not(target_os = "android"), drm2kgsl))]
extern "C" {
    fn oneios_kgsl_layout(out: *mut *const u64) -> usize;
}

/// Host builds: msm_kgsl.h's sizes, offsets and constants in glue/oneios_kgsl_layout.c's order, for the test that checks
/// a mirror of them (xnuhost's stand-in for KGSL). Empty without the renderer.
#[cfg(not(target_os = "android"))]
pub fn kgsl_layout() -> &'static [u64] {
    #[cfg(drm2kgsl)]
    {
        let mut p = std::ptr::null();
        // SAFETY: the C gives a pointer to its static array and the array's length.
        let n = unsafe { oneios_kgsl_layout(&mut p) };
        // SAFETY: as above; the array is static.
        unsafe { std::slice::from_raw_parts(p, n) }
    }
    #[cfg(not(drm2kgsl))]
    {
        &[]
    }
}

#[cfg(all(not(target_os = "android"), drm2kgsl))]
extern "C" {
    fn oneios_fence_check() -> c_int;
}

/// Host builds: patch 0013's check (glue/oneios_fence_check.c): two contexts' sync-file timelines with the same fence
/// id retire each on its own, a close-on-exec descriptor is reused and another duplicated. 0, or the failed check's
/// number; 0 without the renderer.
#[cfg(not(target_os = "android"))]
pub fn fence_check() -> i32 {
    #[cfg(drm2kgsl)]
    {
        // SAFETY: the check takes nothing and owns every descriptor and thread it makes.
        unsafe { oneios_fence_check() }
    }
    #[cfg(not(drm2kgsl))]
    {
        0
    }
}

#[cfg(all(test, not(target_os = "android")))]
mod tests {
    /// Patch 0013 (Clysmic590/OneIOS-s25plus's S25+ fence fix): no "virgl_fence_set_fd: failed" collision when two
    /// contexts submit the same fence id, each retires on its own timeline, and the timeline's close-on-exec sync file
    /// is handed over without a dup.
    #[test]
    fn fence_timelines() {
        assert_eq!(super::fence_check(), 0, "glue/oneios_fence_check.c's check number");
    }
}
