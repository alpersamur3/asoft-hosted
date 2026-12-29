// SPDX-License-Identifier: LGPL-3.0-or-later
//! `--floor-report`: opens Android's (or the host's) Vulkan loader through the runtime's own
//! `Instance::new` (dlopen of libvulkan.so.1, then libvulkan.so; no loader is bundled), lists the
//! physical devices, and for each prints what it is and, item by item, whether it has what
//! metal2vulkan's runtime asks of it (its "floor", floor.rs), then the runtime's own verdict
//! (`PhysicalDevice::check`, and `Device::new` unless `--no-open`).
//!
//! The verdict is the runtime's. The per-item lines are read here from the same Vulkan queries the
//! runtime makes; the feature rows are generated from the runtime's tables (tools/gen-floor-tables.py)
//! and the limit rows restate floor.rs's `limits()`. The two are compared: an item the runtime
//! refuses that the rows do not show is printed as a note.
//!
//! It also reads the CPU, the kernel, some Android properties and the device nodes (sysinfo.rs), decides
//! the small floor (M2V_SMALL_FLOOR) in a child run of this program, and ends with the verdict lines and
//! the `asoft: key: value` block (summary.rs).
//!
//! Verdict lines: `asoft-gpu-host: floor: pass` or `floor: refused: <items>` (the full floor), the same
//! for `small floor:`, then `verdict:`, then the `asoft:` block.
//! Exit code: 0 the full floor passes, 3 only the small floor passes, 1 below both (a device was found and
//! it is below the floor or does not open), 2 no Vulkan loader, no instance or no physical device.

use crate::floor_tables::{Item, ITEMS};
use ash::vk;
use metal2vulkan_runtime::floor::{self, BelowFloor, Features};
use crate::summary::{self, GpuResult, Small, Tier};
use crate::sysinfo;
use metal2vulkan_runtime::{Device, DeviceOptions, Error, Instance, PhysicalDevice};
use std::ffi::{CStr, CString};
use std::io::Write;
use std::time::Duration;

pub const TOOL: &str = "asoft-gpu-host";

pub struct Options {
    /// Skip `Device::new` (a driver that crashes in vkCreateDevice would end the report).
    pub no_open: bool,
}

// ---- the floor's numbers (floor.rs), restated for the rows -----------------------------------------

/// `TEXTURES` 65,536: slots in each texture array.
const TEXTURES: u32 = 65_536;
/// `SAMPLED_ELEMENTS` (2 x TEXTURES) + TEXTURES.
const SAMPLED_IMAGES: u32 = 3 * TEXTURES;
/// 2 x TEXTURES + LEVEL_ELEMENTS (65,536).
const STORAGE_IMAGES: u32 = 3 * TEXTURES;
/// SAMPLER_ARRAYS 3 x SAMPLER_ELEMENTS 8,000.
const SAMPLER_DESCRIPTORS: u32 = 24_000;
const SAMPLERS: u32 = 4_000;
const WORKGROUP_INVOCATIONS: u32 = 1024;
const WORKGROUP_SIZE: [u32; 3] = [1024, 1024, 64];
const TIMESTAMP_BITS: u32 = 36;
const MAX_COLOR_ATTACHMENTS: u32 = 8;
/// What the report says of every row's source.
pub const FLOOR_SOURCE: &str = "metal2vulkan ea3ae5c + 48 iDroid patches (iDroid 6122521, metal2vulkan 0001-0048)";

/// The device values the limit rows read.
#[derive(Clone, Debug, Default)]
pub struct LimitInputs {
    pub sampled_per_stage: u32,
    pub sampled_per_set: u32,
    pub storage_per_stage: u32,
    pub storage_per_set: u32,
    pub samplers_per_stage: u32,
    pub samplers_per_set: u32,
    pub sampler_allocation_count: u32,
    pub per_stage_resources: u32,
    pub descriptors_in_all_pools: u32,
    pub workgroup_invocations: u32,
    pub workgroup_size: [u32; 3],
    pub timestamp_compute_and_graphics: bool,
    pub standard_sample_locations: bool,
    pub max_color_attachments: u32,
    pub max_fragment_output_attachments: u32,
    /// robustness2.nullDescriptor: without it one more descriptor (the occupancy binding) counts.
    pub null_descriptor: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LimitRow {
    pub name: String,
    pub device: u32,
    pub needed: u32,
}

impl LimitRow {
    pub fn ok(&self) -> bool {
        self.device >= self.needed
    }
}

/// floor.rs's `limits()`, row for row.
pub fn limit_rows(v: &LimitInputs) -> Vec<LimitRow> {
    let occ = u32::from(!v.null_descriptor);
    let row = |name: &str, device: u32, needed: u32| LimitRow { name: name.to_string(), device, needed };
    vec![
        row("maxPerStageDescriptorUpdateAfterBindSampledImages", v.sampled_per_stage, SAMPLED_IMAGES),
        row("maxDescriptorSetUpdateAfterBindSampledImages", v.sampled_per_set, SAMPLED_IMAGES),
        row("maxPerStageDescriptorUpdateAfterBindStorageImages", v.storage_per_stage, STORAGE_IMAGES),
        row("maxDescriptorSetUpdateAfterBindStorageImages", v.storage_per_set, STORAGE_IMAGES),
        row("maxPerStageDescriptorUpdateAfterBindSamplers", v.samplers_per_stage, SAMPLER_DESCRIPTORS),
        row("maxDescriptorSetUpdateAfterBindSamplers", v.samplers_per_set, SAMPLER_DESCRIPTORS),
        row("maxSamplerAllocationCount", v.sampler_allocation_count, SAMPLERS),
        row(
            "maxPerStageUpdateAfterBindResources",
            v.per_stage_resources,
            SAMPLED_IMAGES + STORAGE_IMAGES + occ + v.max_color_attachments,
        ),
        row(
            "maxUpdateAfterBindDescriptorsInAllPools",
            v.descriptors_in_all_pools,
            SAMPLED_IMAGES + STORAGE_IMAGES + occ + SAMPLER_DESCRIPTORS,
        ),
        row("maxComputeWorkGroupInvocations", v.workgroup_invocations, WORKGROUP_INVOCATIONS),
        row("maxComputeWorkGroupSize[0]", v.workgroup_size[0], WORKGROUP_SIZE[0]),
        row("maxComputeWorkGroupSize[1]", v.workgroup_size[1], WORKGROUP_SIZE[1]),
        row("maxComputeWorkGroupSize[2]", v.workgroup_size[2], WORKGROUP_SIZE[2]),
        row("timestampComputeAndGraphics", u32::from(v.timestamp_compute_and_graphics), 1),
        row("standardSampleLocations", u32::from(v.standard_sample_locations), 1),
        row("maxColorAttachments", v.max_color_attachments, MAX_COLOR_ATTACHMENTS),
        row("maxFragmentOutputAttachments", v.max_fragment_output_attachments, MAX_COLOR_ATTACHMENTS),
    ]
}

/// The three memory kinds the floor needs (floor.rs `choose`): what each asks and the first type
/// that holds it.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MemoryRow {
    pub name: &'static str,
    pub asks: &'static str,
    pub first_type: Option<u32>,
}

pub fn memory_rows(m: &vk::PhysicalDeviceMemoryProperties) -> Vec<MemoryRow> {
    let types = &m.memory_types[..m.memory_type_count as usize];
    let first = |flags: vk::MemoryPropertyFlags| {
        types.iter().position(|t| t.property_flags.contains(flags)).map(|i| i as u32)
    };
    let shared = vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_CACHED;
    vec![
        MemoryRow { name: "private", asks: "DEVICE_LOCAL", first_type: first(vk::MemoryPropertyFlags::DEVICE_LOCAL) },
        MemoryRow {
            name: "shared",
            asks: "HOST_VISIBLE | HOST_CACHED (HOST_COHERENT preferred)",
            first_type: first(shared | vk::MemoryPropertyFlags::HOST_COHERENT).or(first(shared)),
        },
        MemoryRow {
            name: "ring",
            asks: "DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT",
            first_type: first(
                vk::MemoryPropertyFlags::DEVICE_LOCAL | vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
            ),
        },
    ]
}

pub fn version_string(v: u32) -> String {
    format!("{}.{}.{}", vk::api_version_major(v), vk::api_version_minor(v), vk::api_version_patch(v))
}

/// A refusal line from the missing items, as the last line says it.
pub fn refused_line(devices: &[(String, Vec<String>)]) -> String {
    let parts: Vec<String> = devices
        .iter()
        .map(|(name, missing)| match devices.len() {
            1 => missing.join("; "),
            _ => format!("[{name}] {}", missing.join("; ")),
        })
        .collect();
    format!("{TOOL}: floor: refused: {}", parts.join(" | "))
}

// ---- reading the device ------------------------------------------------------------------------------

struct Queried {
    properties: vk::PhysicalDeviceProperties,
    v12: vk::PhysicalDeviceVulkan12Properties<'static>,
    extensions: Vec<CString>,
    features: Features,
    families: Vec<vk::QueueFamilyProperties>,
    memory: vk::PhysicalDeviceMemoryProperties,
}

fn listed(extensions: &[CString], name: &CStr) -> bool {
    extensions.iter().any(|e| e.as_c_str() == name)
}

/// The feature structures of the floor's table, each read only where its extension is listed (as
/// the runtime reads them), the Vulkan 1.1-1.3 ones always.
fn read_features(instance: &ash::Instance, physical: vk::PhysicalDevice, ext: &[CString]) -> Features {
    let mut f = Features::default();
    let l = |n: &CStr| listed(ext, n);
    let Features {
        core,
        vulkan11,
        vulkan12,
        vulkan13,
        maximal_reconvergence,
        subgroup_uniform_control_flow,
        quad_control,
        interlock,
        barycentric,
        robustness2,
        portability,
        feedback_loop,
        divisor,
        raster_order,
        border_swizzle,
        linear_attachment,
        fault,
        line_rasterization,
        maintenance5,
        maintenance8,
        pipeline_robustness,
        extended_dynamic_state,
        mesh,
        tile_image,
        ..
    } = &mut f;
    let mut f2 = vk::PhysicalDeviceFeatures2::default()
        .push_next(&mut *vulkan11)
        .push_next(&mut *vulkan12)
        .push_next(&mut *vulkan13);
    macro_rules! chain {
        ($cond:expr, $s:expr) => {
            if $cond {
                f2 = f2.push_next(&mut *$s);
            }
        };
    }
    chain!(l(ash::khr::shader_maximal_reconvergence::NAME), maximal_reconvergence);
    chain!(l(ash::khr::shader_subgroup_uniform_control_flow::NAME), subgroup_uniform_control_flow);
    chain!(l(ash::khr::shader_quad_control::NAME), quad_control);
    chain!(l(ash::ext::fragment_shader_interlock::NAME), interlock);
    chain!(l(ash::khr::fragment_shader_barycentric::NAME), barycentric);
    chain!(l(ash::ext::robustness2::NAME), robustness2);
    chain!(l(ash::khr::portability_subset::NAME), portability);
    chain!(l(ash::ext::attachment_feedback_loop_layout::NAME), feedback_loop);
    chain!(l(ash::khr::vertex_attribute_divisor::NAME) || l(ash::ext::vertex_attribute_divisor::NAME), divisor);
    chain!(l(ash::ext::rasterization_order_attachment_access::NAME), raster_order);
    chain!(l(ash::ext::border_color_swizzle::NAME), border_swizzle);
    chain!(l(ash::nv::linear_color_attachment::NAME), linear_attachment);
    chain!(l(ash::ext::device_fault::NAME), fault);
    chain!(l(ash::ext::line_rasterization::NAME), line_rasterization);
    chain!(l(ash::khr::maintenance5::NAME), maintenance5);
    chain!(l(floor::MAINTENANCE8), maintenance8);
    chain!(l(ash::ext::pipeline_robustness::NAME), pipeline_robustness);
    chain!(l(ash::ext::extended_dynamic_state::NAME), extended_dynamic_state);
    chain!(l(ash::ext::mesh_shader::NAME), mesh);
    chain!(l(ash::ext::shader_tile_image::NAME), tile_image);
    // SAFETY: the physical device belongs to the instance; the chain lives through the call.
    unsafe { instance.get_physical_device_features2(physical, &mut f2) };
    *core = f2.features;
    f
}

fn query(instance: &ash::Instance, physical: vk::PhysicalDevice) -> Result<Queried, String> {
    // SAFETY: the instance listed the physical device.
    let extensions: Vec<CString> = unsafe { instance.enumerate_device_extension_properties(physical) }
        .map_err(|e| format!("vkEnumerateDeviceExtensionProperties: {e}"))?
        .iter()
        .filter_map(|p| p.extension_name_as_c_str().ok().map(CStr::to_owned))
        .collect();
    let mut v12 = vk::PhysicalDeviceVulkan12Properties::default();
    let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut v12);
    // SAFETY: as above.
    unsafe { instance.get_physical_device_properties2(physical, &mut p2) };
    let properties = p2.properties;
    v12.p_next = std::ptr::null_mut();
    let features = read_features(instance, physical, &extensions);
    Ok(Queried {
        properties,
        v12,
        extensions,
        features,
        // SAFETY: as above.
        families: unsafe { instance.get_physical_device_queue_family_properties(physical) },
        memory: unsafe { instance.get_physical_device_memory_properties(physical) },
    })
}

fn limit_inputs(q: &Queried) -> LimitInputs {
    let l = &q.properties.limits;
    let d = &q.v12;
    LimitInputs {
        sampled_per_stage: d.max_per_stage_descriptor_update_after_bind_sampled_images,
        sampled_per_set: d.max_descriptor_set_update_after_bind_sampled_images,
        storage_per_stage: d.max_per_stage_descriptor_update_after_bind_storage_images,
        storage_per_set: d.max_descriptor_set_update_after_bind_storage_images,
        samplers_per_stage: d.max_per_stage_descriptor_update_after_bind_samplers,
        samplers_per_set: d.max_descriptor_set_update_after_bind_samplers,
        sampler_allocation_count: l.max_sampler_allocation_count,
        per_stage_resources: d.max_per_stage_update_after_bind_resources,
        descriptors_in_all_pools: d.max_update_after_bind_descriptors_in_all_pools,
        workgroup_invocations: l.max_compute_work_group_invocations,
        workgroup_size: l.max_compute_work_group_size,
        timestamp_compute_and_graphics: l.timestamp_compute_and_graphics == vk::TRUE,
        standard_sample_locations: l.standard_sample_locations == vk::TRUE,
        max_color_attachments: l.max_color_attachments,
        max_fragment_output_attachments: l.max_fragment_output_attachments,
        null_descriptor: q.features.robustness2.null_descriptor == vk::TRUE,
    }
}

// ---- the report --------------------------------------------------------------------------------------

fn ok_mark(ok: bool) -> &'static str {
    if ok { "ok     " } else { "MISSING" }
}

/// What a driver id means for the Mali route (None: nothing to say).
pub fn driver_note(id: vk::DriverId) -> Option<&'static str> {
    if id == vk::DriverId::ARM_PROPRIETARY {
        Some("ARM's proprietary Mali driver: iDroid patch 0029 lets the runtime import non-coherent host memory (aarch64 Android only, for this driver id only); it needs the DEVICE_LOCAL | HOST_VISIBLE | HOST_CACHED memory type listed below")
    } else if id == vk::DriverId::MESA_PANVK {
        Some("Mesa PanVK (the open-source Mali driver, experimental): iDroid PR #730 reports that it passes the small floor on a Mali-G57; patch 0029's non-coherent import is for ARM_PROPRIETARY only, so PanVK keeps the HOST_COHERENT-only import")
    } else {
        None
    }
}

/// The flags of a memory type or heap as words.
pub fn memory_flag_names(f: vk::MemoryPropertyFlags) -> String {
    let all = [
        (vk::MemoryPropertyFlags::DEVICE_LOCAL, "DEVICE_LOCAL"),
        (vk::MemoryPropertyFlags::HOST_VISIBLE, "HOST_VISIBLE"),
        (vk::MemoryPropertyFlags::HOST_COHERENT, "HOST_COHERENT"),
        (vk::MemoryPropertyFlags::HOST_CACHED, "HOST_CACHED"),
        (vk::MemoryPropertyFlags::LAZILY_ALLOCATED, "LAZILY_ALLOCATED"),
        (vk::MemoryPropertyFlags::PROTECTED, "PROTECTED"),
    ];
    let v: Vec<&str> = all.iter().filter(|(b, _)| f.contains(*b)).map(|(_, n)| *n).collect();
    if v.is_empty() { "(none)".to_string() } else { v.join(" | ") }
}

/// One device. Returns what it learned (the full floor's missing items; the small floor's answer is
/// filled in later) and writes its section.
fn report_device(out: &mut dyn Write, index: usize, instance: &Instance, physical: &PhysicalDevice, opts: &Options) -> GpuResult {
    let (_, vk_instance) = instance.raw();
    let q = match query(vk_instance, physical.raw()) {
        Ok(q) => q,
        Err(e) => {
            let _ = writeln!(out, "device {index}: could not be queried: {e}");
            return GpuResult {
                index,
                name: format!("device {index}"),
                vendor_id: 0,
                device_id: 0,
                device_type: "unknown".into(),
                api: "unknown".into(),
                driver_id: "unknown".into(),
                driver_name: String::new(),
                driver_info: String::new(),
                driver_version: 0,
                full_missing: vec![format!("query failed: {e}")],
                small: Small::Unknown("the device could not be queried".into()),
            };
        }
    };
    let p = &q.properties;
    let name = p.device_name_as_c_str().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    let driver_name = q.v12.driver_name_as_c_str().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    let driver_info = q.v12.driver_info_as_c_str().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    let _ = writeln!(out, "device {index}: {name}");
    let _ = writeln!(out, "  type {:?}, vendor {:#06x}, device {:#06x}", p.device_type, p.vendor_id, p.device_id);
    let _ = writeln!(out, "  Vulkan API {} (floor needs 1.3)", version_string(p.api_version));
    let _ = writeln!(
        out,
        "  driver: id {:?}, name \"{driver_name}\", info \"{driver_info}\", driverVersion {:#010x}, conformance {}.{}.{}.{}",
        q.v12.driver_id,
        p.driver_version,
        q.v12.conformance_version.major,
        q.v12.conformance_version.minor,
        q.v12.conformance_version.subminor,
        q.v12.conformance_version.patch,
    );
    if let Some(note) = driver_note(q.v12.driver_id) {
        let _ = writeln!(out, "  driver note: {note}");
    }
    let mut mine: Vec<String> = Vec::new(); // what this report sees missing, in the runtime's wording

    // version
    let v_ok = p.api_version >= floor::VERSION;
    let _ = writeln!(out, "  [{}] required  Vulkan version >= 1.3", ok_mark(v_ok));
    if !v_ok {
        mine.push(format!("Vulkan {}, below 1.3", version_string(p.api_version)));
    }

    // device extensions
    for &e in floor::DEVICE_EXTENSIONS {
        let ok = listed(&q.extensions, e);
        let _ = writeln!(out, "  [{}] required  extension {}", ok_mark(ok), e.to_string_lossy());
        if !ok {
            mine.push(e.to_string_lossy().into_owned());
        }
    }

    // required features
    let portability = listed(&q.extensions, ash::khr::portability_subset::NAME);
    let is_required = |it: &Item| it.requirement == "required" || (it.requirement.starts_with("required-on-portability") && portability);
    for it in ITEMS.iter().filter(|it| is_required(it)) {
        let ok = (it.read)(&q.features);
        let _ = writeln!(out, "  [{}] required  feature {}.{}", ok_mark(ok), it.structure, it.member);
        if !ok {
            mine.push(format!("{}.{}", it.structure, it.member));
        }
    }

    // limits
    let rows = limit_rows(&limit_inputs(&q));
    for r in &rows {
        let _ = writeln!(out, "  [{}] required  limit {} = {} (needs {})", ok_mark(r.ok()), r.name, r.device, r.needed);
        if !r.ok() {
            mine.push(format!("{} {}, below {}", r.name, r.device, r.needed));
        }
    }

    // queue family
    let family = q.families.iter().position(|f| f.queue_flags.contains(vk::QueueFlags::GRAPHICS | vk::QueueFlags::COMPUTE));
    match family {
        None => {
            let _ = writeln!(out, "  [{}] required  queue family with graphics and compute", ok_mark(false));
            mine.push("a queue family with graphics and compute".into());
        }
        Some(i) => {
            let bits = q.families[i].timestamp_valid_bits;
            let _ = writeln!(out, "  [ok     ] required  queue family {i} has graphics and compute");
            let ok = bits >= TIMESTAMP_BITS;
            let _ = writeln!(out, "  [{}] required  timestampValidBits of family {i} = {bits} (needs {TIMESTAMP_BITS})", ok_mark(ok));
            if !ok {
                mine.push(format!("timestampValidBits {bits}, below {TIMESTAMP_BITS}"));
            }
        }
    }

    // memory types
    for m in memory_rows(&q.memory) {
        let _ = writeln!(
            out,
            "  [{}] required  memory type for {} buffers: {}{}",
            ok_mark(m.first_type.is_some()),
            m.name,
            m.asks,
            m.first_type.map(|t| format!(" (first: type {t})")).unwrap_or_default()
        );
        if m.first_type.is_none() {
            mine.push(format!("a memory type with {}", m.asks));
        }
    }

    // every memory type and heap
    let _ = writeln!(out, "  memory heaps and types (information; the three rows above are what the floor asks):");
    for (i, h) in q.memory.memory_heaps[..q.memory.memory_heap_count as usize].iter().enumerate() {
        let _ = writeln!(out, "    heap {i}: {} MiB{}", h.size >> 20, if h.flags.contains(vk::MemoryHeapFlags::DEVICE_LOCAL) { ", DEVICE_LOCAL" } else { "" });
    }
    for (i, t) in q.memory.memory_types[..q.memory.memory_type_count as usize].iter().enumerate() {
        let _ = writeln!(out, "    type {i}: heap {}, {}", t.heap_index, memory_flag_names(t.property_flags));
    }
    if listed(&q.extensions, ash::ext::external_memory_host::NAME) {
        let mut emh = vk::PhysicalDeviceExternalMemoryHostPropertiesEXT::default();
        let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut emh);
        // SAFETY: the physical device belongs to the instance; the extension is listed.
        unsafe { vk_instance.get_physical_device_properties2(physical.raw(), &mut p2) };
        let _ = writeln!(out, "    VK_EXT_external_memory_host: minImportedHostPointerAlignment {}", emh.min_imported_host_pointer_alignment);
    } else {
        let _ = writeln!(out, "    VK_EXT_external_memory_host: not listed (the guest's RAM could not be imported without a copy)");
    }

    // optional extensions
    let _ = writeln!(out, "  optional extensions (the runtime enables each it finds):");
    let mut seen: Vec<&CStr> = Vec::new();
    let groups: [&[&CStr]; 9] = [
        floor::OPTIONAL_EXTENSIONS,
        floor::CALIBRATION_EXTENSIONS,
        floor::ATTACHMENT_READ_EXTENSIONS,
        floor::RASTER_ORDER_EXTENSIONS,
        floor::TILE_IMAGE_EXTENSIONS,
        floor::BORDER_SWIZZLE_EXTENSIONS,
        floor::BARYCENTRIC_EXTENSIONS,
        floor::INDIRECT_COMMANDS,
        floor::MESH_EXTENSIONS,
    ];
    for g in groups {
        for &e in g {
            if !seen.contains(&e) {
                seen.push(e);
                let _ = writeln!(out, "    [{}] {}", if listed(&q.extensions, e) { "yes" } else { "no " }, e.to_string_lossy());
            }
        }
    }
    let _ = writeln!(out, "  other extensions the Android route looks at (information only):");
    for n in [
        c"VK_ANDROID_external_memory_android_hardware_buffer",
        c"VK_KHR_external_semaphore_fd",
        c"VK_KHR_external_fence_fd",
        c"VK_KHR_incremental_present",
        c"VK_KHR_external_memory_fd",
        c"VK_EXT_external_memory_dma_buf",
        c"VK_EXT_queue_family_foreign",
    ] {
        let _ = writeln!(out, "    [{}] {}", if listed(&q.extensions, n) { "yes" } else { "no " }, n.to_string_lossy());
    }

    // optional features
    let _ = writeln!(out, "  optional features (a device without one takes a second form or refuses the one call):");
    for it in ITEMS.iter().filter(|it| !is_required(it) && it.requirement != "required-on-portability-subset-devices") {
        let _ = writeln!(
            out,
            "    [{}] {}.{}{}",
            if (it.read)(&q.features) { "yes" } else { "no " },
            it.structure,
            it.member,
            if it.requirement == "optional-extension-gated" { "  (read only where its extension is listed)" } else { "" }
        );
    }

    // the runtime's own decision
    let mut runtime_missing: Vec<String> = Vec::new();
    let mut verdict_missing: Vec<String>;
    match physical.check() {
        Ok(cap) => {
            let _ = writeln!(out, "  runtime check (PhysicalDevice::check): pass");
            let _ = writeln!(
                out,
                "    forms: feedback_loop={} raster_order={} tile_image_color_read={} calibrates={} float16={} robust_image_access2={}",
                cap.feedback_loop, cap.raster_order, cap.tile_image_color_read, cap.calibrates, cap.float16, cap.robust_image_access2
            );
            let _ = writeln!(out, "    queue family used: {}", cap.queue_family);
            verdict_missing = Vec::new();
            if opts.no_open {
                let _ = writeln!(out, "  device open (Device::new): not tried (--no-open)");
            } else {
                match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| Device::new(physical, DeviceOptions::default()))) {
                    Ok(Ok(device)) => {
                        let _ = writeln!(out, "  device open (Device::new): ok");
                        drop(device);
                        if !instance.wait_until_devices_torn_down(Duration::from_secs(10)) {
                            let _ = writeln!(out, "    note: the device did not finish tearing down in 10 s");
                        }
                    }
                    Ok(Err(e)) => {
                        let _ = writeln!(out, "  device open (Device::new): refused: {e}");
                        verdict_missing.push(format!("device open: {e}"));
                    }
                    Err(_) => {
                        let _ = writeln!(out, "  device open (Device::new): the runtime panicked");
                        verdict_missing.push("device open: the runtime panicked".into());
                    }
                }
            }
        }
        Err(BelowFloor { missing }) => {
            runtime_missing = missing.iter().map(|m| m.to_string()).collect();
            let _ = writeln!(out, "  runtime check (PhysicalDevice::check): refused, it lacks:");
            for m in &runtime_missing {
                let _ = writeln!(out, "    - {m}");
            }
            verdict_missing = runtime_missing.clone();
        }
    }

    // the report's rows against the runtime's answer
    for m in &runtime_missing {
        if !mine.iter().any(|x| m == x || m.starts_with(x.as_str()) || x.starts_with(m.as_str())) {
            let _ = writeln!(out, "  note: the runtime refuses an item this report's rows do not show: {m}");
        }
    }
    for x in &mine {
        if !runtime_missing.is_empty() && !runtime_missing.iter().any(|m| m == x || m.starts_with(x.as_str()) || x.starts_with(m.as_str())) {
            let _ = writeln!(out, "  note: the rows show an item missing that the runtime did not name: {x}");
        }
    }
    if verdict_missing.is_empty() && !mine.is_empty() && physical.check().is_ok() {
        let _ = writeln!(out, "  note: the rows show items missing ({}) that the runtime accepts; the runtime's answer stands", mine.join("; "));
    }
    let _ = writeln!(
        out,
        "{TOOL}: device {index}: {name} [{:#06x}:{:#06x}] {}",
        p.vendor_id,
        p.device_id,
        if verdict_missing.is_empty() { "pass".to_string() } else { format!("refused: {}", verdict_missing.join("; ")) }
    );
    GpuResult {
        index,
        name,
        vendor_id: p.vendor_id,
        device_id: p.device_id,
        device_type: format!("{:?}", p.device_type),
        api: version_string(p.api_version),
        driver_id: format!("{:?}", q.v12.driver_id),
        driver_name,
        driver_info,
        driver_version: p.driver_version,
        full_missing: verdict_missing,
        small: Small::Unknown("not decided yet".into()),
    }
}

// ---- the small floor, decided in a child process --------------------------------------------------------

/// The runtime reads M2V_SMALL_FLOOR once per process, so the small floor's answer comes from a second
/// run of this program with it set (`--probe-small`, internal). It prints, per device, one line:
/// `asoft-probe<TAB>index<TAB>pass` or `asoft-probe<TAB>index<TAB>refused<TAB>item<TAB>item...`.
pub const PROBE_ARG: &str = "--probe-small";
const PROBE_TAG: &str = "asoft-probe";
const PROBE_TIMEOUT: Duration = Duration::from_secs(90);

fn check_and_open(instance: &Instance, physical: &PhysicalDevice, no_open: bool) -> Vec<String> {
    match physical.check() {
        Ok(_) if no_open => Vec::new(),
        Ok(_) => match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| Device::new(physical, DeviceOptions::default()))) {
            Ok(Ok(device)) => {
                drop(device);
                let _ = instance.wait_until_devices_torn_down(Duration::from_secs(10));
                Vec::new()
            }
            Ok(Err(e)) => vec![format!("device open: {e}")],
            Err(_) => vec!["device open: the runtime panicked".into()],
        },
        Err(BelowFloor { missing }) => missing.iter().map(|m| m.to_string()).collect(),
    }
}

/// The child's side. Run with M2V_SMALL_FLOOR set. Exit code 0 when it printed its answers.
pub fn probe_small(out: &mut dyn Write, no_open: bool) -> i32 {
    let Ok(instance) = Instance::new(&[ash::khr::android_surface::NAME]) else { return 2 };
    let Ok(devices) = instance.physical_devices() else { return 2 };
    for (i, d) in devices.iter().enumerate() {
        let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| check_and_open(&instance, d, no_open)));
        let missing = r.unwrap_or_else(|_| vec!["the probe panicked on this device".into()]);
        if missing.is_empty() {
            let _ = writeln!(out, "{PROBE_TAG}\t{i}\tpass");
        } else {
            let one_line: Vec<String> = missing.iter().map(|m| m.replace(['\t', '\n'], " ")).collect();
            let _ = writeln!(out, "{PROBE_TAG}\t{i}\trefused\t{}", one_line.join("\t"));
        }
    }
    let _ = out.flush();
    0
}

/// Parses the child's output: the answer of device `index`, per device.
pub fn parse_probe(text: &str, count: usize) -> Vec<Small> {
    let mut v: Vec<Small> = (0..count).map(|_| Small::Unknown("the probe did not answer for this device".into())).collect();
    for line in text.lines() {
        let mut f = line.split('\t');
        if f.next() != Some(PROBE_TAG) {
            continue;
        }
        let Some(i) = f.next().and_then(|s| s.parse::<usize>().ok()).filter(|i| *i < count) else { continue };
        match f.next() {
            Some("pass") => v[i] = Small::Pass,
            Some("refused") => v[i] = Small::Refused(f.map(str::to_string).collect()),
            _ => {}
        }
    }
    v
}

/// Runs this program again with the small floor on, and reads its answers. Err: why it gave none.
fn run_probe(count: usize, no_open: bool) -> Result<Vec<Small>, String> {
    use std::process::{Command, Stdio};
    let exe = std::env::current_exe().map_err(|e| format!("no path of this program: {e}"))?;
    let mut cmd = Command::new(exe);
    cmd.arg(PROBE_ARG);
    if no_open {
        cmd.arg("--no-open");
    }
    let mut child = cmd
        .env("M2V_SMALL_FLOOR", "1")
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|e| format!("the probe did not start: {e}"))?;
    // Read the child's output on a thread so a full pipe never blocks it while we wait.
    let mut stdout = child.stdout.take().ok_or("no pipe to the probe")?;
    let reader = std::thread::spawn(move || {
        let mut s = String::new();
        let _ = std::io::Read::read_to_string(&mut stdout, &mut s);
        s
    });
    let start = std::time::Instant::now();
    let status = loop {
        match child.try_wait() {
            Ok(Some(s)) => break s,
            Ok(None) if start.elapsed() > PROBE_TIMEOUT => {
                let _ = child.kill(); // this child only, by handle
                let _ = child.wait();
                let _ = reader.join();
                return Err(format!("the probe did not finish in {} s and was stopped", PROBE_TIMEOUT.as_secs()));
            }
            Ok(None) => std::thread::sleep(Duration::from_millis(50)),
            Err(e) => return Err(format!("waiting for the probe: {e}")),
        }
    };
    let text = reader.join().unwrap_or_default();
    let answers = parse_probe(&text, count);
    if !status.success() && answers.iter().all(|a| matches!(a, Small::Unknown(_))) {
        return Err(format!("the probe ended with {status}"));
    }
    Ok(answers)
}

/// Why the report found no device to judge, and the verdict lines for it. Returns the exit code (2).
fn no_gpu(out: &mut dyn Write, sys: &sysinfo::System, why: &str) -> i32 {
    let _ = writeln!(out, "{TOOL}: floor: refused: {why}");
    let _ = writeln!(out, "{TOOL}: small floor: refused: {why}");
    let _ = writeln!(out, "{TOOL}: verdict: no GPU is usable here: the guest would be drawn by the CPU only");
    let tool = format!("{TOOL} {}", env!("CARGO_PKG_VERSION"));
    for l in summary::lines(&tool, sys, &[], Some(why)) {
        let _ = writeln!(out, "{l}");
    }
    2
}

/// Runs the report on `out`; returns the exit code: 0 the full floor passes, 3 only the small floor
/// passes, 1 below both, 2 no loader, instance or device.
pub fn run(out: &mut dyn Write, opts: &Options) -> i32 {
    let _ = writeln!(out, "{TOOL}: floor report ({TOOL} {}, floor of {FLOOR_SOURCE})", env!("CARGO_PKG_VERSION"));
    let _ = writeln!(out, "{TOOL}: this report only reads (the GPU driver's answers, /proc, a few properties); it changes nothing");
    if std::env::var_os("M2V_SMALL_FLOOR").is_some() {
        // The runtime reads it once per process. This report decides both floors itself: the full one here,
        // the small one in a second run of this program with it set.
        std::env::remove_var("M2V_SMALL_FLOOR");
        let _ = writeln!(out, "{TOOL}: note: M2V_SMALL_FLOOR was set in the environment; it is ignored here, both floors are decided below");
    }
    let sys = sysinfo::collect();
    sysinfo::write_section(out, &sys);
    let instance = match Instance::new(&[ash::khr::android_surface::NAME]) {
        Ok(i) => i,
        Err(Error::Loader(e)) => {
            let _ = writeln!(out, "{TOOL}: no Vulkan loader: neither libvulkan.so.1 nor libvulkan.so could be loaded ({e})");
            return no_gpu(out, &sys, "no Vulkan loader");
        }
        Err(e) => {
            let _ = writeln!(out, "{TOOL}: the Vulkan instance could not be made: {e}");
            return no_gpu(out, &sys, &format!("no Vulkan instance ({e})"));
        }
    };
    let (entry, _) = instance.raw();
    // SAFETY: the loader is loaded.
    let iv = unsafe { entry.try_enumerate_instance_version() }.ok().flatten().unwrap_or(vk::API_VERSION_1_0);
    let _ = writeln!(out, "Vulkan loader: loaded; instance version {}", version_string(iv));
    let ext: Vec<String> = instance.extensions().iter().map(|e| e.to_string_lossy().into_owned()).collect();
    let _ = writeln!(out, "instance extensions enabled: {}", ext.join(", "));
    let devices = match instance.physical_devices() {
        Ok(d) => d,
        Err(e) => {
            let _ = writeln!(out, "{TOOL}: vkEnumeratePhysicalDevices failed: {e}");
            return no_gpu(out, &sys, &format!("no Vulkan physical device ({e})"));
        }
    };
    if devices.is_empty() {
        let _ = writeln!(out, "{TOOL}: the loader lists no physical device (no Vulkan driver is installed, or none found a GPU)");
        return no_gpu(out, &sys, "no Vulkan physical device");
    }
    let _ = writeln!(out, "physical devices: {}", devices.len());
    let mut results: Vec<GpuResult> = Vec::new();
    for (i, d) in devices.iter().enumerate() {
        let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| report_device(out, i, &instance, d, opts)));
        match r {
            Ok(r) => results.push(r),
            Err(_) => results.push(GpuResult {
                index: i,
                name: format!("device {i}"),
                vendor_id: 0,
                device_id: 0,
                device_type: "unknown".into(),
                api: "unknown".into(),
                driver_id: "unknown".into(),
                driver_name: String::new(),
                driver_info: String::new(),
                driver_version: 0,
                full_missing: vec!["the report panicked on this device".into()],
                small: Small::Unknown("the report panicked on this device".into()),
            }),
        }
    }

    // The small floor (M2V_SMALL_FLOOR): decided by the runtime in a child run.
    let _ = writeln!(out, "small floor (M2V_SMALL_FLOOR: shaderOutputLayer not needed, compute workgroups of 512; for a watch-class guest, a phone's iOS 27 needs more):");
    match run_probe(results.len(), opts.no_open) {
        Ok(answers) => {
            for (r, a) in results.iter_mut().zip(answers) {
                // A device that passes the full floor passes the small one (it asks for less).
                r.small = if r.full_missing.is_empty() && !matches!(a, Small::Pass) { Small::Pass } else { a };
            }
        }
        Err(why) => {
            let _ = writeln!(out, "  the small floor could not be decided: {why}");
            for r in results.iter_mut() {
                r.small = if r.full_missing.is_empty() { Small::Pass } else { Small::Unknown(why.clone()) };
            }
        }
    }
    for r in &results {
        let _ = writeln!(out, "  device {} ({}): small floor {}", r.index, r.name, summary::small_word(r));
    }

    // The verdict lines (the full floor's lines are what M0 printed).
    let full_pairs: Vec<(String, Vec<String>)> = results.iter().map(|r| (r.name.clone(), r.full_missing.clone())).collect();
    let small_pairs: Vec<(String, Vec<String>)> = results
        .iter()
        .map(|r| {
            let m = match &r.small {
                Small::Pass => Vec::new(),
                Small::Refused(m) => m.clone(),
                Small::Unknown(w) => vec![format!("not decided: {w}")],
            };
            (r.name.clone(), m)
        })
        .collect();
    if let Some(first) = full_pairs.iter().position(|(_, m)| m.is_empty()) {
        let _ = writeln!(out, "{TOOL}: device {first} ({}) is the one the host would take", full_pairs[first].0);
        let _ = writeln!(out, "{TOOL}: floor: pass");
    } else {
        let _ = writeln!(out, "{}", refused_line(&full_pairs));
    }
    if small_pairs.iter().any(|(_, m)| m.is_empty()) {
        let _ = writeln!(out, "{TOOL}: small floor: pass");
    } else {
        let _ = writeln!(out, "{}", refused_line(&small_pairs).replacen("floor: refused", "small floor: refused", 1));
    }
    let best = summary::best(&results);
    let verdict = match best.map(GpuResult::tier) {
        Some(Tier::Full) => "the GPU passes the full floor: a candidate for the GPU route of iOS 27",
        Some(Tier::Small) => "only the small floor passes: enough for a watch-class guest at most; iOS 27 on this GPU needs more than the driver offers",
        _ => "no floor passes: the guest would be drawn by the CPU only",
    };
    let soft = if best.map_or(false, |b| b.device_type == "CPU") { " (a software renderer, not a phone GPU)" } else { "" };
    let _ = writeln!(out, "{TOOL}: verdict: {verdict}{soft}");
    let _ = writeln!(out, "{TOOL}: iOS 27 also needs LSE atomics on the CPU: {}", sys.cpu.lse().word());
    let tool = format!("{TOOL} {}", env!("CARGO_PKG_VERSION"));
    for l in summary::lines(&tool, &sys, &results, None) {
        let _ = writeln!(out, "{l}");
    }
    summary::exit_code(&results)
}
#[cfg(test)]
mod tests {
    use super::*;

    fn big() -> LimitInputs {
        LimitInputs {
            sampled_per_stage: 1 << 20,
            sampled_per_set: 1 << 20,
            storage_per_stage: 1 << 20,
            storage_per_set: 1 << 20,
            samplers_per_stage: 1 << 20,
            samplers_per_set: 1 << 20,
            sampler_allocation_count: 4000,
            per_stage_resources: 1 << 20,
            descriptors_in_all_pools: 1 << 20,
            workgroup_invocations: 1024,
            workgroup_size: [1024, 1024, 64],
            timestamp_compute_and_graphics: true,
            standard_sample_locations: true,
            max_color_attachments: 8,
            max_fragment_output_attachments: 8,
            null_descriptor: true,
        }
    }

    #[test]
    fn a_roomy_device_meets_every_limit_row() {
        let rows = limit_rows(&big());
        assert_eq!(rows.len(), 17);
        assert!(rows.iter().all(|r| r.ok()), "{rows:?}");
    }

    #[test]
    fn the_descriptor_sums_follow_floor_rs() {
        let rows = limit_rows(&big());
        let get = |n: &str| rows.iter().find(|r| r.name == n).unwrap().needed;
        assert_eq!(get("maxPerStageDescriptorUpdateAfterBindSampledImages"), 196_608);
        assert_eq!(get("maxPerStageUpdateAfterBindResources"), 196_608 * 2 + 8);
        assert_eq!(get("maxUpdateAfterBindDescriptorsInAllPools"), 196_608 * 2 + 24_000);
        // Without nullDescriptor one occupancy descriptor more counts, in both sums.
        let mut v = big();
        v.null_descriptor = false;
        let rows = limit_rows(&v);
        let get = |n: &str| rows.iter().find(|r| r.name == n).unwrap().needed;
        assert_eq!(get("maxPerStageUpdateAfterBindResources"), 196_608 * 2 + 1 + 8);
        assert_eq!(get("maxUpdateAfterBindDescriptorsInAllPools"), 196_608 * 2 + 1 + 24_000);
    }

    #[test]
    fn a_small_driver_fails_the_rows_it_is_short_of() {
        let mut v = big();
        v.sampled_per_stage = 500_000 / 4; // below 196,608
        v.workgroup_size = [1024, 1024, 32];
        v.standard_sample_locations = false;
        let bad: Vec<String> = limit_rows(&v).into_iter().filter(|r| !r.ok()).map(|r| r.name).collect();
        assert_eq!(
            bad,
            vec![
                "maxPerStageDescriptorUpdateAfterBindSampledImages",
                "maxComputeWorkGroupSize[2]",
                "standardSampleLocations"
            ]
        );
    }

    fn memory(types: &[vk::MemoryPropertyFlags]) -> vk::PhysicalDeviceMemoryProperties {
        let mut m = vk::PhysicalDeviceMemoryProperties::default();
        m.memory_type_count = types.len() as u32;
        for (i, t) in types.iter().enumerate() {
            m.memory_types[i].property_flags = *t;
        }
        m
    }

    #[test]
    fn a_unified_memory_phone_has_all_three_kinds() {
        use vk::MemoryPropertyFlags as F;
        let m = memory(&[F::DEVICE_LOCAL, F::DEVICE_LOCAL | F::HOST_VISIBLE | F::HOST_COHERENT | F::HOST_CACHED]);
        let rows = memory_rows(&m);
        assert_eq!(rows.iter().map(|r| r.first_type).collect::<Vec<_>>(), vec![Some(0), Some(1), Some(1)]);
    }

    #[test]
    fn a_discrete_gpu_without_a_device_local_host_visible_type_lacks_the_ring_kind() {
        use vk::MemoryPropertyFlags as F;
        let m = memory(&[F::DEVICE_LOCAL, F::HOST_VISIBLE | F::HOST_COHERENT | F::HOST_CACHED]);
        let rows = memory_rows(&m);
        assert_eq!(rows[2].first_type, None);
        assert_eq!(rows[1].first_type, Some(1));
    }

    #[test]
    fn the_last_line_names_what_is_missing() {
        let one = vec![("Mali".to_string(), vec!["a".to_string(), "b".to_string()])];
        assert_eq!(refused_line(&one), "asoft-gpu-host: floor: refused: a; b");
        let two = vec![("X".to_string(), vec!["a".to_string()]), ("Y".to_string(), vec!["b".to_string()])];
        assert_eq!(refused_line(&two), "asoft-gpu-host: floor: refused: [X] a | [Y] b");
    }

    #[test]
    fn the_generated_tables_hold_the_floors_required_features() {
        let required = ITEMS.iter().filter(|i| i.requirement == "required").count();
        assert_eq!(required, 57);
        // Every generated item reads a feature from a default (all-false) Features without panicking.
        let f = Features::default();
        assert!(ITEMS.iter().all(|i| !(i.read)(&f)));
        // A required item of each Vulkan structure the floor reads is there.
        for s in ["VkPhysicalDeviceFeatures", "VkPhysicalDeviceVulkan11Features", "VkPhysicalDeviceVulkan12Features", "VkPhysicalDeviceVulkan13Features", "VkPhysicalDeviceLineRasterizationFeaturesEXT"] {
            assert!(ITEMS.iter().any(|i| i.requirement == "required" && i.structure == s), "{s}");
        }
    }

    #[test]
    fn the_probe_answers_are_read_per_device() {
        let text = "noise\nasoft-probe\t0\tpass\nasoft-probe\t1\trefused\tVulkan 1.1.0, below 1.3\tshaderInt64\nasoft-probe\t7\tpass\n";
        let a = parse_probe(text, 3);
        assert_eq!(a[0], Small::Pass);
        assert_eq!(a[1], Small::Refused(vec!["Vulkan 1.1.0, below 1.3".to_string(), "shaderInt64".to_string()]));
        assert!(matches!(a[2], Small::Unknown(_)));
    }

    #[test]
    fn mali_drivers_get_their_notes() {
        assert!(driver_note(vk::DriverId::ARM_PROPRIETARY).unwrap().contains("0029"));
        assert!(driver_note(vk::DriverId::MESA_PANVK).unwrap().contains("PanVK"));
        assert!(driver_note(vk::DriverId::MESA_LLVMPIPE).is_none());
    }

    #[test]
    fn memory_flags_read_as_words() {
        use vk::MemoryPropertyFlags as F;
        assert_eq!(memory_flag_names(F::DEVICE_LOCAL | F::HOST_VISIBLE), "DEVICE_LOCAL | HOST_VISIBLE");
        assert_eq!(memory_flag_names(F::empty()), "(none)");
    }

    #[test]
    fn versions_print_as_major_minor_patch() {
        assert_eq!(version_string(vk::make_api_version(0, 1, 3, 284)), "1.3.284");
    }
}
