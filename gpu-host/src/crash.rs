// SPDX-License-Identifier: LGPL-3.0-or-later
//! Says where this process died. The engine only sees "signal 11", and the phone's own tombstone is
//! out of a user's reach, so a fatal signal writes a few lines to stderr (the engine's log) first:
//! the signal, the address, the thread, and the call chain as `library + offset`.
//!
//! The handler uses only what is safe in one: system calls, atomics and static buffers. It follows the
//! frame pointers and reads the stack by writing it into a pipe: the kernel refuses a bad address with
//! EFAULT, so a broken chain ends the walk instead of faulting again. Afterwards the signal goes on to the handler that was there before (Android's
//! debuggerd), so the process still ends with that signal and still gets its tombstone.

use std::cell::UnsafeCell;
use std::ffi::c_void;
use std::mem::MaybeUninit;
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};

const SIGNALS: [libc::c_int; 5] = [libc::SIGSEGV, libc::SIGBUS, libc::SIGILL, libc::SIGFPE, libc::SIGABRT];
const FRAMES: usize = 32;

struct Shared<T>(UnsafeCell<T>);
// SAFETY: OLD is written before any handler is installed; the buffers are used by the one thread that
// takes REPORTED.
unsafe impl<T> Sync for Shared<T> {}

static OLD: Shared<[MaybeUninit<libc::sigaction>; SIGNALS.len()]> = Shared(UnsafeCell::new([const { MaybeUninit::uninit() }; SIGNALS.len()]));
static MAPS: Shared<[u8; 8192]> = Shared(UnsafeCell::new([0; 8192]));
static FOUND: Shared<[Place; FRAMES]> = Shared(UnsafeCell::new([const { Place::NONE }; FRAMES]));
static REPORTED: AtomicBool = AtomicBool::new(false);
static DONE: AtomicBool = AtomicBool::new(false);
/// The pipe the stack is read through (read end, write end), made by `install`.
static PIPE: [AtomicI32; 2] = [AtomicI32::new(-1), AtomicI32::new(-1)];

#[derive(Clone, Copy)]
struct Place {
    offset: u64,
    name: [u8; 64],
    len: usize,
}

impl Place {
    const NONE: Place = Place { offset: 0, name: [0; 64], len: 0 };
}

/// One line, built without the allocator and written with one `write`.
struct Line {
    b: [u8; 224],
    n: usize,
}

impl Line {
    fn new() -> Line {
        let mut l = Line { b: [0; 224], n: 0 };
        l.s(b"asoft-gpu-host: crash: ");
        l
    }
    fn s(&mut self, t: &[u8]) -> &mut Line {
        for &c in t {
            if self.n < self.b.len() - 1 {
                self.b[self.n] = c;
                self.n += 1;
            }
        }
        self
    }
    fn num(&mut self, mut v: u64, base: u64) -> &mut Line {
        let mut d = [0u8; 20];
        let mut i = d.len();
        loop {
            i -= 1;
            d[i] = b"0123456789abcdef"[(v % base) as usize];
            v /= base;
            if v == 0 {
                break;
            }
        }
        self.s(&d[i..])
    }
    fn hex(&mut self, v: u64) -> &mut Line {
        self.s(b"0x").num(v, 16)
    }
    fn end(&mut self) {
        self.b[self.n] = b'\n';
        // SAFETY: a write of a local buffer.
        unsafe { libc::write(2, self.b.as_ptr() as *const c_void, self.n + 1) };
    }
}

/// Two words at `at` (a frame record), or None where nothing is mapped.
fn read2(at: u64) -> Option<[u64; 2]> {
    let mut v = [0u64; 2];
    let [r, w] = [PIPE[0].load(Ordering::SeqCst), PIPE[1].load(Ordering::SeqCst)];
    // SAFETY: the kernel checks `at`; `v` is a local of 16 bytes. Both ends are non-blocking.
    unsafe {
        if libc::write(w, at as *const c_void, 16) != 16 || libc::read(r, v.as_mut_ptr() as *mut c_void, 16) != 16 {
            return None;
        }
    }
    Some(v)
}

/// (pc, lr, fp) of the interrupted code; lr is 0 where the machine has none.
#[cfg(target_arch = "aarch64")]
unsafe fn registers(ctx: *mut c_void) -> (u64, u64, u64) {
    let m = &(*(ctx as *const libc::ucontext_t)).uc_mcontext;
    (m.pc, m.regs[30], m.regs[29])
}
#[cfg(target_arch = "x86_64")]
unsafe fn registers(ctx: *mut c_void) -> (u64, u64, u64) {
    let g = &(*(ctx as *const libc::ucontext_t)).uc_mcontext.gregs;
    (g[libc::REG_RIP as usize] as u64, 0, g[libc::REG_RBP as usize] as u64)
}

/// A return address without its pointer authentication bits (user addresses are 48 bits at most here).
fn strip(a: u64) -> u64 {
    if cfg!(target_arch = "aarch64") { a & 0x0000_ffff_ffff_ffff } else { a }
}

fn hexval(b: &[u8]) -> (u64, usize) {
    let mut v = 0u64;
    let mut i = 0;
    while i < b.len() {
        let d = match b[i] {
            c @ b'0'..=b'9' => c - b'0',
            c @ b'a'..=b'f' => c - b'a' + 10,
            _ => break,
        };
        v = v << 4 | d as u64;
        i += 1;
    }
    (v, i)
}

/// One line of /proc/self/maps against every address: `start-end perms offset dev inode   path`.
fn match_line(l: &[u8], at: &[u64], found: &mut [Place]) {
    let (start, i) = hexval(l);
    if l.get(i) != Some(&b'-') {
        return;
    }
    let (end, j) = hexval(&l[i + 1..]);
    if !at.iter().any(|&a| a >= start && a < end) {
        return;
    }
    let mut fields = l[i + 1 + j..].split(|&c| c == b' ').filter(|f| !f.is_empty());
    let _perms = fields.next();
    let (file_offset, _) = hexval(fields.next().unwrap_or(b""));
    let path = fields.nth(2).unwrap_or(b"(no file)");
    let name = path.rsplit(|&c| c == b'/').next().unwrap_or(path);
    for (k, &a) in at.iter().enumerate() {
        if a >= start && a < end {
            let n = name.len().min(64);
            found[k].name[..n].copy_from_slice(&name[..n]);
            found[k].len = n;
            found[k].offset = a - start + file_offset;
        }
    }
}

fn find_places(at: &[u64], found: &mut [Place], buf: &mut [u8]) {
    // SAFETY: open/read/close of a proc file into `buf`.
    let fd = unsafe { libc::open(c"/proc/self/maps".as_ptr(), libc::O_RDONLY | libc::O_CLOEXEC) };
    if fd < 0 {
        return;
    }
    let mut have = 0;
    loop {
        let r = unsafe { libc::read(fd, buf[have..].as_mut_ptr() as *mut c_void, buf.len() - have) };
        if r <= 0 {
            break;
        }
        have += r as usize;
        let mut from = 0;
        while let Some(n) = buf[from..have].iter().position(|&c| c == b'\n') {
            match_line(&buf[from..from + n], at, found);
            from += n + 1;
        }
        if from == 0 && have == buf.len() {
            have = 0; // a line longer than the buffer: not one of a library
            continue;
        }
        buf.copy_within(from..have, 0);
        have -= from;
    }
    unsafe { libc::close(fd) };
}

fn signal_name(sig: libc::c_int) -> &'static [u8] {
    match sig {
        libc::SIGSEGV => b"SIGSEGV",
        libc::SIGBUS => b"SIGBUS",
        libc::SIGILL => b"SIGILL",
        libc::SIGFPE => b"SIGFPE",
        libc::SIGABRT => b"SIGABRT",
        _ => b"?",
    }
}

unsafe fn report(sig: libc::c_int, info: *mut libc::siginfo_t, ctx: *mut c_void) {
    let mut name = [0u8; 17];
    libc::prctl(libc::PR_GET_NAME, name.as_mut_ptr());
    let len = name.iter().position(|&c| c == 0).unwrap_or(16);
    let mut l = Line::new();
    l.s(b"signal ").num(sig as u64, 10).s(b" (").s(signal_name(sig)).s(b", code ");
    let code = (*info).si_code;
    if code < 0 {
        l.s(b"-");
    }
    l.num(code.unsigned_abs() as u64, 10).s(b")");
    if code > 0 {
        l.s(b" at ").hex((*info).si_addr() as u64);
    }
    l.s(b" in thread ").s(&name[..len]).end();

    let (pc, lr, mut fp) = registers(ctx);
    let mut at = [0u64; FRAMES];
    at[0] = strip(pc);
    let mut n = 1;
    if lr != 0 {
        at[n] = strip(lr);
        n += 1;
    }
    while n < FRAMES && fp != 0 && fp % 8 == 0 {
        let Some([next, ret]) = read2(fp) else { break };
        let ret = strip(ret);
        if ret == 0 {
            break;
        }
        // the innermost frame's return address is lr as well, while the function has not called on
        if !(n == 2 && lr != 0 && ret == at[1]) {
            at[n] = ret;
            n += 1;
        }
        if next <= fp {
            break;
        }
        fp = next;
    }
    let found = &mut *FOUND.0.get();
    find_places(&at[..n], &mut found[..n], &mut *MAPS.0.get());
    for i in 0..n {
        let mut l = Line::new();
        l.s(b"#").num(i as u64, 10).s(b" ");
        if found[i].len > 0 {
            l.s(&found[i].name[..found[i].len]).s(b" + ").hex(found[i].offset);
        } else {
            l.hex(at[i]).s(b" (not mapped)");
        }
        l.end();
    }
}

unsafe extern "C" fn on_fatal(sig: libc::c_int, info: *mut libc::siginfo_t, ctx: *mut c_void) {
    if !REPORTED.swap(true, Ordering::SeqCst) {
        report(sig, info, ctx);
        DONE.store(true, Ordering::SeqCst);
    } else {
        // another thread is reporting: give it a second before this one ends the process
        for _ in 0..100 {
            if DONE.load(Ordering::SeqCst) {
                break;
            }
            let t = libc::timespec { tv_sec: 0, tv_nsec: 10_000_000 };
            libc::nanosleep(&t, std::ptr::null_mut());
        }
    }
    // Back to the handler that was there: a fault happens again on return and goes to it; a signal that
    // was sent (abort) does not, so it is sent again and arrives when this handler returns.
    if let Some(i) = SIGNALS.iter().position(|&s| s == sig) {
        libc::sigaction(sig, (*OLD.0.get())[i].as_ptr(), std::ptr::null_mut());
    }
    if (*info).si_code <= 0 {
        libc::syscall(libc::SYS_tgkill, libc::getpid(), libc::syscall(libc::SYS_gettid), sig);
    }
}

/// Installs the handler; called once, before the library is opened and any thread is started.
pub fn install() {
    // SAFETY: OLD is written here only, before its signal's handler can run.
    unsafe {
        let mut p = [-1; 2];
        if libc::pipe2(p.as_mut_ptr(), libc::O_CLOEXEC | libc::O_NONBLOCK) == 0 {
            PIPE[0].store(p[0], Ordering::SeqCst);
            PIPE[1].store(p[1], Ordering::SeqCst);
        }
        for (i, &sig) in SIGNALS.iter().enumerate() {
            let old = (*OLD.0.get())[i].as_mut_ptr();
            if libc::sigaction(sig, std::ptr::null(), old) != 0 {
                continue;
            }
            let mut new: libc::sigaction = std::mem::zeroed();
            new.sa_sigaction = on_fatal as unsafe extern "C" fn(libc::c_int, *mut libc::siginfo_t, *mut c_void) as usize;
            new.sa_flags = libc::SA_SIGINFO | libc::SA_ONSTACK;
            libc::sigemptyset(&mut new.sa_mask);
            libc::sigaction(sig, &new, std::ptr::null_mut());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_maps_line_names_the_library_and_the_file_offset() {
        let mut f = [Place::NONE; 3];
        let at = [0x7a10_2010u64, 0x10, 0x7a10_3000];
        match_line(b"7a102000-7a103000 r-xp 00041000 fe:2a 1234                          /vendor/lib64/egl/libGLES_mali.so", &at, &mut f);
        assert_eq!(&f[0].name[..f[0].len], b"libGLES_mali.so");
        assert_eq!(f[0].offset, 0x41010);
        assert_eq!((f[1].len, f[2].len), (0, 0));
        match_line(b"7a103000-7a104000 rw-p 00000000 00:00 0 ", &at, &mut f);
        assert_eq!(&f[2].name[..f[2].len], b"(no file)");
        match_line(b"", &at, &mut f);
        match_line(b"zz", &at, &mut f);
    }

    /// Runs this test binary again as a child that dies of `how`; returns its signal and stderr.
    fn die(how: &str) -> (Option<i32>, String) {
        use std::os::unix::process::ExitStatusExt;
        let o = std::process::Command::new(std::env::current_exe().unwrap())
            .args(["--exact", "crash::tests::child", "--nocapture", "--test-threads=1"])
            .env("ASOFT_CRASH_TEST", how)
            .output()
            .unwrap();
        (o.status.signal(), String::from_utf8_lossy(&o.stderr).into_owned())
    }

    #[inline(never)]
    fn inner() {
        unsafe { std::ptr::write_volatile(std::hint::black_box(0x40) as *mut u32, 1) };
        std::hint::black_box(0);
    }
    #[inline(never)]
    fn middle() {
        inner();
        std::hint::black_box(0);
    }
    #[inline(never)]
    fn outer() {
        middle();
        std::hint::black_box(0);
    }

    #[test]
    fn child() {
        let Ok(how) = std::env::var("ASOFT_CRASH_TEST") else { return };
        install();
        let t = std::thread::Builder::new().name("gpu-worker".into()).spawn(move || match how.as_str() {
            "segv" => outer(),
            "jump" => unsafe { std::mem::transmute::<usize, extern "C" fn()>(std::hint::black_box(0x1230))() },
            _ => std::process::abort(),
        });
        let _ = t.unwrap().join();
    }

    #[test]
    fn a_fault_is_reported_and_still_ends_the_process_with_its_signal() {
        let (sig, err) = die("segv");
        assert_eq!(sig, Some(libc::SIGSEGV), "{err}");
        assert!(err.contains("crash: signal 11 (SIGSEGV, code 1) at 0x40 in thread gpu-worker"), "{err}");
        assert!(err.contains("crash: #0 asoft_gpu_host-"), "{err}");
        assert_eq!(err.matches("crash: signal").count(), 1, "{err}");
        // the chain goes on through the callers (build.sh builds with frame pointers)
        assert!(err.contains("crash: #3 asoft_gpu_host-"), "{err}");
    }

    #[test]
    fn a_jump_to_nowhere_is_reported() {
        let (sig, err) = die("jump");
        assert_eq!(sig, Some(libc::SIGSEGV), "{err}");
        assert!(err.contains("crash: #0 0x1230 (not mapped)"), "{err}");
    }

    #[test]
    fn an_abort_is_reported_and_stays_an_abort() {
        let (sig, err) = die("abort");
        assert_eq!(sig, Some(libc::SIGABRT), "{err}");
        assert!(err.contains("crash: signal 6 (SIGABRT, code -6) in thread gpu-worker"), "{err}");
    }
}
