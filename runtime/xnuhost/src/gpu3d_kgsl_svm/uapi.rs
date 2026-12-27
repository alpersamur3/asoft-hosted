// SPDX-License-Identifier: MIT
//! Linux 4.14/4.19 KGSL SVM (`KGSL_MEMFLAGS_USE_CPU_MAP`) UAPI, `virgl_renderer_capset_drm` MSM capset encoder,
//! `drm/msm` native-context wire constants, and the mockable [`KgslDev`] trait with its real `/dev/kgsl-3d0`
//! implementation [`RealKgsl`].
//!
//! Targets older Qualcomm Android kernels (such as SM6125 / Adreno 610 on Linux 4.14) that lack `/dev/udmabuf`,
//! `/dev/dma_heap`, and `KGSL_MEMFLAGS_VBO`, where `IOCTL_KGSL_GPUMEM_ALLOC_ID` with `KGSL_MEMFLAGS_USE_CPU_MAP`
//! followed by `mmap(iova, mmapsize, ..., MAP_SHARED | MAP_FIXED_NOREPLACE, fd, id << 12)` pins `GPU VA == CPU VA`
//! inside the kernel's SVM aperture (e.g. `[0x7_0000_0000, 0x8_0000_0000)`).
use std::ffi::c_void;
use std::mem::size_of;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

use xh_core::bytes::le;
use xh_core::ioctl::{iow, iowr};

use crate::gpu3d::Errno;

// ---- virgl_renderer_capset_drm (external/virglrenderer/src/drm_hw.h, without ENABLE_DRM_AMDGPU) ----------------------
/// `sizeof(struct virgl_renderer_capset_drm)` as built by `drm2kgsl/config.h` (no `ENABLE_DRM_AMDGPU`):
/// 24-byte header + 136-byte union (`u.amdgpu` without `alignments`/`gpu_info` is 8 + 128 = 136; `u.msm` is 88).
pub const CAPSET_SIZE: usize = 160;

pub const VIRTGPU_DRM_CONTEXT_MSM: u32 = 1;
pub const VIRTGPU_CAP_BOOL_UNSUPPORTED_BY_HOST: u32 = 0;
pub const VIRTGPU_CAP_BOOL_FALSE: u32 = !0; // ~0 in drm_hw.h
pub const VIRTGPU_CAP_BOOL_TRUE: u32 = 1;

/// Byte offsets of `struct virgl_renderer_capset_drm` (header + `u.msm`), verified against `drm_hw.h`.
pub mod cap {
    pub const WIRE_FORMAT_VERSION: usize = 0;
    pub const VERSION_MAJOR: usize = 4;
    pub const VERSION_MINOR: usize = 8;
    pub const VERSION_PATCHLEVEL: usize = 12;
    pub const CONTEXT_TYPE: usize = 16;
    pub const PAD: usize = 20;
    pub const HAS_CACHED_COHERENT: usize = 24;
    pub const PRIORITIES: usize = 28;
    pub const VA_START: usize = 32;
    pub const VA_SIZE: usize = 40;
    pub const GPU_ID: usize = 48;
    pub const GMEM_SIZE: usize = 52;
    pub const GMEM_BASE: usize = 56;
    pub const CHIP_ID: usize = 64;
    pub const MAX_FREQ: usize = 72;
    pub const HIGHEST_BANK_BIT: usize = 76;
    pub const UBWC_SWIZZLE: usize = 80;
    pub const MACROTILE_MODE: usize = 88;
    pub const HAS_RAYTRACING: usize = 96;
    pub const HAS_PREEMPTION: usize = 100;
    pub const UCHE_TRAP_BASE: usize = 104;
}

// ---- KGSL UAPI constants (external/virglrenderer/src/drm/drm2kgsl/msm_kgsl.h) ----------------------------------------
pub const KGSL_DEVICE_NODE: &str = "/dev/kgsl-3d0";

pub const KGSL_CACHEMODE_WRITECOMBINE: u32 = 0 << 26;
pub const KGSL_CACHEMODE_WRITEBACK: u32 = 3 << 26;
pub const KGSL_MEMFLAGS_GPUREADONLY: u32 = 1 << 24;
pub const KGSL_MEMFLAGS_USE_CPU_MAP: u32 = 1 << 28;
pub const KGSL_MEMFLAGS_IOCOHERENT: u64 = 1u64 << 31;

pub const KGSL_GPUMEM_CACHE_TO_GPU: u32 = 1 << 0;
pub const KGSL_GPUMEM_CACHE_FROM_GPU: u32 = 1 << 1;
pub const KGSL_GPUMEM_CACHE_RANGE: u32 = 1 << 31;

pub const KGSL_CMDLIST_IB: u32 = 1 << 0;
pub const KGSL_CMDBATCH_SUBMIT_IB_LIST: u64 = 0x004;

pub const KGSL_CONTEXT_SAVE_GMEM: u32 = 0x01;
pub const KGSL_CONTEXT_NO_GMEM_ALLOC: u32 = 0x02;
pub const KGSL_CONTEXT_PREAMBLE: u32 = 0x10;
pub const KGSL_CONTEXT_USER_GENERATED_TS: u32 = 0x80;

pub const KGSL_CTX_STAT_NO_ERROR: u32 = 0;
pub const KGSL_CTX_STAT_GUILTY_CONTEXT_RESET_EXT: u32 = 1;
pub const KGSL_CTX_STAT_INNOCENT_CONTEXT_RESET_EXT: u32 = 2;
pub const KGSL_CTX_STAT_UNKNOWN_CONTEXT_RESET_EXT: u32 = 3;

const KGSL_IOC_TYPE: u8 = 0x09;

const KGSL_PROP_DEVICE_INFO: u32 = 0x01;
const KGSL_PROP_GPU_RESET_STAT: u32 = 0x09;
const KGSL_PROP_UCHE_GMEM_VADDR: u32 = 0x13;
const KGSL_PROP_HIGHEST_BANK_BIT: u32 = 0x17;
const KGSL_PROP_UCHE_TRAP_BASE: u32 = 0x2f;

/// Hardcoded UCHE trap base fallback when `KGSL_PROP_UCHE_TRAP_BASE` is absent (matches `drm2kgsl_renderer.c`).
const FALLBACK_UCHE_TRAP_BASE: u64 = 0x0001_ffff_ffff_f000;
/// Minimum usable SVM VA aperture required to serve contexts (256 MiB).
const MIN_SVM_VA_SIZE: u64 = 256 << 20;
/// Linux `MAP_FIXED_NOREPLACE` (Linux 4.17+; ignored on 4.14 without backport, handled by checking the returned VA).
const MAP_FIXED_NOREPLACE: libc::c_int = 0x10_0000;

// ---- KGSL UAPI structs & ioctl numbers -------------------------------------------------------------------------------
#[repr(C)]
#[derive(Default)]
struct KgslDeviceGetproperty {
    kind: u32,
    value: *mut c_void,
    sizebytes: usize,
}

#[repr(C)]
#[derive(Default)]
struct KgslDevinfo {
    device_id: u32,
    chip_id: u32,
    mmu_enabled: u32,
    gmem_gpubaseaddr: libc::c_ulong,
    gpu_id: u32,
    gmem_sizebytes: usize,
}

#[repr(C)]
#[derive(Default)]
struct KgslGpumemAllocId {
    id: u32,
    flags: u32,
    size: usize,
    mmapsize: usize,
    gpuaddr: libc::c_ulong,
    pad: [libc::c_ulong; 2],
}

#[repr(C)]
#[derive(Default)]
struct KgslGpumemFreeId {
    id: u32,
    pad: u32,
}

#[repr(C)]
#[derive(Default)]
struct KgslGpumemGetInfo {
    gpuaddr: libc::c_ulong,
    id: u32,
    flags: u32,
    size: usize,
    mmapsize: usize,
    useraddr: libc::c_ulong,
    pad: [libc::c_ulong; 4],
}

#[repr(C)]
#[derive(Default)]
struct KgslGpuobjInfo {
    gpuaddr: u64,
    flags: u64,
    size: u64,
    va_len: u64,
    va_addr: u64,
    id: u32,
}

#[repr(C)]
#[derive(Default)]
struct KgslGpumemSyncCache {
    gpuaddr: libc::c_ulong,
    id: u32,
    op: u32,
    offset: usize,
    length: usize,
}

#[repr(C)]
#[derive(Default)]
struct KgslDrawctxtCreate {
    flags: u32,
    drawctxt_id: u32,
}

#[repr(C)]
#[derive(Default)]
struct KgslDrawctxtDestroy {
    drawctxt_id: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct KgslCommandObject {
    offset: u64,
    gpuaddr: u64,
    size: u64,
    flags: u32,
    id: u32,
}

#[repr(C)]
#[derive(Default)]
struct KgslGpuCommand {
    flags: u64,
    cmdlist: u64,
    cmdsize: u32,
    numcmds: u32,
    objlist: u64,
    objsize: u32,
    numobjs: u32,
    synclist: u64,
    syncsize: u32,
    numsyncs: u32,
    context_id: u32,
    timestamp: u32,
}

#[repr(C)]
#[derive(Default)]
struct KgslDeviceWaittimestampCtxtid {
    context_id: u32,
    timestamp: u32,
    timeout: u32,
}

const IOCTL_KGSL_DEVICE_GETPROPERTY: u32 = iowr(KGSL_IOC_TYPE, 0x02, size_of::<KgslDeviceGetproperty>());
const IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID: u32 =
    iow(KGSL_IOC_TYPE, 0x07, size_of::<KgslDeviceWaittimestampCtxtid>());
const IOCTL_KGSL_DRAWCTXT_CREATE: u32 = iowr(KGSL_IOC_TYPE, 0x13, size_of::<KgslDrawctxtCreate>());
const IOCTL_KGSL_DRAWCTXT_DESTROY: u32 = iow(KGSL_IOC_TYPE, 0x14, size_of::<KgslDrawctxtDestroy>());
const IOCTL_KGSL_GPUMEM_ALLOC_ID: u32 = iowr(KGSL_IOC_TYPE, 0x34, size_of::<KgslGpumemAllocId>());
const IOCTL_KGSL_GPUMEM_FREE_ID: u32 = iowr(KGSL_IOC_TYPE, 0x35, size_of::<KgslGpumemFreeId>());
const IOCTL_KGSL_GPUMEM_GET_INFO: u32 = iowr(KGSL_IOC_TYPE, 0x36, size_of::<KgslGpumemGetInfo>());
const IOCTL_KGSL_GPUMEM_SYNC_CACHE: u32 = iow(KGSL_IOC_TYPE, 0x37, size_of::<KgslGpumemSyncCache>());
const IOCTL_KGSL_GPUOBJ_INFO: u32 = iowr(KGSL_IOC_TYPE, 0x47, size_of::<KgslGpuobjInfo>());
const IOCTL_KGSL_GPU_COMMAND: u32 = iowr(KGSL_IOC_TYPE, 0x4a, size_of::<KgslGpuCommand>());

// ---- MSM CCMD & DRM/MSM wire protocol constants (msm_proto.h, msm_drm.h) ---------------------------------------------
pub const MSM_CCMD_NOP: u32 = 1;
pub const MSM_CCMD_IOCTL_SIMPLE: u32 = 2;
pub const MSM_CCMD_GEM_NEW: u32 = 3;
pub const MSM_CCMD_GEM_SET_IOVA: u32 = 4;
pub const MSM_CCMD_GEM_CPU_PREP: u32 = 5;
pub const MSM_CCMD_GEM_SET_NAME: u32 = 6;
pub const MSM_CCMD_GEM_SUBMIT: u32 = 7;
pub const MSM_CCMD_GEM_UPLOAD: u32 = 8;
pub const MSM_CCMD_SUBMITQUEUE_QUERY: u32 = 9;
pub const MSM_CCMD_WAIT_FENCE: u32 = 10;
pub const MSM_CCMD_SET_DEBUGINFO: u32 = 11;

pub const DRM_COMMAND_BASE: u32 = 0x40;
pub const DRM_MSM_GET_PARAM: u32 = 0x00;
pub const DRM_MSM_SET_PARAM: u32 = 0x01;
pub const DRM_MSM_SUBMITQUEUE_NEW: u32 = 0x0a;
pub const DRM_MSM_SUBMITQUEUE_CLOSE: u32 = 0x0b;
pub const DRM_MSM_SUBMITQUEUE_QUERY: u32 = 0x0c;

pub const MSM_PARAM_GPU_ID: u32 = 0x01;
pub const MSM_PARAM_GMEM_SIZE: u32 = 0x02;
pub const MSM_PARAM_CHIP_ID: u32 = 0x03;
pub const MSM_PARAM_MAX_FREQ: u32 = 0x04;
pub const MSM_PARAM_TIMESTAMP: u32 = 0x05;
pub const MSM_PARAM_GMEM_BASE: u32 = 0x06;
pub const MSM_PARAM_PRIORITIES: u32 = 0x07;
pub const MSM_PARAM_PP_PGTABLE: u32 = 0x08;
pub const MSM_PARAM_FAULTS: u32 = 0x09;
pub const MSM_PARAM_SUSPENDS: u32 = 0x0a;
pub const MSM_PARAM_SYSPROF: u32 = 0x0b;
pub const MSM_PARAM_COMM: u32 = 0x0c;
pub const MSM_PARAM_CMDLINE: u32 = 0x0d;
pub const MSM_PARAM_VA_START: u32 = 0x0e;
pub const MSM_PARAM_VA_SIZE: u32 = 0x0f;
pub const MSM_PARAM_HIGHEST_BANK_BIT: u32 = 0x10;
pub const MSM_PARAM_RAYTRACING: u32 = 0x11;
pub const MSM_PARAM_UBWC_SWIZZLE: u32 = 0x12;
pub const MSM_PARAM_MACROTILE_MODE: u32 = 0x13;
pub const MSM_PARAM_UCHE_TRAP_BASE: u32 = 0x14;

pub const MSM_BO_SCANOUT: u32 = 0x0000_0001;
pub const MSM_BO_GPU_READONLY: u32 = 0x0000_0002;
pub const MSM_BO_CACHED: u32 = 0x0001_0000;
pub const MSM_BO_WC: u32 = 0x0002_0000;
pub const MSM_BO_UNCACHED: u32 = 0x0004_0000;
pub const MSM_BO_CACHED_COHERENT: u32 = 0x0008_0000;
pub const MSM_BO_GUEST_ALLOC: u32 = 0x8000_0000;

pub const MSM_SUBMIT_CMD_BUF: u32 = 1;
pub const MSM_SUBMIT_CMD_IB_TARGET_BUF: u32 = 2;
pub const MSM_SUBMIT_CMD_CTX_RESTORE_BUF: u32 = 3;

pub const MSM_SUBMIT_BO_READ: u32 = 0x0001;
pub const MSM_SUBMIT_BO_WRITE: u32 = 0x0002;

pub const MSM_SUBMITQUEUE_PARAM_FAULTS: u32 = 0;

// ---- struct msm_shmem layout (drm_hw.h vdrm_shmem + msm_proto.h msm_shmem) -------------------------------------------
pub const SHMEM_SEQNO: usize = 0;
pub const SHMEM_RSP_MEM_OFFSET: usize = 4;
pub const SHMEM_ASYNC_ERROR: usize = 8;
pub const SHMEM_GLOBAL_FAULTS: usize = 12;
pub const SHMEM_HDR_SIZE: usize = 16;

// ---- Public data types & device trait --------------------------------------------------------------------------------
/// Hardware properties and SVM VA aperture discovered from `/dev/kgsl-3d0` at startup.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ProbeInfo {
    pub chip_id: u64,
    pub raw_chip_id: u64,
    pub gpu_id: u32,
    pub gmem_size: u32,
    pub gmem_base: u64,
    pub highest_bank_bit: u32,
    pub uche_trap_base: u64,
    pub va_start: u64,
    pub va_size: u64,
    pub use_writeback: bool,
    pub use_iocoherent: bool,
}

impl ProbeInfo {
    /// Serializes this device's MSM capset into `struct virgl_renderer_capset_drm` wire bytes.
    pub fn encode_capset(&self, priorities: u32) -> [u8; CAPSET_SIZE] {
        let mut out = [0u8; CAPSET_SIZE];
        le::put_u32(&mut out, cap::WIRE_FORMAT_VERSION, 2);
        le::put_u32(&mut out, cap::VERSION_MAJOR, 1);
        le::put_u32(&mut out, cap::VERSION_MINOR, 12);
        le::put_u32(&mut out, cap::VERSION_PATCHLEVEL, 0);
        le::put_u32(&mut out, cap::CONTEXT_TYPE, VIRTGPU_DRM_CONTEXT_MSM);
        le::put_u32(&mut out, cap::PAD, 0);

        le::put_u32(&mut out, cap::HAS_CACHED_COHERENT, 1);
        le::put_u32(&mut out, cap::PRIORITIES, priorities);
        le::put_u64(&mut out, cap::VA_START, self.va_start);
        le::put_u64(&mut out, cap::VA_SIZE, self.va_size);
        le::put_u32(&mut out, cap::GPU_ID, self.gpu_id);
        le::put_u32(&mut out, cap::GMEM_SIZE, self.gmem_size);
        le::put_u64(&mut out, cap::GMEM_BASE, self.gmem_base);
        le::put_u64(&mut out, cap::CHIP_ID, self.chip_id);
        le::put_u32(&mut out, cap::MAX_FREQ, 0);
        le::put_u32(&mut out, cap::HIGHEST_BANK_BIT, self.highest_bank_bit);
        le::put_u64(&mut out, cap::UBWC_SWIZZLE, 0);
        le::put_u64(&mut out, cap::MACROTILE_MODE, 0);
        le::put_u32(&mut out, cap::HAS_RAYTRACING, VIRTGPU_CAP_BOOL_FALSE);
        le::put_u32(&mut out, cap::HAS_PREEMPTION, VIRTGPU_CAP_BOOL_FALSE);
        le::put_u64(&mut out, cap::UCHE_TRAP_BASE, self.uche_trap_base);
        out
    }
}

/// Result of `IOCTL_KGSL_GPUMEM_ALLOC_ID`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AllocResult {
    pub id: u32,
    pub mmapsize: u64,
}

/// One indirect buffer command entry for `IOCTL_KGSL_GPU_COMMAND`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CmdIb {
    pub id: u32,
    pub gpuaddr: u64,
    pub size: u64,
    pub offset: u64,
    pub flags: u32,
}

/// Mockable KGSL SVM device interface: [`RealKgsl`] on the phone, fakes in host unit tests.
pub trait KgslDev: Send + Sync {
    fn probe(&self) -> Result<ProbeInfo, String>;
    fn alloc_svm(&self, size: u64, flags: u32) -> Result<AllocResult, Errno>;
    fn mmap_svm(&self, id: u32, iova: u64, mmapsize: u64) -> Result<*mut u8, Errno>;
    fn munmap_svm(&self, ptr: *mut u8, mmapsize: u64);
    fn gpuobj_gpuaddr(&self, id: u32) -> Result<u64, Errno>;
    fn free_id(&self, id: u32);
    fn sync_cache(&self, id: u32, offset: u64, length: u64, op: u32) -> Result<(), Errno>;
    fn drawctxt_create(&self, flags: u32) -> Result<u32, Errno>;
    fn drawctxt_destroy(&self, drawctxt_id: u32);
    fn gpu_command(&self, drawctxt_id: u32, timestamp: u32, cmds: &[CmdIb]) -> Result<(), Errno>;
    fn wait_timestamp(&self, drawctxt_id: u32, timestamp: u32, timeout_ms: u32) -> Result<(), Errno>;
    fn reset_stat(&self, drawctxt_id: u32) -> Result<u32, Errno>;
    /// The host's `MemAvailable` in bytes (`/proc/meminfo`), or `None` when it cannot be read. Every SVM buffer is
    /// host memory beside the guest's RAM, so the renderer checks it before allocating (fakes return a fixed figure).
    fn host_available(&self) -> Option<u64> {
        let text = std::fs::read_to_string("/proc/meminfo").ok()?;
        crate::hostmem::parse_meminfo(&text).into_iter().find(|(k, _)| k == "MemAvailable").map(|(_, v)| v)
    }
}

// ---- RealKgsl (/dev/kgsl-3d0) ----------------------------------------------------------------------------------------
/// Live `/dev/kgsl-3d0` device driver implementing [`KgslDev`].
#[derive(Debug)]
pub struct RealKgsl {
    fd: OwnedFd,
}

impl RealKgsl {
    /// Opens `/dev/kgsl-3d0` read-write, close-on-exec.
    pub fn open() -> Result<Self, String> {
        // SAFETY: NUL-terminated static device path; no O_CREAT so no mode argument.
        let fd = unsafe { libc::open(c"/dev/kgsl-3d0".as_ptr(), libc::O_RDWR | libc::O_CLOEXEC) };
        if fd < 0 {
            let err = std::io::Error::last_os_error();
            return Err(format!("{KGSL_DEVICE_NODE}: {}", xh_core::sys::error_text(&err)));
        }
        // SAFETY: `fd` is a newly opened descriptor owned exclusively by this struct.
        Ok(Self { fd: unsafe { OwnedFd::from_raw_fd(fd) } })
    }

    /// Calls `ioctl` retrying on `EINTR`.
    fn ioctl<T>(&self, request: u32, arg: &mut T) -> Result<(), Errno> {
        loop {
            // SAFETY: caller passes a struct matching `request`'s UAPI layout.
            match unsafe { xh_core::ioctl::ioctl(self.fd.as_raw_fd(), request, arg as *mut T) } {
                Ok(_) => return Ok(()),
                Err(e) => {
                    let code = e.raw_os_error().unwrap_or(libc::EIO);
                    if code != libc::EINTR {
                        return Err(Errno(code));
                    }
                }
            }
        }
    }

    fn getprop<T>(&self, kind: u32, out: &mut T) -> Result<(), Errno> {
        let mut req = KgslDeviceGetproperty { kind, value: (out as *mut T).cast(), sizebytes: size_of::<T>() };
        self.ioctl(IOCTL_KGSL_DEVICE_GETPROPERTY, &mut req)
    }

    /// Probes the low SVM aperture bound (and optional cache sync) using a hint of `0x1000` (clamps up to `svm_lo`).
    /// Returns `(svm_lo, effective_flags)` where `effective_flags` reflects the kernel-accepted allocation flags.
    fn probe_svm_low(&self, flags: u32, test_sync: bool) -> Result<(u64, u64), Errno> {
        let mut req = KgslGpumemAllocId { flags, size: 4096, ..KgslGpumemAllocId::default() };
        self.ioctl(IOCTL_KGSL_GPUMEM_ALLOC_ID, &mut req)?;
        let alloc_flags = u64::from(req.flags);
        let alloc = AllocResult { id: req.id, mmapsize: req.mmapsize as u64 };
        let len = usize::try_from(alloc.mmapsize).map_err(|_| {
            self.free_id(alloc.id);
            Errno(libc::EINVAL)
        })?;
        let off = ((alloc.id as u64) << 12) as libc::off_t;
        // SAFETY: mapping our freshly allocated KGSL object with a non-FIXED low hint so the kernel clamps up.
        let map = unsafe {
            libc::mmap(
                0x1000usize as *mut c_void,
                len,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED,
                self.fd.as_raw_fd(),
                off,
            )
        };
        if map == libc::MAP_FAILED {
            let err = Errno::last();
            self.free_id(alloc.id);
            return Err(err);
        }
        let svm_lo = map as u64;
        let (gpuaddr, obj_flags) = self.gpuobj_info(alloc.id);
        let sync_res = if test_sync && gpuaddr == Ok(svm_lo) {
            self.sync_cache(alloc.id, 0, 4096, KGSL_GPUMEM_CACHE_TO_GPU)
        } else {
            Ok(())
        };
        self.munmap_svm(map.cast::<u8>(), alloc.mmapsize);
        self.free_id(alloc.id);
        match gpuaddr {
            Ok(addr) if addr == svm_lo => {}
            Ok(_) => return Err(Errno(libc::ENOTSUP)),
            Err(e) => return Err(e),
        }
        sync_res?;
        let effective_flags = match obj_flags {
            Some(f) => alloc_flags & f,
            None => alloc_flags,
        };
        Ok((svm_lo, effective_flags))
    }

    fn gpuobj_info(&self, id: u32) -> (Result<u64, Errno>, Option<u64>) {
        let mut info = KgslGpuobjInfo { id, ..KgslGpuobjInfo::default() };
        match self.ioctl(IOCTL_KGSL_GPUOBJ_INFO, &mut info) {
            Ok(()) => (Ok(info.gpuaddr), Some(info.flags)),
            Err(Errno(libc::ENOTTY)) => {
                let mut legacy = KgslGpumemGetInfo { id, ..KgslGpumemGetInfo::default() };
                match self.ioctl(IOCTL_KGSL_GPUMEM_GET_INFO, &mut legacy) {
                    Ok(()) => (Ok(legacy.gpuaddr), Some(u64::from(legacy.flags))),
                    Err(e) => (Err(e), None),
                }
            }
            Err(e) => (Err(e), None),
        }
    }

    /// Probes the high SVM aperture bound using a hint of `0x7f_0000_0000` (clamps down to `svm_hi - mmapsize`).
    fn probe_svm_high(&self, flags: u32) -> Result<u64, Errno> {
        let alloc = self.alloc_svm(4096, flags)?;
        let len = usize::try_from(alloc.mmapsize).map_err(|_| {
            self.free_id(alloc.id);
            Errno(libc::EINVAL)
        })?;
        let off = ((alloc.id as u64) << 12) as libc::off_t;
        // SAFETY: mapping our freshly allocated KGSL object with a non-FIXED high hint so the kernel clamps down.
        let map = unsafe {
            libc::mmap(
                0x7f_0000_0000usize as *mut c_void,
                len,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED,
                self.fd.as_raw_fd(),
                off,
            )
        };
        if map == libc::MAP_FAILED {
            let err = Errno::last();
            self.free_id(alloc.id);
            return Err(err);
        }
        let base = map as u64;
        let gpuaddr = self.gpuobj_gpuaddr(alloc.id);
        self.munmap_svm(map.cast::<u8>(), alloc.mmapsize);
        self.free_id(alloc.id);
        match gpuaddr {
            Ok(addr) if addr == base => {}
            Ok(_) => return Err(Errno(libc::ENOTSUP)),
            Err(e) => return Err(e),
        }
        base.checked_add(alloc.mmapsize).ok_or(Errno(libc::EOVERFLOW))
    }

    /// True when a 4 KiB KGSL object can be pinned at exactly `addr` (GPU VA == CPU VA); the object is given back.
    fn svm_addr_pins(&self, addr: u64, flags: u32) -> bool {
        let Ok(alloc) = self.alloc_svm(4096, flags) else { return false };
        let pinned = match self.mmap_svm(alloc.id, addr, alloc.mmapsize) {
            Ok(ptr) => {
                self.munmap_svm(ptr, alloc.mmapsize);
                true
            }
            Err(_) => false,
        };
        self.free_id(alloc.id);
        pinned
    }

    /// The low edge of the SVM range for kernels that do not clamp a low `mmap` hint up (Galaxy S23, SM8550, kernel
    /// 5.15.197: the `0x1000` hint comes back as the top page of the range). Walks down from `hi` in doubling steps
    /// while a fixed-address object still pins, then bisects the last gap. `None` when not even `hi - 4 KiB` pins.
    fn find_svm_low_from_top(&self, hi: u64, flags: u32) -> Option<u64> {
        const PAGE: u64 = 4096;
        let mut good = hi.checked_sub(PAGE)?;
        if !self.svm_addr_pins(good, flags) {
            return None;
        }
        let mut step = PAGE;
        let mut bad = loop {
            step = step.saturating_mul(2);
            if step >= hi {
                break 0;
            }
            let addr = hi - step;
            if self.svm_addr_pins(addr, flags) {
                good = addr;
            } else {
                break addr;
            }
        };
        while good - bad > PAGE {
            let mid = bad + (((good - bad) / 2) & !(PAGE - 1));
            if mid <= bad || mid >= good {
                break;
            }
            if self.svm_addr_pins(mid, flags) {
                good = mid;
            } else {
                bad = mid;
            }
        }
        Some(good)
    }
}

impl KgslDev for RealKgsl {
    fn probe(&self) -> Result<ProbeInfo, String> {
        let mut devinfo = KgslDevinfo::default();
        self.getprop(KGSL_PROP_DEVICE_INFO, &mut devinfo).map_err(|e| format!("KGSL_PROP_DEVICE_INFO failed: {e}"))?;

        let raw_chip_id = devinfo.chip_id as u64;
        let chip_id = raw_chip_id & !0xff;
        let mut gpu_id = devinfo.gpu_id;
        if gpu_id == 0 {
            gpu_id = ((devinfo.chip_id >> 24) & 0xff) * 100
                + ((devinfo.chip_id >> 16) & 0xff) * 10
                + ((devinfo.chip_id >> 8) & 0xff);
        }
        let gmem_size = devinfo.gmem_sizebytes as u32;

        let mut gmem_base: u64 = 0;
        let _ = self.getprop(KGSL_PROP_UCHE_GMEM_VADDR, &mut gmem_base);

        let mut highest_bank_bit: u32 = 0;
        let _ = self.getprop(KGSL_PROP_HIGHEST_BANK_BIT, &mut highest_bank_bit);

        let mut uche_trap_base: u64 = 0;
        if self.getprop(KGSL_PROP_UCHE_TRAP_BASE, &mut uche_trap_base).is_err() {
            uche_trap_base = FALLBACK_UCHE_TRAP_BASE;
        }

        let ioc_flag = KGSL_MEMFLAGS_IOCOHERENT as u32;
        let (use_writeback, use_iocoherent, svm_lo) =
            match self.probe_svm_low(KGSL_MEMFLAGS_USE_CPU_MAP | KGSL_CACHEMODE_WRITEBACK | ioc_flag, false) {
                Ok((lo, eff_flags)) if (eff_flags & KGSL_MEMFLAGS_IOCOHERENT) != 0 => (true, true, lo),
                _ => match self.probe_svm_low(KGSL_MEMFLAGS_USE_CPU_MAP | KGSL_CACHEMODE_WRITEBACK, true) {
                    Ok((lo, _)) => (true, false, lo),
                    Err(_) => {
                        let (lo, _) = self
                            .probe_svm_low(KGSL_MEMFLAGS_USE_CPU_MAP | KGSL_CACHEMODE_WRITECOMBINE, false)
                            .map_err(|e| format!("KGSL SVM low-bound probe failed: {e}"))?;
                        (false, false, lo)
                    }
                },
            };

        let cache_flag = if use_writeback { KGSL_CACHEMODE_WRITEBACK } else { KGSL_CACHEMODE_WRITECOMBINE }
            | if use_iocoherent { ioc_flag } else { 0 };
        let svm_hi = self
            .probe_svm_high(KGSL_MEMFLAGS_USE_CPU_MAP | cache_flag)
            .map_err(|e| format!("KGSL SVM high-bound probe failed: {e}"))?;
        // A kernel that does not clamp the low hint up returns the top of the range from `probe_svm_low`, and the
        // window collapses to one page: find the real low edge from the top instead.
        let svm_lo = if svm_hi.saturating_sub(svm_lo) < MIN_SVM_VA_SIZE {
            self.find_svm_low_from_top(svm_hi, KGSL_MEMFLAGS_USE_CPU_MAP | cache_flag).unwrap_or(svm_lo)
        } else {
            svm_lo
        };

        if svm_hi <= svm_lo {
            return Err(format!("invalid KGSL SVM window: lo=0x{svm_lo:x} hi=0x{svm_hi:x}"));
        }
        let va_size = svm_hi - svm_lo;
        if va_size < MIN_SVM_VA_SIZE {
            return Err(format!(
                "KGSL SVM window too small: [0x{svm_lo:x}, 0x{svm_hi:x}) ({} MiB < 256 MiB)",
                va_size >> 20
            ));
        }

        Ok(ProbeInfo {
            chip_id,
            raw_chip_id,
            gpu_id,
            gmem_size,
            gmem_base,
            highest_bank_bit,
            uche_trap_base,
            va_start: svm_lo,
            va_size,
            use_writeback,
            use_iocoherent,
        })
    }

    fn alloc_svm(&self, size: u64, flags: u32) -> Result<AllocResult, Errno> {
        let sz = usize::try_from(size).map_err(|_| Errno(libc::ENOMEM))?;
        let mut req = KgslGpumemAllocId { flags, size: sz, ..KgslGpumemAllocId::default() };
        self.ioctl(IOCTL_KGSL_GPUMEM_ALLOC_ID, &mut req)?;
        Ok(AllocResult { id: req.id, mmapsize: req.mmapsize as u64 })
    }

    fn mmap_svm(&self, id: u32, iova: u64, mmapsize: u64) -> Result<*mut u8, Errno> {
        if mmapsize == 0 {
            return Err(Errno(libc::EINVAL));
        }
        let addr = usize::try_from(iova).map_err(|_| Errno(libc::EINVAL))?;
        let len = usize::try_from(mmapsize).map_err(|_| Errno(libc::EINVAL))?;
        let off = ((id as u64) << 12) as libc::off_t;
        // SAFETY: mapping our KGSL object at exact address `iova` without clobbering existing mappings.
        let map = unsafe {
            libc::mmap(
                addr as *mut c_void,
                len,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED | MAP_FIXED_NOREPLACE,
                self.fd.as_raw_fd(),
                off,
            )
        };
        if map == libc::MAP_FAILED {
            return Err(Errno::last());
        }
        if map as u64 != iova {
            // Older kernels (4.14 without MAP_FIXED_NOREPLACE) treat the address as a hint and may relocate it.
            // SAFETY: `map` was returned by `mmap` above with length `len`.
            unsafe { libc::munmap(map, len) };
            return Err(Errno(libc::EEXIST));
        }
        match self.gpuobj_gpuaddr(id) {
            Ok(gpuaddr) if gpuaddr == iova => Ok(map.cast::<u8>()),
            _ => {
                // SAFETY: `map` was returned by `mmap` above with length `len`.
                unsafe { libc::munmap(map, len) };
                Err(Errno(libc::EINVAL))
            }
        }
    }

    fn munmap_svm(&self, ptr: *mut u8, mmapsize: u64) {
        if ptr.is_null() || mmapsize == 0 {
            return;
        }
        if let Ok(len) = usize::try_from(mmapsize) {
            // SAFETY: caller hands back the mapping returned by `mmap_svm` with its exact `mmapsize`.
            unsafe { libc::munmap(ptr.cast(), len) };
        }
    }

    fn gpuobj_gpuaddr(&self, id: u32) -> Result<u64, Errno> {
        let mut info = KgslGpuobjInfo { id, ..KgslGpuobjInfo::default() };
        match self.ioctl(IOCTL_KGSL_GPUOBJ_INFO, &mut info) {
            Ok(()) => Ok(info.gpuaddr),
            Err(Errno(libc::ENOTTY)) => {
                let mut legacy = KgslGpumemGetInfo { id, ..KgslGpumemGetInfo::default() };
                self.ioctl(IOCTL_KGSL_GPUMEM_GET_INFO, &mut legacy)?;
                Ok(legacy.gpuaddr)
            }
            Err(e) => Err(e),
        }
    }

    fn free_id(&self, id: u32) {
        let mut req = KgslGpumemFreeId { id, pad: 0 };
        let _ = self.ioctl(IOCTL_KGSL_GPUMEM_FREE_ID, &mut req);
    }

    fn sync_cache(&self, id: u32, offset: u64, length: u64, op: u32) -> Result<(), Errno> {
        let off = usize::try_from(offset).map_err(|_| Errno(libc::EINVAL))?;
        let len = usize::try_from(length).map_err(|_| Errno(libc::EINVAL))?;
        let mut req = KgslGpumemSyncCache { gpuaddr: 0, id, op, offset: off, length: len };
        self.ioctl(IOCTL_KGSL_GPUMEM_SYNC_CACHE, &mut req)
    }

    fn drawctxt_create(&self, flags: u32) -> Result<u32, Errno> {
        let mut req = KgslDrawctxtCreate { flags, drawctxt_id: 0 };
        self.ioctl(IOCTL_KGSL_DRAWCTXT_CREATE, &mut req)?;
        Ok(req.drawctxt_id)
    }

    fn drawctxt_destroy(&self, drawctxt_id: u32) {
        let mut req = KgslDrawctxtDestroy { drawctxt_id };
        let _ = self.ioctl(IOCTL_KGSL_DRAWCTXT_DESTROY, &mut req);
    }

    fn gpu_command(&self, drawctxt_id: u32, timestamp: u32, cmds: &[CmdIb]) -> Result<(), Errno> {
        let mut stack = [KgslCommandObject::default(); 16];
        let heap: Vec<KgslCommandObject>;
        let list: &[KgslCommandObject] = if cmds.len() <= stack.len() {
            for (dst, src) in stack.iter_mut().zip(cmds.iter()) {
                *dst = KgslCommandObject {
                    offset: src.offset,
                    gpuaddr: src.gpuaddr,
                    size: src.size,
                    flags: src.flags,
                    id: src.id,
                };
            }
            &stack[..cmds.len()]
        } else {
            heap = cmds
                .iter()
                .map(|src| KgslCommandObject {
                    offset: src.offset,
                    gpuaddr: src.gpuaddr,
                    size: src.size,
                    flags: src.flags,
                    id: src.id,
                })
                .collect();
            &heap
        };

        let mut req = KgslGpuCommand {
            flags: KGSL_CMDBATCH_SUBMIT_IB_LIST,
            cmdlist: if list.is_empty() { 0 } else { list.as_ptr() as u64 },
            cmdsize: size_of::<KgslCommandObject>() as u32,
            numcmds: list.len() as u32,
            objlist: 0,
            objsize: 0,
            numobjs: 0,
            synclist: 0,
            syncsize: 0,
            numsyncs: 0,
            context_id: drawctxt_id,
            timestamp,
        };
        self.ioctl(IOCTL_KGSL_GPU_COMMAND, &mut req)
    }

    fn wait_timestamp(&self, drawctxt_id: u32, timestamp: u32, timeout_ms: u32) -> Result<(), Errno> {
        let mut req = KgslDeviceWaittimestampCtxtid { context_id: drawctxt_id, timestamp, timeout: timeout_ms };
        self.ioctl(IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &mut req)
    }

    fn reset_stat(&self, drawctxt_id: u32) -> Result<u32, Errno> {
        let mut status = drawctxt_id;
        self.getprop(KGSL_PROP_GPU_RESET_STAT, &mut status)?;
        Ok(status)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn kgsl_struct_sizes_and_ioctls() {
        assert_eq!(size_of::<KgslDeviceGetproperty>(), 24);
        assert_eq!(IOCTL_KGSL_DEVICE_GETPROPERTY, 0xc018_0902);
        assert_eq!(size_of::<KgslDevinfo>(), 40);
        assert_eq!(size_of::<KgslGpumemAllocId>(), 48);
        assert_eq!(IOCTL_KGSL_GPUMEM_ALLOC_ID, 0xc030_0934);
        assert_eq!(size_of::<KgslGpumemFreeId>(), 8);
        assert_eq!(IOCTL_KGSL_GPUMEM_FREE_ID, 0xc008_0935);
        assert_eq!(size_of::<KgslGpumemGetInfo>(), 72);
        assert_eq!(IOCTL_KGSL_GPUMEM_GET_INFO, 0xc048_0936);
        assert_eq!(size_of::<KgslGpumemSyncCache>(), 32);
        assert_eq!(IOCTL_KGSL_GPUMEM_SYNC_CACHE, 0x4020_0937);
        assert_eq!(size_of::<KgslGpuobjInfo>(), 48);
        assert_eq!(IOCTL_KGSL_GPUOBJ_INFO, 0xc030_0947);
        assert_eq!(size_of::<KgslDrawctxtCreate>(), 8);
        assert_eq!(IOCTL_KGSL_DRAWCTXT_CREATE, 0xc008_0913);
        assert_eq!(size_of::<KgslDrawctxtDestroy>(), 4);
        assert_eq!(IOCTL_KGSL_DRAWCTXT_DESTROY, 0x4004_0914);
        assert_eq!(size_of::<KgslCommandObject>(), 32);
        assert_eq!(size_of::<KgslGpuCommand>(), 64);
        assert_eq!(IOCTL_KGSL_GPU_COMMAND, 0xc040_094a);
        assert_eq!(size_of::<KgslDeviceWaittimestampCtxtid>(), 12);
        assert_eq!(IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, 0x400c_0907);
    }

    #[test]
    fn capset_layout_and_encode() {
        assert_eq!(CAPSET_SIZE, 160);
        assert_eq!(VIRTGPU_CAP_BOOL_FALSE, 0xffff_ffff);
        assert_eq!(SHMEM_HDR_SIZE, 16);

        assert_eq!(KGSL_MEMFLAGS_IOCOHERENT, 1u64 << 31);

        let info = ProbeInfo {
            chip_id: 0x0601_0000,
            raw_chip_id: 0x0601_0001,
            gpu_id: 610,
            gmem_size: 256 << 10,
            gmem_base: 0x0010_0000,
            highest_bank_bit: 14,
            uche_trap_base: 0x0001_ffff_ffff_f000,
            va_start: 0x7_0000_0000,
            va_size: 0x1_0000_0000,
            use_writeback: true,
            use_iocoherent: false,
        };
        let bytes = info.encode_capset(1);
        assert_eq!(bytes.len(), CAPSET_SIZE);
        assert_eq!(le::u32(&bytes, cap::WIRE_FORMAT_VERSION), 2);
        assert_eq!(le::u32(&bytes, cap::VERSION_MAJOR), 1);
        assert_eq!(le::u32(&bytes, cap::VERSION_MINOR), 12);
        assert_eq!(le::u32(&bytes, cap::VERSION_PATCHLEVEL), 0);
        assert_eq!(le::u32(&bytes, cap::CONTEXT_TYPE), VIRTGPU_DRM_CONTEXT_MSM);
        assert_eq!(le::u32(&bytes, cap::PAD), 0);
        assert_eq!(le::u32(&bytes, cap::HAS_CACHED_COHERENT), 1);
        assert_eq!(le::u32(&bytes, cap::PRIORITIES), 1);
        assert_eq!(le::u64(&bytes, cap::VA_START), 0x7_0000_0000);
        assert_eq!(le::u64(&bytes, cap::VA_SIZE), 0x1_0000_0000);
        assert_eq!(le::u32(&bytes, cap::GPU_ID), 610);
        assert_eq!(le::u32(&bytes, cap::GMEM_SIZE), 256 << 10);
        assert_eq!(le::u64(&bytes, cap::GMEM_BASE), 0x0010_0000);
        assert_eq!(le::u64(&bytes, cap::CHIP_ID), 0x0601_0000);
        assert_eq!(le::u32(&bytes, cap::MAX_FREQ), 0);
        assert_eq!(le::u32(&bytes, cap::HIGHEST_BANK_BIT), 14);
        assert_eq!(le::u64(&bytes, cap::UBWC_SWIZZLE), 0);
        assert_eq!(le::u64(&bytes, cap::MACROTILE_MODE), 0);
        assert_eq!(le::u32(&bytes, cap::HAS_RAYTRACING), VIRTGPU_CAP_BOOL_FALSE);
        assert_eq!(le::u32(&bytes, cap::HAS_PREEMPTION), VIRTGPU_CAP_BOOL_FALSE);
        assert_eq!(le::u64(&bytes, cap::UCHE_TRAP_BASE), 0x0001_ffff_ffff_f000);
        // Trailing padding beyond u.msm (bytes 112..160) must remain zeroed.
        assert!(bytes[112..].iter().all(|&b| b == 0));
    }
}
