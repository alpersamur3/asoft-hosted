// SPDX-License-Identifier: MIT
//! Transfer-only Vulkan copy into an existing KMS buffer. This never presents a framebuffer itself.
use ash::{vk, Device, Entry, Instance};
use std::ffi::CStr;
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, IntoRawFd, OwnedFd};
use std::sync::Arc;

type Result<T> = std::result::Result<T, String>;

fn dmabuf_size(fd: BorrowedFd<'_>) -> Result<u64> {
    let raw = fd.as_raw_fd();
    // SAFETY: DMA-BUF exposes its allocation length via SEEK_END(0).
    let length = unsafe { libc::lseek(raw, 0, libc::SEEK_END) };
    if length < 0 {
        return Err(format!("could not query DMA-BUF size: {}", std::io::Error::last_os_error()));
    }
    // SAFETY: restore the DMA-BUF's conventional seek position.
    if unsafe { libc::lseek(raw, 0, libc::SEEK_SET) } != 0 {
        return Err(format!("could not reset DMA-BUF position: {}", std::io::Error::last_os_error()));
    }
    Ok(length as u64)
}

fn allocation_size(logical: u64, backing: u64, required: u64, alignment: u64) -> Result<u64> {
    if logical == 0 || logical > backing || required > backing || backing > u64::from(super::blit_wire::MAX_BYTES) {
        return Err(format!(
            "DMA-BUF size mismatch: image span {logical} bytes, allocation {backing} bytes, Vulkan requires {required} bytes (alignment {alignment})"
        ));
    }
    Ok(backing)
}

pub(super) struct Buffer {
    dev: Arc<Device>,
    handle: vk::Buffer,
    memory: vk::DeviceMemory,
}

impl Drop for Buffer {
    fn drop(&mut self) {
        // SAFETY: the worker waits for every submitted transfer before evicting or releasing imports.
        unsafe {
            self.dev.destroy_buffer(self.handle, None);
            self.dev.free_memory(self.memory, None);
        }
    }
}

pub(super) struct Blit {
    _entry: Entry,
    instance: Instance,
    dev: Arc<Device>,
    phys: vk::PhysicalDevice,
    mem: ash::khr::external_memory_fd::Device,
    queue: vk::Queue,
    family: u32,
    pool: vk::CommandPool,
    cmd: vk::CommandBuffer,
    done: vk::Fence,
}

impl Blit {
    pub(super) fn open() -> Result<Self> {
        // SAFETY: the system Vulkan loader is dynamically loaded and retained until after the instance.
        unsafe {
            let entry = Entry::load().map_err(|e| e.to_string())?;
            let app = vk::ApplicationInfo::default()
                .application_name(c"OneiOS DRM transfer")
                .api_version(vk::API_VERSION_1_1);
            let instance = entry
                .create_instance(&vk::InstanceCreateInfo::default().application_info(&app), None)
                .map_err(|e| format!("Vulkan instance: {e}"))?;
            let parts = (|| {
                for phys in instance.enumerate_physical_devices().map_err(|e| format!("Vulkan devices: {e}"))? {
                    if instance.get_physical_device_properties(phys).vendor_id != 0x5143 {
                        continue;
                    }
                    let exts = instance
                        .enumerate_device_extension_properties(phys)
                        .map_err(|e| format!("Vulkan extensions: {e}"))?;
                    let names = [ash::khr::external_memory_fd::NAME, ash::ext::external_memory_dma_buf::NAME];
                    if !names
                        .iter()
                        .all(|name| exts.iter().any(|ext| CStr::from_ptr(ext.extension_name.as_ptr()) == *name))
                    {
                        continue;
                    }
                    // Use a graphics-capable transfer queue: implementations may restrict external transfers on dedicated queues.
                    let Some(family) = instance
                        .get_physical_device_queue_family_properties(phys)
                        .iter()
                        .position(|q| q.queue_count > 0 && q.queue_flags.contains(vk::QueueFlags::GRAPHICS))
                    else {
                        continue;
                    };
                    let request = vk::PhysicalDeviceExternalBufferInfo::default()
                        .usage(vk::BufferUsageFlags::TRANSFER_SRC | vk::BufferUsageFlags::TRANSFER_DST)
                        .handle_type(vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT);
                    let mut caps = vk::ExternalBufferProperties::default();
                    instance.get_physical_device_external_buffer_properties(phys, &request, &mut caps);
                    if !caps
                        .external_memory_properties
                        .external_memory_features
                        .contains(vk::ExternalMemoryFeatureFlags::IMPORTABLE)
                    {
                        continue;
                    }
                    let family = family as u32;
                    let queues =
                        [vk::DeviceQueueCreateInfo::default().queue_family_index(family).queue_priorities(&[1.0])];
                    let extensions = names.map(CStr::as_ptr);
                    let dev = instance
                        .create_device(
                            phys,
                            &vk::DeviceCreateInfo::default()
                                .queue_create_infos(&queues)
                                .enabled_extension_names(&extensions),
                            None,
                        )
                        .map_err(|e| format!("Vulkan device: {e}"))?;
                    let pool = match dev.create_command_pool(
                        &vk::CommandPoolCreateInfo::default()
                            .queue_family_index(family)
                            .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER),
                        None,
                    ) {
                        Ok(pool) => pool,
                        Err(e) => {
                            dev.destroy_device(None);
                            return Err(format!("Vulkan pool: {e}"));
                        }
                    };
                    let cmd = match dev.allocate_command_buffers(
                        &vk::CommandBufferAllocateInfo::default().command_pool(pool).command_buffer_count(1),
                    ) {
                        Ok(cmds) => cmds[0],
                        Err(e) => {
                            dev.destroy_command_pool(pool, None);
                            dev.destroy_device(None);
                            return Err(format!("Vulkan command buffer: {e}"));
                        }
                    };
                    let done = match dev.create_fence(&vk::FenceCreateInfo::default(), None) {
                        Ok(done) => done,
                        Err(e) => {
                            dev.destroy_command_pool(pool, None);
                            dev.destroy_device(None);
                            return Err(format!("Vulkan fence: {e}"));
                        }
                    };
                    let queue = dev.get_device_queue(family, 0);
                    return Ok((phys, dev, queue, family, pool, cmd, done));
                }
                Err("no Qualcomm Vulkan device supports DMA-BUF transfer buffers".to_owned())
            })();
            let (phys, dev, queue, family, pool, cmd, done) = match parts {
                Ok(parts) => parts,
                Err(e) => {
                    instance.destroy_instance(None);
                    return Err(e);
                }
            };
            let mem = ash::khr::external_memory_fd::Device::new(&instance, &dev);
            Ok(Self { _entry: entry, instance, dev: Arc::new(dev), phys, mem, queue, family, pool, cmd, done })
        }
    }

    pub(super) fn import(&self, fd: OwnedFd, bytes: u64, source: bool) -> Result<Buffer> {
        let backing = dmabuf_size(fd.as_fd())?;
        allocation_size(bytes, backing, bytes, 0)?;
        // SAFETY: fd is a live DMA-BUF. Vulkan takes its ownership only after successful allocation.
        unsafe {
            let mut ext = vk::ExternalMemoryBufferCreateInfo::default()
                .handle_types(vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT);
            let usage = if source { vk::BufferUsageFlags::TRANSFER_SRC } else { vk::BufferUsageFlags::TRANSFER_DST };
            let handle = self
                .dev
                .create_buffer(&vk::BufferCreateInfo::default().size(bytes).usage(usage).push_next(&mut ext), None)
                .map_err(|e| format!("Vulkan buffer: {e}"))?;
            let memory = (|| {
                let req = self.dev.get_buffer_memory_requirements(handle);
                let allocation = allocation_size(bytes, backing, req.size, req.alignment)?;
                let mut props = vk::MemoryFdPropertiesKHR::default();
                self.mem
                    .get_memory_fd_properties(
                        vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT,
                        fd.as_raw_fd(),
                        &mut props,
                    )
                    .map_err(|e| format!("Vulkan DMA-BUF properties: {e}"))?;
                let types = req.memory_type_bits & props.memory_type_bits;
                let count = self.instance.get_physical_device_memory_properties(self.phys).memory_type_count;
                let index = types.trailing_zeros();
                if index >= count {
                    return Err("no compatible Vulkan DMA-BUF memory type".to_owned());
                }
                let mut import = vk::ImportMemoryFdInfoKHR::default()
                    .handle_type(vk::ExternalMemoryHandleTypeFlags::DMA_BUF_EXT)
                    .fd(fd.as_raw_fd());
                let mut dedicated = vk::MemoryDedicatedAllocateInfo::default().buffer(handle);
                let memory = self
                    .dev
                    .allocate_memory(
                        &vk::MemoryAllocateInfo::default()
                            .allocation_size(allocation)
                            .memory_type_index(index)
                            .push_next(&mut import)
                            .push_next(&mut dedicated),
                        None,
                    )
                    .map_err(|e| format!("Vulkan DMA-BUF import: {e}"))?;
                let _ = fd.into_raw_fd();
                if let Err(e) = self.dev.bind_buffer_memory(handle, memory, 0) {
                    self.dev.free_memory(memory, None);
                    return Err(format!("Vulkan DMA-BUF bind: {e}"));
                }
                Ok(memory)
            })();
            match memory {
                Ok(memory) => Ok(Buffer { dev: self.dev.clone(), handle, memory }),
                Err(e) => {
                    self.dev.destroy_buffer(handle, None);
                    Err(e)
                }
            }
        }
    }

    pub(super) fn copy(&self, src: &Buffer, dst: &Buffer, regions: &[vk::BufferCopy]) -> Result<()> {
        // SAFETY: both imports are owned by this worker; bounds are checked before recording. The producer flush
        // is held until completion; KMS cannot consume the destination until this function returns success.
        unsafe {
            let fail = |e| format!("Vulkan scanout transfer: {e}");
            self.dev.reset_fences(&[self.done]).map_err(fail)?;
            self.dev.reset_command_buffer(self.cmd, vk::CommandBufferResetFlags::empty()).map_err(fail)?;
            self.dev
                .begin_command_buffer(
                    self.cmd,
                    &vk::CommandBufferBeginInfo::default().flags(vk::CommandBufferUsageFlags::ONE_TIME_SUBMIT),
                )
                .map_err(fail)?;
            let barriers = |acquire: bool| {
                let (from, to) = if acquire {
                    (vk::QUEUE_FAMILY_EXTERNAL, self.family)
                } else {
                    (self.family, vk::QUEUE_FAMILY_EXTERNAL)
                };
                [(src.handle, vk::AccessFlags::TRANSFER_READ), (dst.handle, vk::AccessFlags::TRANSFER_WRITE)].map(
                    |(buf, access)| {
                        vk::BufferMemoryBarrier::default()
                            .src_access_mask(if acquire { vk::AccessFlags::empty() } else { access })
                            .dst_access_mask(if acquire { access } else { vk::AccessFlags::empty() })
                            .src_queue_family_index(from)
                            .dst_queue_family_index(to)
                            .buffer(buf)
                            .size(vk::WHOLE_SIZE)
                    },
                )
            };
            self.dev.cmd_pipeline_barrier(
                self.cmd,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &barriers(true),
                &[],
            );
            self.dev.cmd_copy_buffer(self.cmd, src.handle, dst.handle, regions);
            self.dev.cmd_pipeline_barrier(
                self.cmd,
                vk::PipelineStageFlags::TRANSFER,
                vk::PipelineStageFlags::BOTTOM_OF_PIPE,
                vk::DependencyFlags::empty(),
                &[],
                &barriers(false),
                &[],
            );
            self.dev.end_command_buffer(self.cmd).map_err(fail)?;
            self.dev
                .queue_submit(self.queue, &[vk::SubmitInfo::default().command_buffers(&[self.cmd])], self.done)
                .map_err(fail)?;
            match self.dev.wait_for_fences(&[self.done], true, 50_000_000) {
                Ok(()) => Ok(()),
                Err(e) => {
                    // Never let the CPU or panel reuse a destination the GPU may still be writing.
                    // One bounded extra wait covers transient stalls; a stuck live device ends the session.
                    match self.dev.wait_for_fences(&[self.done], true, 250_000_000) {
                        Ok(()) | Err(vk::Result::ERROR_DEVICE_LOST) => Err(fail(e)),
                        Err(wait) => {
                            xh_core::loge!("display: DRM GPU blit still in flight ({e}; {wait}); ending runtime");
                            std::process::exit(1)
                        }
                    }
                }
            }
        }
    }
}

impl Drop for Blit {
    fn drop(&mut self) {
        // SAFETY: synchronous worker submissions are already complete; imports were destroyed above.
        unsafe {
            self.dev.destroy_fence(self.done, None);
            self.dev.destroy_command_pool(self.pool, None);
            self.dev.destroy_device(None);
            self.instance.destroy_instance(None);
        }
    }
}

/// Encode the damaged rectangle as one copy for packed whole rows, or one region per padded/subrect row.
pub(super) fn regions(
    rect: (u32, u32, u32, u32),
    src_offset: u64,
    src_pitch: u32,
    dst_pitch: u32,
    src_bytes: u64,
    dst_bytes: u64,
) -> Option<Vec<vk::BufferCopy>> {
    let (x, y, w, h) = rect;
    let n = u64::from(w) * 4;
    let xbytes = u64::from(x) * 4;
    if w == 0
        || h == 0
        || h > 8192
        || (src_offset | u64::from(src_pitch | dst_pitch)) & 3 != 0
        || xbytes.checked_add(n)? > u64::from(src_pitch.min(dst_pitch))
    {
        return None;
    }
    let src = |row: u32| src_offset.checked_add(u64::from(row) * u64::from(src_pitch))?.checked_add(xbytes);
    let dst = |row: u32| (u64::from(row) * u64::from(dst_pitch)).checked_add(xbytes);
    let last = y.checked_add(h - 1)?;
    if src(last)?.checked_add(n)? > src_bytes || dst(last)?.checked_add(n)? > dst_bytes {
        return None;
    }
    if x == 0 && n == u64::from(src_pitch) && src_pitch == dst_pitch {
        return Some(vec![vk::BufferCopy { src_offset: src(y)?, dst_offset: dst(y)?, size: n * u64::from(h) }]);
    }
    (y..=last).map(|row| Some(vk::BufferCopy { src_offset: src(row)?, dst_offset: dst(row)?, size: n })).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn binds_the_real_allocation_without_overstating_it() {
        assert_eq!(allocation_size(9000, 16384, 12288, 4096), Ok(16384));
        assert!(allocation_size(9000, 12288, 16384, 4096).unwrap_err().contains("Vulkan requires 16384 bytes"));
        assert!(allocation_size(9000, 8192, 8192, 4096).is_err());
        assert!(allocation_size(0, 8192, 8192, 4096).is_err());
    }

    #[test]
    fn packed_native_rows_use_one_copy_without_overrunning() {
        let bytes = 1440 * 3120 * 4;
        let r = regions((0, 0, 1440, 3120), 0, 5760, 5760, bytes, bytes).unwrap();
        assert_eq!(r.len(), 1);
        assert_eq!(r[0].size, bytes);
        assert!(regions((0, 0, 1440, 3120), 0, 5760, 5760, bytes, bytes - 4).is_none());
    }

    #[test]
    fn subrect_honours_each_pitch_and_never_copies_padding() {
        let r = regions((1, 2, 5, 2), 64, 64, 128, 1024, 1024).unwrap();
        assert_eq!((r[0].src_offset, r[0].dst_offset, r[0].size), (196, 260, 20));
        assert_eq!((r[1].src_offset, r[1].dst_offset, r[1].size), (260, 388, 20));
        assert!(regions((15, 0, 2, 1), 0, 64, 128, 1024, 1024).is_none());
    }
}
