//! The shim services the Apple SAP binaries import: a small code area in the
//! guest whose slots are intercepted by a Unicorn code hook and answered in
//! Rust — the memory services (malloc/free/memcpy/...), the platform services
//! (CF/IOKit/pthread shims), and the ICXS file read. Port of ipatool v2.7.0
//! `internal/sap/machine` (`shims.go`, `shim_memory.go`, `shim_platform.go`),
//! MIT.
//!
//! The shims are only ever dispatched from the machine's own emulation
//! (single-threaded behind the signer's lock), so the dispatcher works on a
//! raw pointer to the `Shims` captured by the trampoline.

use crate::machine::Machine;
use crate::unicorn::{self, Engine};
use anyhow::bail;
use std::os::raw::{c_int, c_void};

pub const SHIM_BASE: u64 = 0x0000_2000_0000_0000;
pub const SHIM_CODE_SIZE: u64 = 0x0000_0000_0008_0000;
pub const SHIM_SIZE: u64 = 0x0000_0000_0010_0000;
const SHIM_SLOT_SIZE: u64 = 16;

const MAX_GUEST_TRANSFER: u64 = 64 << 20;
const FILL_CHUNK_SIZE: usize = 65536;
const ENTROPY_POOL_SIZE: usize = 256;

type Handler = fn(&mut Shims) -> crate::Result<()>;

struct Entry {
    name: String,
    handler: Handler,
}

#[derive(Clone)]
struct Allocation {
    size: u64,
    reserved: u64,
}

pub struct Shims {
    engine: *mut Engine,
    entries: Vec<Entry>,
    symbols: std::collections::HashMap<String, u64>,
    code_cursor: u64,
    data_cursor: u64,
    fault: Option<anyhow::Error>,
    core_exports: std::collections::HashMap<String, u64>,
    icxs: Vec<u8>,
    icxs_offset: usize,
    errno: u64,
    heap_cursor: u64,
    allocations: std::collections::HashMap<u64, Allocation>,
    free_blocks: Vec<(u64, u64)>,
    iterator: u32,
    entropy_buf: [u8; ENTROPY_POOL_SIZE],
    entropy_pos: usize,
    urandom_fd: c_int,
    fill_buf: Vec<u8>,
}

const FAKE_HANDLE: u64 = u64::MAX;
const COREFP_FILE: u64 = 3;
const COREFP_PATH: &str = "/System/Library/PrivateFrameworks/CoreFP.framework/CoreFP";
const ICXS_PATH: &str = "./../CoreFP.icxs";
const KEY_SERIAL: &str = "IOPlatformSerialNumber";
const KEY_UUID: &str = "IOPlatformUUID";
const KEY_BOARD: &str = "board-id";
const KEYED_MESSAGE: &str = "objectForKey:";

/// The C ABI trampoline Unicorn calls for every instruction in the shim area.
pub unsafe extern "C" fn dispatch_trampoline(
    _uc: *mut c_void,
    address: u64,
    _size: u32,
    user_data: *mut c_void,
) {
    let shims = &mut *(user_data as *mut Shims);
    if let Err(e) = shims.dispatch(address) {
        shims.fail(e);
    }
}

impl Shims {
    /// Create the shim area and register the memory + platform services. The
    /// caller must install the dispatch hook against the *stable* (Boxed)
    /// address of the Shims — see `Machine::open`.
    pub fn new(engine: *mut Engine, core_exports: std::collections::HashMap<String, u64>, icxs: Vec<u8>) -> crate::Result<Shims> {
        unsafe {
            (*engine).mem_map(SHIM_BASE, SHIM_SIZE)?;
        }
        let mut s = Shims {
            engine,
            entries: Vec::new(),
            symbols: std::collections::HashMap::new(),
            code_cursor: SHIM_BASE,
            data_cursor: SHIM_BASE + SHIM_CODE_SIZE,
            fault: None,
            core_exports,
            icxs,
            icxs_offset: 0,
            errno: 0,
            heap_cursor: 0,
            allocations: std::collections::HashMap::new(),
            free_blocks: Vec::new(),
            iterator: 0,
            entropy_buf: [0u8; ENTROPY_POOL_SIZE],
            entropy_pos: ENTROPY_POOL_SIZE,
            urandom_fd: -1,
            fill_buf: Vec::new(),
        };
        s.register_memory_services()?;
        s.register_platform_services()?;
        Ok(s)
    }

    /// Install the code hook that dispatches shim calls, against this Shims'
    /// stable address (call it only when the Shims is heap-allocated).
    pub fn install_hook(&mut self) -> crate::Result<()> {
        let ptr = self as *mut Shims;
        unsafe {
            (*self.engine).add_code_hook(SHIM_BASE, SHIM_BASE + SHIM_CODE_SIZE - 1, dispatch_trampoline, ptr as *mut c_void)?;
        }
        Ok(())
    }

    pub fn fault(&self) -> Option<&anyhow::Error> {
        self.fault.as_ref()
    }

    pub fn take_fault(&mut self) -> Option<anyhow::Error> {
        self.fault.take()
    }

    pub fn reset_fault(&mut self) {
        self.fault = None;
    }

    fn fail(&mut self, err: anyhow::Error) {
        if self.fault.is_none() {
            self.fault = Some(err);
        }
        if let Err(e) = unsafe { (*self.engine).stop() } {
            if self.fault.is_none() {
                self.fault = Some(e);
            }
        }
    }

    /// The address the machine binds an import to: a stub slot that the code
    /// hook answers. Unknown imports become a stub that fails the guest.
    pub fn resolve(&mut self, name: &str) -> crate::Result<u64> {
        if let Some(&address) = self.symbols.get(name) {
            return Ok(address);
        }
        self.add_function(name, unsupported_import)
    }

    fn add_aliases(&mut self, names: &[&str], handler: Handler) -> crate::Result<()> {
        for name in names {
            self.add_function(name, handler)?;
        }
        Ok(())
    }

    fn add_function(&mut self, name: &str, handler: Handler) -> crate::Result<u64> {
        if let Some(&address) = self.symbols.get(name) {
            return Ok(address);
        }
        if self.code_cursor + SHIM_SLOT_SIZE > SHIM_BASE + SHIM_CODE_SIZE {
            bail!("guest service code area is full");
        }
        let address = self.code_cursor;
        self.code_cursor += SHIM_SLOT_SIZE;
        // a `ret` — the hook intercepts before it executes
        unsafe {
            (*self.engine).mem_write(address, &[0xC3])?;
        }
        self.entries.push(Entry { name: name.to_string(), handler });
        self.symbols.insert(name.to_string(), address);
        Ok(address)
    }

    fn add_data(&mut self, name: &str, data: &[u8]) -> crate::Result<u64> {
        if let Some(&address) = self.symbols.get(name) {
            return Ok(address);
        }
        self.data_cursor = crate::align(self.data_cursor, 8);
        if self.data_cursor + data.len() as u64 > SHIM_BASE + SHIM_SIZE {
            bail!("guest service data area is full");
        }
        let address = self.data_cursor;
        self.data_cursor += (data.len() as u64).max(8);
        unsafe {
            (*self.engine).mem_write(address, data)?;
        }
        self.symbols.insert(name.to_string(), address);
        Ok(address)
    }

    fn dispatch(&mut self, address: u64) -> crate::Result<()> {
        let Some(offset) = address.checked_sub(SHIM_BASE) else {
            bail!("guest entered unknown service address {address:#x}");
        };
        if offset % SHIM_SLOT_SIZE != 0 {
            bail!("guest entered unknown service address {address:#x}");
        }
        let index = (offset / SHIM_SLOT_SIZE) as usize;
        let Some(entry) = self.entries.get(index) else {
            bail!("guest entered unknown service address {address:#x}");
        };
        let handler = entry.handler;
        handler(self).map_err(|e| anyhow::anyhow!("{}: {e:#}", self.entries[index].name))
    }

    fn register_memory_services(&mut self) -> crate::Result<()> {
        self.add_aliases(&["_malloc"], shim_malloc)?;
        self.add_aliases(&["_malloc_good_size"], shim_malloc_good_size)?;
        self.add_aliases(&["_malloc_size"], shim_malloc_size)?;
        self.add_aliases(&["_calloc"], shim_calloc)?;
        self.add_aliases(&["_realloc", "_reallocf"], shim_realloc)?;
        self.add_aliases(&["_free"], shim_free)?;
        self.add_aliases(&["_memcpy", "_memmove"], shim_memmove)?;
        self.add_aliases(&["_memset"], shim_memset)?;
        self.add_aliases(&["___bzero"], shim_bzero)?;
        self.add_aliases(&["___memcpy_chk"], shim_checked_memcpy)?;
        self.add_aliases(&["___memset_chk"], shim_checked_memset)?;
        self.add_aliases(&["_memcmp"], shim_memcmp)?;
        self.add_aliases(&["_strcmp"], shim_strcmp)?;
        self.add_aliases(&["_strncmp"], shim_strncmp)?;
        self.add_aliases(&["_strlen"], shim_strlen)
    }

    fn register_platform_services(&mut self) -> crate::Result<()> {
        self.add_aliases(
            &[
                "_CFBundleGetMainBundle", "_CFDataGetBytePtr", "_CFDataGetLength", "_CFStringGetLength",
                "_CFStringGetMaximumSizeForEncoding", "_CFUUIDCreateString", "_IORegistryEntryFromPath",
                "_IORegistryEntrySearchCFProperty", "_IOServiceMatching", "_getenv", "_pthread_self",
            ],
            return_zero,
        )?;
        self.add_aliases(
            &[
                "_CFDictionaryGetValue", "_DADiskCopyDescription", "_DADiskCreateFromBSDName",
                "_DASessionCreate", "_IORegistryEntryCreateCFProperty",
            ],
            return_fake_handle,
        )?;
        self.add_aliases(
            &[
                "_CFRelease", "_IOObjectRelease", "_close", "_close$UNIX2003", "_pthread_mutex_lock",
                "_pthread_mutex_unlock", "_pthread_rwlock_init", "_pthread_rwlock_init$UNIX2003",
                "_pthread_rwlock_unlock", "_pthread_rwlock_unlock$UNIX2003", "_pthread_rwlock_wrlock",
                "_pthread_rwlock_wrlock$UNIX2003",
            ],
            return_zero,
        )?;
        self.add_aliases(&["_CFStringCreateWithCString"], cf_string_create)?;
        self.add_aliases(&["_CFStringCreateWithCStringNoCopy"], return_zero)?;
        self.add_aliases(&["_CFStringGetCString"], cf_string_get_cstring)?;
        self.add_aliases(&["_IOIteratorNext"], io_iterator_next)?;
        self.add_aliases(&["_IORegistryEntryGetParentEntry"], io_registry_entry_get_parent_entry)?;
        self.add_aliases(&["_IOServiceGetMatchingServices"], io_service_get_matching_services)?;
        self.add_aliases(&["_IOServiceGetMatchingService"], return_u32_max)?;
        self.add_aliases(&["_OSAtomicCompareAndSwap32Barrier"], compare_and_swap32)?;
        self.add_aliases(&["___error"], error_pointer)?;
        self.add_aliases(&["_abort", "___stack_chk_fail", "dyld_stub_binder"], shim_abort)?;
        self.add_aliases(&["_arc4random"], arc4random)?;
        self.add_aliases(&["_dlopen"], dlopen)?;
        self.add_aliases(&["_dlsym"], dlsym)?;
        self.add_aliases(&["_fcntl", "_fcntl$UNIX2003", "_lstat$INODE64", "_statfs", "_statfs$INODE64"], return_minus_one)?;
        self.add_aliases(&["_gettimeofday"], gettimeofday)?;
        self.add_aliases(&["_objc_msgSend"], objc_msg_send)?;
        self.add_aliases(&["_open", "_open$UNIX2003"], open)?;
        self.add_aliases(&["_pthread_once"], pthread_once)?;
        self.add_aliases(&["_read", "_read$UNIX2003"], read)?;
        self.add_aliases(&["_sysctl"], return_minus_one)?;
        self.add_aliases(&["_sysctlbyname"], sysctlbyname)?;

        self.errno = self.add_data("guest.errno", &[0u8; 8])?;
        self.add_data("___stack_chk_guard", &[0xA5, 0x71, 0x3C, 0xD9, 0x86, 0x42, 0xEF, 0x10])?;
        for name in [
            "_kCFAllocatorDefault",
            "_kCFAllocatorNull",
            "_kDADiskDescriptionVolumeUUIDKey",
            "_kIOMasterPortDefault",
        ] {
            self.add_data(name, &[0u8; 8])?;
        }
        Ok(())
    }

    // ---- guest-facing helpers -------------------------------------------------

    pub fn argument(&self, index: usize) -> crate::Result<u64> {
        const REGS: [c_int; 6] = [unicorn::REG_RDI, unicorn::REG_RSI, unicorn::REG_RDX, unicorn::REG_RCX, unicorn::REG_R8, unicorn::REG_R9];
        if index < REGS.len() {
            return unsafe { (*self.engine).reg_read(REGS[index]) };
        }
        let stack = unsafe { (*self.engine).reg_read(unicorn::REG_RSP) }?;
        let mut buf = [0u8; 8];
        unsafe { (*self.engine).mem_read_into(stack + 8 + (index - REGS.len()) as u64 * 8, &mut buf) }?;
        Ok(u64::from_le_bytes(buf))
    }

    pub fn set_result(&self, value: u64) -> crate::Result<()> {
        unsafe { (*self.engine).reg_write(unicorn::REG_RAX, value) }
    }

    fn read_u32(&self, address: u64) -> crate::Result<u32> {
        let mut buf = [0u8; 4];
        unsafe { (*self.engine).mem_read_into(address, &mut buf) }?;
        Ok(u32::from_le_bytes(buf))
    }

    fn write_u32(&self, address: u64, value: u32) -> crate::Result<()> {
        unsafe { (*self.engine).mem_write(address, &value.to_le_bytes()) }
    }

    fn read_u64(&self, address: u64) -> crate::Result<u64> {
        let mut buf = [0u8; 8];
        unsafe { (*self.engine).mem_read_into(address, &mut buf) }?;
        Ok(u64::from_le_bytes(buf))
    }

    fn write_u64(&self, address: u64, value: u64) -> crate::Result<()> {
        unsafe { (*self.engine).mem_write(address, &value.to_le_bytes()) }
    }

    fn read_cstring(&self, address: u64) -> crate::Result<String> {
        const MAXIMUM: usize = 4096;
        let mut buf = [0u8; 64];
        let mut value: Vec<u8> = Vec::new();
        let mut offset = 0usize;
        while offset < MAXIMUM {
            let cur_addr = address.wrapping_add(offset as u64);
            let page_rem = (0x1000 - (cur_addr & 0xfff)) as usize;
            let chunk = buf.len().min(MAXIMUM - offset).min(page_rem);
            unsafe { (*self.engine).mem_read_into(cur_addr, &mut buf[..chunk]) }?;
            if let Some(pos) = buf[..chunk].iter().position(|&b| b == 0) {
                if value.is_empty() {
                    return Ok(String::from_utf8_lossy(&buf[..pos]).into_owned());
                }
                value.extend_from_slice(&buf[..pos]);
                return Ok(String::from_utf8_lossy(&value).into_owned());
            }
            value.extend_from_slice(&buf[..chunk]);
            offset += chunk;
        }
        bail!("guest string exceeds {MAXIMUM} bytes")
    }

    fn read_cstring_len(&self, address: u64) -> crate::Result<usize> {
        const MAXIMUM: usize = 4096;
        let mut buf = [0u8; 64];
        let mut offset = 0usize;
        while offset < MAXIMUM {
            let cur_addr = address.wrapping_add(offset as u64);
            let page_rem = (0x1000 - (cur_addr & 0xfff)) as usize;
            let chunk = buf.len().min(MAXIMUM - offset).min(page_rem);
            unsafe { (*self.engine).mem_read_into(cur_addr, &mut buf[..chunk]) }?;
            if let Some(pos) = buf[..chunk].iter().position(|&b| b == 0) {
                return Ok(offset + pos);
            }
            offset += chunk;
        }
        bail!("guest string exceeds {MAXIMUM} bytes")
    }

    fn fill_guest(&mut self, address: u64, byte: u8, size: usize) -> crate::Result<()> {
        if size == 0 {
            return Ok(());
        }
        if byte == 0 {
            return unsafe { (*self.engine).mem_zero(address, size as u64) };
        }
        let chunk_size = size.min(FILL_CHUNK_SIZE);
        if self.fill_buf.len() < chunk_size {
            self.fill_buf.resize(chunk_size, byte);
        }
        self.fill_buf[..chunk_size].fill(byte);
        let mut remaining = size;
        let mut cursor = address;
        while remaining > 0 {
            let n = remaining.min(chunk_size);
            unsafe { (*self.engine).mem_write(cursor, &self.fill_buf[..n]) }?;
            cursor += n as u64;
            remaining -= n;
        }
        Ok(())
    }

    fn next_random_u32(&mut self) -> u32 {
        if self.entropy_pos + 4 > self.entropy_buf.len() {
            self.refill_entropy();
        }
        let i = self.entropy_pos;
        self.entropy_pos += 4;
        u32::from_le_bytes([
            self.entropy_buf[i],
            self.entropy_buf[i + 1],
            self.entropy_buf[i + 2],
            self.entropy_buf[i + 3],
        ])
    }

    fn refill_entropy(&mut self) {
        let rc = unsafe {
            libc::getentropy(
                self.entropy_buf.as_mut_ptr() as *mut c_void,
                self.entropy_buf.len(),
            )
        };
        if rc == 0 {
            self.entropy_pos = 0;
            return;
        }
        if self.urandom_fd < 0 {
            self.urandom_fd = unsafe {
                libc::open(
                    b"/dev/urandom\0".as_ptr() as *const _,
                    libc::O_RDONLY | libc::O_CLOEXEC,
                )
            };
        }
        if self.urandom_fd >= 0 {
            let mut filled = 0usize;
            while filled < self.entropy_buf.len() {
                let n = unsafe {
                    libc::read(
                        self.urandom_fd,
                        self.entropy_buf[filled..].as_mut_ptr() as *mut c_void,
                        self.entropy_buf.len() - filled,
                    )
                };
                if n <= 0 {
                    break;
                }
                filled += n as usize;
            }
        }
        self.entropy_pos = 0;
    }

    fn checked_size(value: u64) -> crate::Result<usize> {
        if value > MAX_GUEST_TRANSFER {
            bail!("guest transfer size {value} exceeds limit");
        }
        Ok(value as usize)
    }

    // ---- the memory services --------------------------------------------------

    fn allocate(&mut self, size: u64) -> crate::Result<u64> {
        if size > MAX_GUEST_TRANSFER {
            bail!("allocation size {size} exceeds limit");
        }
        let reserved = crate::align(size.max(1), 16);
        for i in 0..self.free_blocks.len() {
            let (address, block_size) = self.free_blocks[i];
            if block_size < reserved {
                continue;
            }
            if block_size == reserved {
                self.free_blocks.remove(i);
            } else {
                self.free_blocks[i] = (address + reserved, block_size - reserved);
            }
            self.allocations.insert(address, Allocation { size, reserved });
            return Ok(address);
        }
        let (heap_base, heap_size) = (Machine::heap_base(), Machine::heap_size());
        if self.heap_cursor > heap_size || reserved > heap_size - self.heap_cursor {
            bail!("guest heap exhausted");
        }
        let address = heap_base + self.heap_cursor;
        self.heap_cursor += reserved;
        self.allocations.insert(address, Allocation { size, reserved });
        Ok(address)
    }

    fn release(&mut self, address: u64) -> crate::Result<()> {
        let allocation = self
            .allocations
            .remove(&address)
            .ok_or_else(|| anyhow::anyhow!("free unknown pointer {address:#x}"))?;
        unsafe {
            (*self.engine).mem_zero(address, allocation.reserved)?;
        }
        self.coalesce_free_blocks(address, allocation.reserved);
        Ok(())
    }

    /// Insert a freed block into the sorted, coalesced free list in place (no sort or reallocation).
    fn coalesce_free_blocks(&mut self, address: u64, size: u64) {
        let pos = self.free_blocks.partition_point(|b| b.0 < address);
        let merge_left = pos > 0 && self.free_blocks[pos - 1].0 + self.free_blocks[pos - 1].1 == address;
        let merge_right = pos < self.free_blocks.len() && address + size == self.free_blocks[pos].0;
        match (merge_left, merge_right) {
            (true, true) => {
                let right_size = self.free_blocks[pos].1;
                self.free_blocks[pos - 1].1 += size + right_size;
                self.free_blocks.remove(pos);
            }
            (true, false) => {
                self.free_blocks[pos - 1].1 += size;
            }
            (false, true) => {
                self.free_blocks[pos].0 = address;
                self.free_blocks[pos].1 += size;
            }
            (false, false) => {
                self.free_blocks.insert(pos, (address, size));
            }
        }
        while let Some(&last) = self.free_blocks.last() {
            if last.0 + last.1 != Machine::heap_base() + self.heap_cursor {
                break;
            }
            self.heap_cursor -= last.1;
            self.free_blocks.pop();
        }
    }
}

impl Drop for Shims {
    fn drop(&mut self) {
        if self.urandom_fd >= 0 {
            unsafe {
                libc::close(self.urandom_fd);
            }
            self.urandom_fd = -1;
        }
    }
}

fn unsupported_import(_shims: &mut Shims) -> crate::Result<()> {
    Err(anyhow::anyhow!("guest called an unsupported import"))
}

// ---- memory handlers ---------------------------------------------------------

fn shim_malloc(shims: &mut Shims) -> crate::Result<()> {
    let size = shims.argument(0)?;
    let address = shims.allocate(size)?;
    shims.set_result(address)
}

fn shim_malloc_good_size(shims: &mut Shims) -> crate::Result<()> {
    let size = shims.argument(0)?;
    shims.set_result(crate::align(size.max(1), 16))
}

fn shim_malloc_size(shims: &mut Shims) -> crate::Result<()> {
    let address = shims.argument(0)?;
    let result = match shims.allocations.get(&address) {
        Some(a) => a.reserved,
        None => 0,
    };
    shims.set_result(result)
}

fn shim_calloc(shims: &mut Shims) -> crate::Result<()> {
    let count = shims.argument(0)?;
    let size = shims.argument(1)?;
    let total = count
        .checked_mul(size)
        .ok_or_else(|| anyhow::anyhow!("allocation size overflows"))?;
    let address = shims.allocate(total)?;
    if total != 0 {
        unsafe {
            (*shims.engine).mem_zero(address, total)?;
        }
    }
    shims.set_result(address)
}

fn shim_realloc(shims: &mut Shims) -> crate::Result<()> {
    let old_address = shims.argument(0)?;
    let new_size = shims.argument(1)?;
    if old_address == 0 {
        let address = shims.allocate(new_size)?;
        return shims.set_result(address);
    }
    let old = shims
        .allocations
        .get(&old_address)
        .cloned()
        .ok_or_else(|| anyhow::anyhow!("reallocate unknown pointer {old_address:#x}"))?;
    if new_size <= old.reserved {
        shims.allocations.insert(old_address, Allocation { size: new_size, reserved: old.reserved });
        return shims.set_result(old_address);
    }
    let new_address = shims.allocate(new_size)?;
    let data = unsafe { (*shims.engine).mem_read(old_address, old.size) }?;
    unsafe {
        (*shims.engine).mem_write(new_address, &data)?;
    }
    shims.release(old_address)?;
    shims.set_result(new_address)
}

fn shim_free(shims: &mut Shims) -> crate::Result<()> {
    let address = shims.argument(0)?;
    if address != 0 {
        shims.release(address)?;
    }
    shims.set_result(0)
}

fn shim_memmove(shims: &mut Shims) -> crate::Result<()> {
    let destination = shims.argument(0)?;
    let source = shims.argument(1)?;
    let length = shims.argument(2)?;
    let size = Shims::checked_size(length)?;
    if size != 0 {
        if size <= 64 {
            let mut buf = [0u8; 64];
            unsafe {
                (*shims.engine).mem_read_into(source, &mut buf[..size])?;
                (*shims.engine).mem_write(destination, &buf[..size])?;
            }
        } else {
            let data = unsafe { (*shims.engine).mem_read(source, size as u64) }?;
            unsafe {
                (*shims.engine).mem_write(destination, &data)?;
            }
        }
    }
    shims.set_result(destination)
}

fn shim_memset(shims: &mut Shims) -> crate::Result<()> {
    let destination = shims.argument(0)?;
    let value = shims.argument(1)?;
    let length = shims.argument(2)?;
    let size = Shims::checked_size(length)?;
    shims.fill_guest(destination, value as u8, size)?;
    shims.set_result(destination)
}

fn shim_bzero(shims: &mut Shims) -> crate::Result<()> {
    let destination = shims.argument(0)?;
    let length = shims.argument(1)?;
    let size = Shims::checked_size(length)?;
    unsafe {
        (*shims.engine).mem_zero(destination, size as u64)?;
    }
    shims.set_result(destination)
}

fn shim_checked_memcpy(shims: &mut Shims) -> crate::Result<()> {
    let length = shims.argument(2)?;
    let capacity = shims.argument(3)?;
    if length > capacity {
        bail!("checked copy exceeds destination");
    }
    shim_memmove(shims)
}

fn shim_checked_memset(shims: &mut Shims) -> crate::Result<()> {
    let length = shims.argument(2)?;
    let capacity = shims.argument(3)?;
    if length > capacity {
        bail!("checked fill exceeds destination");
    }
    shim_memset(shims)
}

fn shim_memcmp(shims: &mut Shims) -> crate::Result<()> {
    let left = shims.argument(0)?;
    let right = shims.argument(1)?;
    let length = shims.argument(2)?;
    let size = Shims::checked_size(length)?;
    let mut a = [0u8; 64];
    let mut b = [0u8; 64];
    let mut offset = 0usize;
    let mut result = 0i64;
    while offset < size {
        let n = (size - offset).min(64);
        unsafe {
            (*shims.engine).mem_read_into(left + offset as u64, &mut a[..n])?;
            (*shims.engine).mem_read_into(right + offset as u64, &mut b[..n])?;
        }
        let ord = a[..n].cmp(&b[..n]);
        if ord != std::cmp::Ordering::Equal {
            result = ord as i64;
            break;
        }
        offset += n;
    }
    shims.set_result(result as u64)
}

fn shim_strcmp(shims: &mut Shims) -> crate::Result<()> {
    let left = shims.argument(0)?;
    let right = shims.argument(1)?;
    let a = shims.read_cstring(left)?;
    let b = shims.read_cstring(right)?;
    let result = a.cmp(&b) as i64;
    shims.set_result(result as u64)
}

fn shim_strncmp(shims: &mut Shims) -> crate::Result<()> {
    let left = shims.argument(0)?;
    let right = shims.argument(1)?;
    let length = shims.argument(2)?;
    let size = Shims::checked_size(length)?;
    let mut a = [0u8; 64];
    let mut b = [0u8; 64];
    let mut offset = 0usize;
    let mut result = 0u64;
    'outer: while offset < size {
        let n = (size - offset).min(64);
        unsafe {
            (*shims.engine).mem_read_into(left + offset as u64, &mut a[..n])?;
            (*shims.engine).mem_read_into(right + offset as u64, &mut b[..n])?;
        }
        for i in 0..n {
            if a[i] != b[i] {
                result = (a[i] as i64 - b[i] as i64) as u64;
                break 'outer;
            }
            if a[i] == 0 {
                break 'outer;
            }
        }
        offset += n;
    }
    shims.set_result(result)
}

fn shim_strlen(shims: &mut Shims) -> crate::Result<()> {
    let address = shims.argument(0)?;
    let len = shims.read_cstring_len(address)?;
    shims.set_result(len as u64)
}

// ---- the platform handlers ---------------------------------------------------

fn return_zero(shims: &mut Shims) -> crate::Result<()> {
    shims.set_result(0)
}

fn return_fake_handle(shims: &mut Shims) -> crate::Result<()> {
    shims.set_result(FAKE_HANDLE)
}

fn return_u32_max(shims: &mut Shims) -> crate::Result<()> {
    shims.set_result(u32::MAX as u64)
}

fn return_minus_one(shims: &mut Shims) -> crate::Result<()> {
    shims.set_result(u64::MAX)
}

fn cf_string_create(shims: &mut Shims) -> crate::Result<()> {
    let address = shims.argument(1)?;
    let value = shims.read_cstring(address)?;
    let result = match value.as_str() {
        KEY_SERIAL | KEY_UUID | KEY_BOARD => FAKE_HANDLE,
        _ => 0,
    };
    shims.set_result(result)
}

fn cf_string_get_cstring(shims: &mut Shims) -> crate::Result<()> {
    let buffer = shims.argument(1)?;
    let capacity = shims.argument(2)?;
    if buffer == 0 || capacity == 0 {
        return shims.set_result(0);
    }
    unsafe {
        (*shims.engine).mem_write(buffer, &[0u8])?;
    }
    shims.set_result(1)
}

fn io_iterator_next(shims: &mut Shims) -> crate::Result<()> {
    shims.iterator = shims.iterator.wrapping_add(1);
    shims.set_result((shims.iterator % 2) as u64)
}

fn io_registry_entry_get_parent_entry(shims: &mut Shims) -> crate::Result<()> {
    let parent = shims.argument(2)?;
    if parent == 0 {
        bail!("parent registry entry output is null");
    }
    shims.write_u32(parent, u32::MAX)?;
    shims.set_result(0)
}

fn io_service_get_matching_services(shims: &mut Shims) -> crate::Result<()> {
    let iterator = shims.argument(2)?;
    if iterator == 0 {
        bail!("matching services iterator output is null");
    }
    shims.iterator = 0;
    shims.write_u32(iterator, u32::MAX)?;
    shims.set_result(0)
}

fn compare_and_swap32(shims: &mut Shims) -> crate::Result<()> {
    let old_value = shims.argument(0)?;
    let new_value = shims.argument(1)?;
    let address = shims.argument(2)?;
    let current = shims.read_u32(address)?;
    if current != old_value as u32 {
        return shims.set_result(0);
    }
    shims.write_u32(address, new_value as u32)?;
    shims.set_result(1)
}

fn error_pointer(shims: &mut Shims) -> crate::Result<()> {
    shims.set_result(shims.errno)
}

fn shim_abort(_shims: &mut Shims) -> crate::Result<()> {
    bail!("guest aborted")
}

fn arc4random(shims: &mut Shims) -> crate::Result<()> {
    // genuine randomness from the host (the reference uses crypto/rand), buffered in 256-byte chunks
    let value = shims.next_random_u32();
    shims.set_result(value as u64)
}

fn dlopen(shims: &mut Shims) -> crate::Result<()> {
    let path_address = shims.argument(0)?;
    let path = shims.read_cstring(path_address)?;
    if path == COREFP_PATH {
        return shims.set_result(FAKE_HANDLE);
    }
    shims.set_result(0)
}

fn dlsym(shims: &mut Shims) -> crate::Result<()> {
    let name_address = shims.argument(1)?;
    let name = shims.read_cstring(name_address)?;
    let address = shims.core_exports.get(&format!("_{name}")).copied().unwrap_or(0);
    shims.set_result(address)
}

fn gettimeofday(shims: &mut Shims) -> crate::Result<()> {
    let time_address = shims.argument(0)?;
    let zone_address = shims.argument(1)?;
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap_or_default();
    if time_address != 0 {
        let mut value = [0u8; 16];
        value[0..8].copy_from_slice(&(now.as_secs()).to_le_bytes());
        value[8..12].copy_from_slice(&(now.subsec_micros()).to_le_bytes());
        unsafe {
            (*shims.engine).mem_write(time_address, &value)?;
        }
    }
    if zone_address != 0 {
        unsafe {
            (*shims.engine).mem_write(zone_address, &[0u8; 8])?;
        }
    }
    shims.set_result(0)
}

fn objc_msg_send(shims: &mut Shims) -> crate::Result<()> {
    let selector_address = shims.argument(1)?;
    let selector = shims.read_cstring(selector_address)?;
    let result = if selector == KEYED_MESSAGE { FAKE_HANDLE } else { 0 };
    shims.set_result(result)
}

fn open(shims: &mut Shims) -> crate::Result<()> {
    let path_address = shims.argument(0)?;
    let path = shims.read_cstring(path_address)?;
    if path == ICXS_PATH {
        shims.icxs_offset = 0;
        return shims.set_result(COREFP_FILE);
    }
    shims.set_result(u64::MAX)
}

fn pthread_once(shims: &mut Shims) -> crate::Result<()> {
    let control = shims.argument(0)?;
    let initializer = shims.argument(1)?;
    let value = shims.read_u64(control)?;
    if value == 0 {
        return shims.set_result(0);
    }
    shims.write_u64(control, 0)?;
    let mut stack = unsafe { (*shims.engine).reg_read(unicorn::REG_RSP) }?;
    stack -= 8;
    shims.write_u64(stack, initializer)?;
    unsafe {
        (*shims.engine).reg_write(unicorn::REG_RSP, stack)?;
    }
    shims.set_result(0)
}

fn read(shims: &mut Shims) -> crate::Result<()> {
    let descriptor = shims.argument(0)?;
    let buffer = shims.argument(1)?;
    let requested = shims.argument(2)?;
    if descriptor != COREFP_FILE {
        return shims.set_result(u64::MAX);
    }
    let size = Shims::checked_size(requested)?;
    let remaining = shims.icxs.len().saturating_sub(shims.icxs_offset);
    let size = size.min(remaining);
    if size != 0 {
        let data = &shims.icxs[shims.icxs_offset..shims.icxs_offset + size];
        unsafe {
            (*shims.engine).mem_write(buffer, data)?;
        }
        shims.icxs_offset += size;
    }
    shims.set_result(size as u64)
}

fn sysctlbyname(shims: &mut Shims) -> crate::Result<()> {
    let length_address = shims.argument(2)?;
    if length_address != 0 {
        shims.write_u64(length_address, 0)?;
    }
    shims.set_result(0)
}

// The shims hold a raw pointer to the engine and are only touched from one
// thread at a time (behind the signer's lock, which is also the thread that
// runs the emulation and the hook that dispatches here).
unsafe impl Send for Shims {}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn checked_size_limits() {
        assert_eq!(Shims::checked_size(1024).unwrap(), 1024);
        assert!(Shims::checked_size(MAX_GUEST_TRANSFER + 1).is_err());
    }

    #[test]
    fn align_rounds_up() {
        assert_eq!(crate::align(1, 16), 16);
        assert_eq!(crate::align(16, 16), 16);
        assert_eq!(crate::align(17, 16), 32);
    }

    #[test]
    #[ignore]
    fn bench_sapd_shims_and_tls() {
        use std::hint::black_box;
        use std::time::Instant;

        let mut engine = Box::new(Engine::new().expect("unicorn engine"));
        engine
            .mem_map(Machine::heap_base(), Machine::heap_size())
            .expect("map heap");
        engine
            .mem_map(crate::machine::SCRATCH_BASE, 0x1000)
            .expect("map scratch");

        let mut shims = Shims::new(
            &mut *engine as *mut Engine,
            std::collections::HashMap::new(),
            Vec::new(),
        )
        .expect("shims");

        // (a) 20,000 arc4random shim calls via Shims::dispatch
        let arc4_addr = shims.resolve("_arc4random").expect("resolve _arc4random");
        const ARC4_ITERS: u64 = 20_000;
        let t0 = Instant::now();
        let mut arc4_acc = 0u64;
        for _ in 0..ARC4_ITERS {
            shims.dispatch(arc4_addr).expect("arc4random dispatch");
            arc4_acc = arc4_acc.wrapping_add(engine.reg_read(unicorn::REG_RAX).expect("read rax"));
        }
        let arc4_ms = t0.elapsed().as_secs_f64() * 1000.0;
        black_box(arc4_acc);
        println!(
            "BENCH sapd_arc4random_20k: {:.2} ms ({:.0} calls/s)",
            arc4_ms,
            (ARC4_ITERS as f64) / (arc4_ms / 1000.0)
        );

        // (b) 10,000 read_cstring calls on a 48-byte guest string
        let str_addr = crate::machine::SCRATCH_BASE;
        let guest_str = b"IOPlatformSerialNumber_benchmark_string_48bytes!\0";
        assert_eq!(guest_str.len(), 49);
        engine.mem_write(str_addr, guest_str).expect("write guest string");
        const CSTR_ITERS: u64 = 10_000;
        let t0 = Instant::now();
        let mut cstr_len_acc = 0usize;
        for _ in 0..CSTR_ITERS {
            let s = shims.read_cstring(str_addr).expect("read_cstring");
            cstr_len_acc = cstr_len_acc.wrapping_add(s.len());
        }
        let cstr_ms = t0.elapsed().as_secs_f64() * 1000.0;
        assert_eq!(cstr_len_acc, (CSTR_ITERS as usize) * 48);
        black_box(cstr_len_acc);
        println!(
            "BENCH sapd_read_cstring_48b_10k: {:.2} ms ({:.0} calls/s)",
            cstr_ms,
            (CSTR_ITERS as f64) / (cstr_ms / 1000.0)
        );

        // (c) 10,000 malloc(256) + memset(256) + free() cycles with 64 live blocks
        //     and 64 interleaved free blocks in heap to exercise coalesce_free_blocks.
        let mut seed_ptrs = Vec::with_capacity(128);
        for _ in 0..128 {
            seed_ptrs.push(shims.allocate(128).expect("seed alloc"));
        }
        for i in (0..128).step_by(2) {
            shims.release(seed_ptrs[i]).expect("seed free");
        }
        let probe_slot = shims.allocate(256).expect("probe alloc");
        let _barrier = shims.allocate(128).expect("barrier alloc");
        shims.release(probe_slot).expect("probe free");

        let malloc_addr = shims.resolve("_malloc").expect("resolve _malloc");
        let memset_addr = shims.resolve("_memset").expect("resolve _memset");
        let free_addr = shims.resolve("_free").expect("resolve _free");

        const HEAP_ITERS: u64 = 10_000;
        let t0 = Instant::now();
        let mut ptr_acc = 0u64;
        for i in 0..HEAP_ITERS {
            engine.reg_write(unicorn::REG_RDI, 256).expect("rdi size");
            shims.dispatch(malloc_addr).expect("malloc dispatch");
            let ptr = engine.reg_read(unicorn::REG_RAX).expect("malloc rax");
            assert_ne!(ptr, 0);

            engine.reg_write(unicorn::REG_RDI, ptr).expect("rdi ptr");
            engine
                .reg_write(unicorn::REG_RSI, (i & 0xff) as u64)
                .expect("rsi val");
            engine.reg_write(unicorn::REG_RDX, 256).expect("rdx len");
            shims.dispatch(memset_addr).expect("memset dispatch");

            engine.reg_write(unicorn::REG_RDI, ptr).expect("rdi free");
            shims.dispatch(free_addr).expect("free dispatch");
            ptr_acc = ptr_acc.wrapping_add(ptr);
        }
        let heap_ms = t0.elapsed().as_secs_f64() * 1000.0;
        black_box(ptr_acc);
        println!(
            "BENCH sapd_malloc_memset_free_10k: {:.2} ms ({:.0} cycles/s)",
            heap_ms,
            (HEAP_ITERS as f64) / (heap_ms / 1000.0)
        );

        drop(shims);
        drop(engine);
    }
}
