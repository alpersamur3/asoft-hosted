//! The SAP guest: Apple's CoreFP/CommerceKit/CommerceCore images loaded into a
//! Unicorn x86-64 engine, the memory regions, scratch space, the SysV call
//! convention, and the entry points the signer drives (initialize, exchange,
//! sign, teardown, dispose). Port of ipatool v2.7.0 `internal/sap/machine`
//! (MIT). The StoreAgent/kbsync surface of the reference (ipatool's content
//! download) is not part of sapd and is not ported.

use crate::assets::Bundle;
use crate::machimage::{Image, Memory};
use crate::shims::Shims;
use crate::unicorn::{self, Engine};
use anyhow::bail;
use std::os::raw::c_int;

pub const RETURN_ADDRESS: u64 = 0x0000_0001_0000_0000;
pub const COREFP_BASE: u64 = 0x0000_1000_0000_0000;
pub const COMMERCE_BASE: u64 = 0x0000_1000_4000_0000;
pub const KIT_BASE: u64 = 0x0000_1000_8000_0000;
pub const SCRATCH_BASE: u64 = 0x0000_3000_0000_0000;
pub const SCRATCH_SIZE: u64 = 32 << 20;
pub const HEAP_BASE: u64 = 0x0000_4000_0000_0000;
pub const HEAP_SIZE: u64 = 64 << 20;
pub const STACK_BASE: u64 = 0x0000_5000_0000_0000;
pub const STACK_SIZE: u64 = 8 << 20;
const STACK_END: u64 = STACK_BASE + STACK_SIZE;
const PAGE_SIZE: u64 = 0x1000;
const MAX_OUTPUT_SIZE: u64 = 16 << 20;
/// Bound one guest call by wall time (crypto instruction counts vary by input).
const GUEST_TIMEOUT_US: u64 = 60 * 1_000_000;

const CORE_EXPORT_NAMES: [&str; 6] = [
    "_WIn9UJ86JKdV4dM",
    "_X46O5IeS",
    "_YlCJ3lg",
    "_dku592fbFAj",
    "_fdjkDSAFjklaf2s",
    "_lxpgvVMLd0S7uRl",
];

const KIT_EXPORT_NAMES: [&str; 5] =
    ["_cp2g1b9ro", "_Mib5yocT", "_Fc3vhtJDvr", "_IPaI1oem5iL", "_jEHf8Xzsv8K"];

#[derive(Default)]
struct EntryPoints {
    initialize: u64,
    exchange: u64,
    sign: u64,
    teardown: u64,
    dispose: u64,
}

pub struct Machine {
    engine: Box<Engine>,
    services: Box<Shims>,
    entry: EntryPoints,
    scratch_cursor: u64,
    closed: bool,
}

impl Machine {
    pub fn heap_base() -> u64 {
        HEAP_BASE
    }
    pub fn heap_size() -> u64 {
        HEAP_SIZE
    }

    /// Open the runtime: load the three images, resolve the entry points,
    /// map the guest regions and install the shims (the reference `machine.Open`).
    pub fn open(bundle: &Bundle) -> crate::Result<Machine> {
        let core = Image::open("CoreFP", &bundle.core_fp)?;
        let commerce_core = Image::open("CommerceCore", &bundle.commerce_core)?;
        let commerce_kit = Image::open("CommerceKit", &bundle.commerce_kit)?;
        Self::open_images(core, commerce_core, commerce_kit, bundle.core_fp_icxs.clone())
    }

    /// Open the runtime taking ownership of `bundle` to avoid cloning the ~38 MiB Apple binaries.
    pub fn open_owned(bundle: Bundle) -> crate::Result<Machine> {
        let core = Image::open_owned("CoreFP", bundle.core_fp)?;
        let commerce_core = Image::open_owned("CommerceCore", bundle.commerce_core)?;
        let commerce_kit = Image::open_owned("CommerceKit", bundle.commerce_kit)?;
        Self::open_images(core, commerce_core, commerce_kit, bundle.core_fp_icxs)
    }

    fn open_images(
        mut core: Image,
        mut commerce_core: Image,
        mut commerce_kit: Image,
        icxs: Vec<u8>,
    ) -> crate::Result<Machine> {
        let mut exports: std::collections::HashMap<String, u64> = std::collections::HashMap::new();
        let mut core_exports: std::collections::HashMap<String, u64> = std::collections::HashMap::new();
        for name in CORE_EXPORT_NAMES {
            let address = core.export(name, COREFP_BASE)?;
            exports.insert(name.to_string(), address);
            core_exports.insert(name.to_string(), address);
        }
        let mac = commerce_core.export("_get_mac_address", COMMERCE_BASE)?;
        exports.insert("_get_mac_address".to_string(), mac);
        for name in KIT_EXPORT_NAMES {
            let address = commerce_kit.export(name, KIT_BASE)?;
            exports.insert(name.to_string(), address);
        }

        let mut engine = Box::new(Engine::new()?);
        for (address, size) in [
            (RETURN_ADDRESS, PAGE_SIZE),
            (SCRATCH_BASE, SCRATCH_SIZE),
            (HEAP_BASE, HEAP_SIZE),
            (STACK_BASE, STACK_SIZE),
        ] {
            engine.mem_map(address, size)?;
        }
        engine.mem_write(RETURN_ADDRESS, &[0xF4])?; // HLT at the return address

        let mut services = Box::new(Shims::new(
            &mut *engine as *mut Engine,
            core_exports,
            icxs,
        )?);
        services.install_hook()?;

        // All the imports the Apple binaries have that are not the exports above
        // resolve to shims (an unknown one fails the guest on call).
        let services_ptr = &mut *services as *mut Shims;
        let mut resolver = |name: &str| -> crate::Result<u64> {
            if let Some(&address) = exports.get(name) {
                return Ok(address);
            }
            unsafe { (*services_ptr).resolve(name) }
        };

        for (image, base) in [
            (&mut core, COREFP_BASE),
            (&mut commerce_core, COMMERCE_BASE),
            (&mut commerce_kit, KIT_BASE),
        ] {
            image.relocate(base, &mut resolver)?;
            image.load(&mut *engine)?;
        }

        let entry = EntryPoints {
            initialize: exports["_cp2g1b9ro"],
            exchange: exports["_Mib5yocT"],
            sign: exports["_Fc3vhtJDvr"],
            teardown: exports["_IPaI1oem5iL"],
            dispose: exports["_jEHf8Xzsv8K"],
        };

        Ok(Machine { engine, services, entry, scratch_cursor: 0, closed: false })
    }

    /// `Initialize(hardwareID)`: run the SAP initialization, return the context handle.
    pub fn initialize(&mut self, hardware_id: &[u8]) -> crate::Result<u64> {
        let hardware = hardware_block(hardware_id)?;
        self.begin_call();
        let context_field = self.scratch(&[], 8)?;
        let hardware_address = self.scratch(&hardware, hardware.len() as u64)?;
        let status = self.invoke(self.entry.initialize, &[context_field, hardware_address])?;
        if status as i32 != 0 {
            self.clear_scratch();
            bail!("SAP initialization returned {}", status as i32);
        }
        let context_value = self.read_u64(context_field)?;
        self.clear_scratch();
        if context_value == 0 {
            bail!("SAP initialization returned a null context");
        }
        Ok(context_value)
    }

    /// `Exchange(version, hardwareID, context, input) -> (output, state)`.
    pub fn exchange(
        &mut self,
        version: u32,
        hardware_id: &[u8],
        context_value: u64,
        input: &[u8],
    ) -> crate::Result<(Vec<u8>, i32)> {
        let hardware = hardware_block(hardware_id)?;
        self.begin_call();
        let hardware_address = self.scratch(&hardware, hardware.len() as u64)?;
        let input_address = self.scratch(input, input.len() as u64)?;
        let output_field = self.scratch(&[], 8)?;
        let length_field = self.scratch(&[], 8)?;
        let result_field = self.scratch(&[], 4)?;
        let status = self.invoke(
            self.entry.exchange,
            &[
                version as u64,
                hardware_address,
                context_value,
                input_address,
                input.len() as u64,
                output_field,
                length_field,
                result_field,
            ],
        )?;
        if status as i32 != 0 {
            self.clear_scratch();
            bail!("SAP exchange returned {}", status as i32);
        }
        let output = self.consume_output(output_field, length_field)?;
        let result = self.read_u32(result_field)?;
        self.clear_scratch();
        Ok((output, result as i32))
    }

    /// `Sign(context, input) -> signature`.
    pub fn sign(&mut self, context_value: u64, input: &[u8]) -> crate::Result<Vec<u8>> {
        self.begin_call();
        let input_address = self.scratch(input, input.len() as u64)?;
        let output_field = self.scratch(&[], 8)?;
        let length_field = self.scratch(&[], 8)?;
        let status = self.invoke(
            self.entry.sign,
            &[context_value, input_address, input.len() as u64, output_field, length_field],
        )?;
        if status as i32 != 0 {
            self.clear_scratch();
            bail!("SAP signing returned {}", status as i32);
        }
        let out = self.consume_output(output_field, length_field);
        self.clear_scratch();
        out
    }

    /// `Teardown(context)`.
    pub fn teardown(&mut self, context_value: u64) -> crate::Result<()> {
        let status = self.invoke(self.entry.teardown, &[context_value])?;
        if status as i32 != 0 {
            bail!("SAP teardown returned {}", status as i32);
        }
        Ok(())
    }

    fn dispose(&mut self, output: u64) -> crate::Result<()> {
        let status = self.invoke(self.entry.dispose, &[output])?;
        if status as i32 != 0 {
            bail!("SAP storage disposal returned {}", status as i32);
        }
        Ok(())
    }

    /// Call a guest function with SysV x86-64 argument registers, waiting at the
    /// return address; returns RAX.
    fn invoke(&mut self, function: u64, arguments: &[u64]) -> crate::Result<u64> {
        if self.closed {
            bail!("SAP guest machine is closed");
        }
        if function == 0 {
            bail!("SAP guest entry point is unavailable");
        }
        const REGS: [c_int; 6] =
            [unicorn::REG_RDI, unicorn::REG_RSI, unicorn::REG_RDX, unicorn::REG_RCX, unicorn::REG_R8, unicorn::REG_R9];
        for (index, reg) in REGS.iter().enumerate() {
            let value = arguments.get(index).copied().unwrap_or(0);
            self.engine.reg_write(*reg, value)?;
        }
        let extra = arguments.len().saturating_sub(REGS.len());
        let mut stack_pointer = STACK_END - (extra as u64 + 1) * 8;
        if stack_pointer % 16 != 8 {
            stack_pointer -= 8;
        }
        self.write_u64(stack_pointer, RETURN_ADDRESS)?;
        for index in 0..extra {
            self.write_u64(stack_pointer + 8 + index as u64 * 8, arguments[REGS.len() + index])?;
        }
        self.engine.reg_write(unicorn::REG_RSP, stack_pointer)?;
        self.services.reset_fault();

        self.engine.start_bounded(function, RETURN_ADDRESS, GUEST_TIMEOUT_US)
            .map_err(|e| {
                let rip = self.engine.reg_read(unicorn::REG_RIP).unwrap_or(0);
                anyhow::anyhow!("{e:#} (RIP={rip:#x})")
            })?;
        if let Some(fault) = self.services.take_fault() {
            return Err(fault);
        }
        let instruction = self.engine.reg_read(unicorn::REG_RIP)?;
        if instruction != RETURN_ADDRESS {
            bail!("SAP guest stopped unexpectedly at {instruction:#x}");
        }
        self.engine.reg_read(unicorn::REG_RAX)
    }

    fn begin_call(&mut self) {
        self.scratch_cursor = 0;
    }

    fn scratch(&mut self, data: &[u8], size: u64) -> crate::Result<u64> {
        let reserved = crate::align(size.max(1), 16);
        if self.scratch_cursor > SCRATCH_SIZE || reserved > SCRATCH_SIZE - self.scratch_cursor {
            bail!("SAP guest scratch space exhausted");
        }
        let address = SCRATCH_BASE + self.scratch_cursor;
        self.scratch_cursor += reserved;
        if !data.is_empty() {
            self.engine.mem_write(address, data)?;
        } else if size != 0 {
            self.engine.mem_zero(address, size)?;
        }
        Ok(address)
    }

    fn clear_scratch(&mut self) {
        if self.scratch_cursor != 0 && !self.closed {
            let _ = self.engine.mem_zero(SCRATCH_BASE, self.scratch_cursor);
        }
        self.scratch_cursor = 0;
    }

    fn consume_output(&mut self, pointer_field: u64, length_field: u64) -> crate::Result<Vec<u8>> {
        let pointer = self.read_u64(pointer_field)?;
        let length = self.read_u64(length_field)?;
        let mut output = Vec::new();
        if length > MAX_OUTPUT_SIZE {
            bail!("SAP output is {length} bytes, maximum is {MAX_OUTPUT_SIZE}");
        } else if length == 0 {
            // empty
        } else if pointer == 0 {
            bail!("SAP returned a null output pointer");
        } else {
            output = self.engine.mem_read(pointer, length)?;
        }
        if pointer != 0 {
            let _ = self.dispose(pointer);
        }
        Ok(output)
    }

    fn read_u32(&self, address: u64) -> crate::Result<u32> {
        let mut buf = [0u8; 4];
        self.engine.mem_read_into(address, &mut buf)?;
        Ok(u32::from_le_bytes(buf))
    }

    fn read_u64(&self, address: u64) -> crate::Result<u64> {
        let mut buf = [0u8; 8];
        self.engine.mem_read_into(address, &mut buf)?;
        Ok(u64::from_le_bytes(buf))
    }

    fn write_u64(&self, address: u64, value: u64) -> crate::Result<()> {
        self.engine.mem_write(address, &value.to_le_bytes())
    }
}

impl Memory for Engine {
    fn mem_map(&mut self, address: u64, size: u64) -> crate::Result<()> {
        Engine::mem_map(self, address, size)
    }
    fn mem_write(&mut self, address: u64, data: &[u8]) -> crate::Result<()> {
        Engine::mem_write(self, address, data)
    }
}

impl Drop for Machine {
    fn drop(&mut self) {
        self.closed = true;
        // engine (declared first) drops first, clearing the code hook before
        // the shims it pointed at are freed.
    }
}

fn hardware_block(hardware_id: &[u8]) -> crate::Result<[u8; 24]> {
    if hardware_id.is_empty() || hardware_id.len() > 20 {
        bail!("hardware ID must contain between 1 and 20 bytes");
    }
    let mut result = [0u8; 24];
    result[0..4].copy_from_slice(&(hardware_id.len() as u32).to_le_bytes());
    result[4..4 + hardware_id.len()].copy_from_slice(hardware_id);
    Ok(result)
}
