// SPDX-License-Identifier: MIT
//! Named threads (the C runtime's `pthread_create` + `pthread_setname_np`, e.g. "xh-blk-flush", "xnuhost-ram"): the
//! name shows in /proc/PID/task/*/comm, which `oneios-tool phone procs` and the `oneios-top` lines read. Plain
//! threads: never realtime (the owner's rule: the way back to One UI must always work).
use std::io;
use std::thread::{Builder, JoinHandle};

/// Linux keeps 15 bytes of a thread's name.
pub const NAME_MAX: usize = 15;

fn short(name: &str) -> String {
    crate::text::truncate(name, NAME_MAX).to_owned()
}

/// Locks `m`, taking it over when a thread panicked holding it: the bridges' and devices' state stays usable
/// (each writer leaves it whole), and a panic in one worker must not take the session's stop down with it.
#[inline]
pub fn lock<T>(m: &std::sync::Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    m.lock().unwrap_or_else(std::sync::PoisonError::into_inner)
}

/// Resets inherited single-core vCPU affinity and `uclamp` on a newly spawned host helper thread.
///
/// Several host helpers (`xh-blk-flush`, `encoder-link`, Bluetooth binder threads, `snd-capture`) are lazily spawned
/// from a vCPU's MMIO/device-open path while that vCPU thread is pinned 1:1 to a single core (e.g. Cortex-X4) and
/// carrying `uclamp.min = 1024`. Without resetting on worker entry, Linux inherits both permanently—pinning prime
/// clocks even at idle and during `thermal-cap-uclamp-max` and preempting that vCPU. Best-effort: kernels without
/// `uclamp` or restricted cpusets simply ignore the failed syscall.
#[cfg(target_os = "linux")]
pub fn detach_vcpu_scheduling() {
    #[repr(C)]
    struct SchedAttr {
        size: u32,
        sched_policy: u32,
        sched_flags: u64,
        sched_nice: i32,
        sched_priority: u32,
        sched_runtime: u64,
        sched_deadline: u64,
        sched_period: u64,
        sched_util_min: u32,
        sched_util_max: u32,
    }
    const SCHED_FLAG_KEEP_ALL: u64 = 0x18;
    const SCHED_FLAG_UTIL_CLAMP_MIN: u64 = 0x20;
    const SCHED_FLAG_UTIL_CLAMP_MAX: u64 = 0x40;

    // SAFETY: zero-initialized cpu_set_t with valid CPU indices 0..count; sched_setaffinity(0, ...) updates only this thread.
    unsafe {
        let mut set: libc::cpu_set_t = std::mem::zeroed();
        let ncpus = (libc::sysconf(libc::_SC_NPROCESSORS_CONF).clamp(1, 1024)) as usize;
        for cpu in 0..ncpus {
            libc::CPU_SET(cpu, &mut set);
        }
        let _ = libc::sched_setaffinity(0, std::mem::size_of::<libc::cpu_set_t>(), &set);

        let attr = SchedAttr {
            size: std::mem::size_of::<SchedAttr>() as u32,
            sched_policy: 0,
            sched_flags: SCHED_FLAG_KEEP_ALL | SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX,
            sched_nice: 0,
            sched_priority: 0,
            sched_runtime: 0,
            sched_deadline: 0,
            sched_period: 0,
            sched_util_min: 0,
            sched_util_max: 1024,
        };
        let _ = libc::syscall(libc::SYS_sched_setattr, 0i32, &attr as *const SchedAttr, 0u32);
    }
}

#[cfg(not(target_os = "linux"))]
pub fn detach_vcpu_scheduling() {}

/// Starts `f` on a thread named `name` (cut to [`NAME_MAX`] bytes).
pub fn spawn<T: Send + 'static>(name: &str, f: impl FnOnce() -> T + Send + 'static) -> io::Result<JoinHandle<T>> {
    Builder::new().name(short(name)).spawn(move || {
        detach_vcpu_scheduling();
        f()
    })
}

/// [`spawn`] with a stack of `stack` bytes (virtio_blk.rs's flush thread: 64 KiB).
pub fn spawn_with_stack<T: Send + 'static>(
    name: &str,
    stack: usize,
    f: impl FnOnce() -> T + Send + 'static,
) -> io::Result<JoinHandle<T>> {
    Builder::new().name(short(name)).stack_size(stack).spawn(move || {
        detach_vcpu_scheduling();
        f()
    })
}

/// Names the calling thread (prctl PR_SET_NAME, as task.rs's "xnuhost-tasks").
pub fn set_name(name: &str) {
    let Ok(c) = std::ffi::CString::new(short(name)) else { return };
    // SAFETY: a valid NUL-terminated name of at most 15 bytes; PR_SET_NAME copies it.
    unsafe { libc::prctl(libc::PR_SET_NAME, c.as_ptr()) };
}

/// The calling thread's name as Linux keeps it.
pub fn name() -> String {
    let mut buf = [0u8; 16];
    // SAFETY: PR_GET_NAME writes at most 16 bytes, NUL-terminated, into the buffer.
    unsafe { libc::prctl(libc::PR_GET_NAME, buf.as_mut_ptr()) };
    crate::text::nul_text(&buf)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn names() {
        let h = spawn("xnuhost-a-very-long-name", name).unwrap();
        assert_eq!(h.join().unwrap(), "xnuhost-a-very-");
        let h = spawn_with_stack("xh-blk-flush", 64 << 10, || {
            set_name("renamed");
            name()
        })
        .unwrap();
        assert_eq!(h.join().unwrap(), "renamed");
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn spawned_worker_detaches_single_cpu_affinity() {
        // SAFETY: sysconf takes no pointers.
        let ncpus = unsafe { libc::sysconf(libc::_SC_NPROCESSORS_ONLN) };
        if ncpus < 2 {
            return;
        }
        // Run inside a temporary thread so we never alter the test runner thread's affinity.
        let count = std::thread::spawn(|| {
            // SAFETY: a zeroed cpu_set_t is valid; sched_setaffinity reads it for this thread only.
            unsafe {
                let mut one: libc::cpu_set_t = std::mem::zeroed();
                libc::CPU_SET(0, &mut one);
                let _ = libc::sched_setaffinity(0, std::mem::size_of::<libc::cpu_set_t>(), &one);
            }
            // SAFETY: a zeroed cpu_set_t is valid; sched_getaffinity writes it for this thread.
            spawn("xh-detach-test", || unsafe {
                let mut got: libc::cpu_set_t = std::mem::zeroed();
                assert_eq!(libc::sched_getaffinity(0, std::mem::size_of::<libc::cpu_set_t>(), &mut got), 0);
                libc::CPU_COUNT(&got)
            })
            .unwrap()
            .join()
            .unwrap()
        })
        .join()
        .unwrap();
        assert!(count >= 2, "expected spawned helper to detach from single-CPU pin, got {count}");
    }
}
