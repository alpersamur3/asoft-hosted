// SPDX-License-Identifier: MIT
//! Textures: rt's textures at the bridge's indices (given back through the retire gate), over buffers and surface planes, in
//! heaps, and views. Memoryless storage is a Private texture (rt builds none: Gap::MemorylessTexture). What rt keeps no
//! getter of (the options word, rotation, framebufferOnly, isDrawable, the purgeable state) the handle keeps.

use super::device::{device_of, DeviceRef, NmbDevice};
use super::memory::{next_root_key, purgeable, MemoryKey, NmbBuffer, NmbHeap};
use super::{boxed, e, get, get_mut, guard, raw, release, words, Options};
use metal2vulkan_runtime as rt;
use rt::{TextureSwizzle, TextureSwizzleChannels, TextureType, TextureUsage};
use std::ffi::c_void;
use std::sync::atomic::AtomicU64;
use std::sync::Arc;

#[repr(C)]
pub struct NmbTextureDescriptor {
    pub kind: u64,
    pub format: u64,
    pub width: u64,
    pub height: u64,
    pub depth: u64,
    pub levels: u64,
    pub samples: u64,
    pub array_length: u64,
    pub usage: u64,
    pub options: u64,
    pub rotation: u64,
    pub framebuffer_only: u64,
    pub is_drawable: u64,
}

pub struct NmbTexture {
    pub(crate) texture: rt::Texture,
    /// Underlying memory identity (`Root`, `Host`/IOSurface range, or `Block` range), inherited across views and over-buffer textures.
    pub(crate) key: MemoryKey,
    /// The Metal pixel format asked for (0: the texture's own): rt holds some of Apple's in another (`super::stored`), and
    /// `nmb_texture_describe` answers this one.
    asked: u64,
    pub(crate) device: DeviceRef,
    index: Option<u32>,
    options: u64,
    rotation: u64,
    framebuffer_only: bool,
    is_drawable: bool,
    purgeable: AtomicU64,
    /// A heap texture's heap and range, given back through the gate (automatic heaps).
    heap: Option<(Arc<super::memory::HeapInner>, Option<(u64, u64)>)>,
    /// Its RGB copy ([`NmbTexture::rgb`]) and the command buffer the copy was last made for.
    rgb: std::sync::Mutex<Option<(Box<NmbTexture>, u64)>>,
}

impl Drop for NmbTexture {
    fn drop(&mut self) {
        let d = device_of(self.device);
        if let Some(index) = self.index.take() {
            let indices = d.indices.clone();
            d.gate.after_retire(move || indices.give(rt::IndexClass::Texture, index));
        }
        if let Some((heap, Some(range))) = self.heap.take() {
            d.gate.after_retire(move || heap.free(range));
        }
    }
}

fn u32_of(v: u64, what: &str) -> Result<u32, String> {
    u32::try_from(v).map_err(|_| format!("{what} {v} is past 32 bits"))
}

fn swizzle_channels(swizzle: u32) -> Result<TextureSwizzleChannels, String> {
    if swizzle == 0 {
        return Ok(TextureSwizzleChannels::DEFAULT);
    }
    let ch = |shift: u32| raw::<TextureSwizzle>(((swizzle >> shift) & 0xff) as u64, "texture swizzle");
    Ok(TextureSwizzleChannels { red: ch(0)?, green: ch(8)?, blue: ch(16)?, alpha: ch(24)? })
}

fn descriptor(
    d: *const NmbTextureDescriptor,
    swizzle: u32,
) -> Result<(rt::TextureDescriptor, &'static NmbTextureDescriptor), String> {
    let d: &'static NmbTextureDescriptor = get(d)?;
    let mut out = rt::TextureDescriptor::new(
        raw::<TextureType>(d.kind, "texture type")?,
        super::pixel_format(d.format, "pixel format")?,
        u32_of(d.width, "width")?,
        u32_of(d.height.max(1), "height")?,
    );
    out.depth = u32_of(d.depth.max(1), "depth")?;
    out.mipmap_level_count = u32_of(d.levels.max(1), "levels")?;
    out.sample_count = u32_of(d.samples.max(1), "samples")?;
    out.array_length = u32_of(d.array_length.max(1), "array length")?;
    out.usage = raw::<TextureUsage>(d.usage, "texture usage")?;
    out.storage_mode = Options(d.options).storage_mode();
    out.swizzle = swizzle_channels(swizzle)?;
    Ok((out, d))
}

/// Whether a shader may reach a texture of `pf` and `usage`, matching `metal2vulkan_runtime`'s `reached`: read or write, a
/// colour render target (a fragment function reads it through its attachment; depth/stencil targets without read/write take no
/// index), or Unknown (0), which Metal expands to every usage including read/write.
fn reached(pf: rt::PixelFormat, usage: TextureUsage) -> bool {
    usage.as_raw() == 0
        || usage.intersects(TextureUsage::SHADER_READ | TextureUsage::SHADER_WRITE)
        || (usage.contains(TextureUsage::RENDER_TARGET) && !metal2vulkan::metal::format::is_depth_stencil(pf))
}

impl NmbTexture {
    fn new(
        texture: rt::Texture,
        d: &NmbDevice,
        index: Option<u32>,
        source: &NmbTextureDescriptor,
        key: MemoryKey,
    ) -> NmbTexture {
        NmbTexture {
            texture,
            key,
            asked: source.format,
            device: d as *const NmbDevice,
            index,
            options: source.options,
            rotation: source.rotation,
            framebuffer_only: source.framebuffer_only != 0,
            is_drawable: source.is_drawable != 0,
            purgeable: AtomicU64::new(2),
            heap: None,
            rgb: Default::default(),
        }
    }

    /// What a fragment function samples in place of a YCbCr texture held in two planes: its RGB copy, made by a small kernel in
    /// a command buffer of its own on `queue`, committed here and so ahead of the command buffer `seq` that is being encoded; once
    /// for each `seq`. Bound as it is, the texture has the runtime lower the drawing function again with the conversion at each of
    /// its reads: QuartzCore's render function grows from 0.8 to 1.3 MB of SPIR-V, no seed holds its pipeline, and the iPhone Duo's
    /// backboardd did not finish making it in 70 s (the screen stood still when Camera opened). `None`: any other texture.
    pub(crate) fn rgb(&self, queue: &rt::CommandQueue, seq: u64) -> Result<Option<rt::Texture>, String> {
        let from = self.texture.descriptor();
        let raw = from.pixel_format.as_raw() as u64;
        let Some(format) = copied_as(raw) else {
            return Ok(None);
        };
        if from.texture_type != TextureType::Type2D || from.mipmap_level_count != 1 {
            return Err(format!("format {raw} of type {:?}, {} levels", from.texture_type, from.mipmap_level_count));
        }
        let mut copy = self.rgb.lock().unwrap_or_else(|p| p.into_inner());
        if let Some((t, made)) = &*copy {
            if *made == seq {
                return Ok(Some(t.texture.clone()));
            }
        }
        let d = device_of(self.device);
        let to = match copy.take() {
            Some((t, _)) => t,
            None => {
                let mut desc = rt::TextureDescriptor::new(TextureType::Type2D, format, from.width, from.height);
                desc.usage = TextureUsage::SHADER_READ | TextureUsage::SHADER_WRITE;
                desc.storage_mode = rt::StorageMode::Private;
                let (t, index) = at_index(d, format, desc.usage, |i| d.device.new_texture(&desc, i))
                    .map_err(|w| format!("rgb copy: {w}"))?;
                let source = NmbTextureDescriptor {
                    kind: 0,
                    format: 0,
                    width: 0,
                    height: 0,
                    depth: 0,
                    levels: 0,
                    samples: 0,
                    array_length: 0,
                    usage: 0,
                    options: 0,
                    rotation: 0,
                    framebuffer_only: 0,
                    is_drawable: 0,
                };
                Box::new(NmbTexture::new(t, d, index, &source, next_root_key()))
            }
        };
        let pipeline = d.planes_to_rgb()?;
        super::command::convert(queue, self.device, pipeline, &self.texture, &to.texture, [from.width, from.height, 1])?;
        let texture = to.texture.clone();
        *copy = Some((to, seq));
        if first(raw) {
            super::device::note(&format!("{}x{} format {raw}: a fragment function samples its RGB copy", from.width, from.height));
        }
        Ok(Some(texture))
    }
}

/// The format of the RGB copy of a texture of the raw Metal format `raw`, one Metal holds in two planes (`NmbTexture::rgb`):
/// 8-bit YCbCr as it is read, anything wider, decoded from sRGB, of extended range or with an alpha plane in half floats.
/// `None`: a format of one plane.
pub(crate) fn copied_as(raw: u64) -> Option<rt::PixelFormat> {
    match raw {
        500 | 502 | 503 => Some(rt::PixelFormat::RGBA8Unorm),
        505..=510 | 520 | 522 | 523 | 525..=530 | 540..=548 | 550 | 551 | 564..=575 | 580..=585 | 591..=599 => {
            Some(rt::PixelFormat::RGBA16Float)
        }
        _ => None,
    }
}

/// What backboardd samples in place of a two-plane texture that got no RGB copy: one gray texel. The texture itself would have the
/// runtime make the drawing function's pipeline again at the draw, and the screen stands still for as long as that takes; a gray
/// layer does not stop the others. `None` in any other process, whose pictures (a photo) are to be right rather than soon.
pub(crate) fn flat(d: &NmbDevice) -> Option<rt::Texture> {
    static BACKBOARDD: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    let here = BACKBOARDD
        .get_or_init(|| std::env::current_exe().is_ok_and(|p| p.file_name().is_some_and(|n| n == "backboardd")));
    if !here {
        return None;
    }
    let make = || {
        let mut desc = rt::TextureDescriptor::new(TextureType::Type2D, rt::PixelFormat::RGBA8Unorm, 1, 1);
        desc.usage = TextureUsage::SHADER_READ;
        let (t, _) = at_index(d, desc.pixel_format, desc.usage, |i| d.device.new_texture(&desc, i))?;
        let texel = [128u8, 128, 128, 255];
        // SAFETY: `texel` holds the four bytes for as long as the call takes.
        let host = unsafe { rt::HostBytes::from_raw(texel.as_ptr(), 4) };
        t.replace_region(region(&[0u64, 0, 0, 1, 1, 1] as *const u64)?, 0, 0, host, 4, 4).map_err(e("replace region"))?;
        Ok::<_, String>(t)
    };
    d.flat.get_or_init(|| make().map_err(|why| super::device::note(&format!("no gray texel: {why}"))).ok()).clone()
}

/// Whether `raw`, a format or a reason, is asked about for the first time in the process: its line is written once.
pub(crate) fn first(raw: u64) -> bool {
    static SAID: std::sync::Mutex<Vec<u64>> = std::sync::Mutex::new(Vec::new());
    let mut said = SAID.lock().unwrap_or_else(|p| p.into_inner());
    let new = !said.contains(&raw);
    if new {
        said.push(raw);
    }
    new
}

/// Makes a texture at a new index where a shader may reach it; the index goes back where the make fails.
fn at_index(
    d: &NmbDevice,
    pf: rt::PixelFormat,
    usage: TextureUsage,
    make: impl FnOnce(Option<u32>) -> Result<rt::Texture, rt::Error>,
) -> Result<(rt::Texture, Option<u32>), String> {
    let index = if reached(pf, usage) {
        Some(d.indices.take(rt::IndexClass::Texture).ok_or("no texture index is free")?)
    } else {
        None
    };
    match make(index) {
        Ok(t) => Ok((t, index)),
        Err(why) => {
            if let Some(i) = index {
                d.indices.give(rt::IndexClass::Texture, i);
            }
            Err(format!("{why}"))
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_swizzle(
    device: *mut NmbDevice,
    descriptor_: *const NmbTextureDescriptor,
    swizzle: u32,
) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let d = get(device)?;
        let (desc, source) = descriptor(descriptor_, swizzle)?;
        let (t, index) = at_index(d, desc.pixel_format, desc.usage, |i| d.device.new_texture(&desc, i))
            .map_err(|w| format!("texture: {w}"))?;
        Ok(boxed(NmbTexture::new(t, d, index, source, next_root_key())))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new(device: *mut NmbDevice, descriptor_: *const NmbTextureDescriptor) -> *mut NmbTexture {
    nmb_texture_new_swizzle(device, descriptor_, 0)
}

fn over_buffer(
    buffer: *mut NmbBuffer,
    descriptor_: *const NmbTextureDescriptor,
    offset: u64,
    bytes_per_row: u64,
    swizzle: u32,
) -> Result<*mut NmbTexture, String> {
    let b = get(buffer)?;
    let d = device_of(b.device);
    let (desc, source) = descriptor(descriptor_, swizzle)?;
    let (t, index) =
        at_index(d, desc.pixel_format, desc.usage, |i| b.buffer.new_texture(&desc, i, offset, bytes_per_row))
            .map_err(|w| format!("texture over a buffer: {w}"))?;
    Ok(boxed(NmbTexture::new(t, d, index, source, b.key)))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_on_buffer_swizzle(
    buffer: *mut NmbBuffer,
    descriptor_: *const NmbTextureDescriptor,
    offset: u64,
    bytes_per_row: u64,
    _iosurface: bool,
    swizzle: u32,
) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || over_buffer(buffer, descriptor_, offset, bytes_per_row, swizzle))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_on_buffer(
    buffer: *mut NmbBuffer,
    descriptor_: *const NmbTextureDescriptor,
    offset: u64,
    bytes_per_row: u64,
    iosurface: bool,
) -> *mut NmbTexture {
    nmb_texture_new_on_buffer_swizzle(buffer, descriptor_, offset, bytes_per_row, iosurface, 0)
}

/// The range and matrix of the texture rt holds of `pf` over a surface whose OSType is `fourcc` (`Buffer::new_ycbcr_texture`),
/// for the formats rt holds as their planes (`metal2vulkan::metal::format::plane_formats`: `RGB8_420_2P` (540), `RGB8_444_2P`
/// (542), `YCBCR8_420_2P` (500, the camera's preview), `YCBCR8_444_2P` (503), `YCBCR10_420_2P` (505)) and for `RGB10A8_2P_XR10` (550), whose texture reads neither. The range
/// is the OSType's (`420v`/`444v`/`x420` video, `420f`/`444f`/`xf20` full); the surface's matrix is not passed down by the
/// frontend, so BT.601 (the reading of a surface with none). Every other two-plane format is not held as its planes by rt:
/// `None` (the old runtime's conversion of OneiOS patch 0011 has no counterpart on upstream's rt).
fn ycbcr_conversion(pf: rt::PixelFormat, fourcc: u32) -> Option<(rt::YCbCrRange, rt::YCbCrMatrix)> {
    use rt::PixelFormat as P;
    let os = fourcc.to_be_bytes();
    let (video, full): ([u8; 4], [u8; 4]) = match pf {
        P::RGB10A82PXR10 => return Some((rt::YCbCrRange::Video, rt::YCbCrMatrix::Bt601)),
        P::RGB84202P | P::YCBCR84202P => (*b"420v", *b"420f"),
        P::RGB84442P | P::YCBCR84442P => (*b"444v", *b"444f"),
        P::YCBCR104202P => (*b"x420", *b"xf20"),
        _ => return None,
    };
    let range = if os == full {
        rt::YCbCrRange::Full
    } else if os == video || matches!(pf, P::RGB84202P | P::RGB84442P) {
        rt::YCbCrRange::Video
    } else {
        // a converted format over a surface whose OSType names no range: left to the old behaviour (a plane's texture)
        return None;
    };
    Some((range, rt::YCbCrMatrix::Bt601))
}

/// `newTextureWithDescriptor:iosurface:plane:`: the two-plane formats rt holds as their planes (see [`ycbcr_conversion`]) are rt's
/// texture over both planes (`Buffer::new_ycbcr_texture`); single-plane views of a multi-plane surface (such as plane 0
/// `R8Unorm` / plane 1 `RG8Unorm` of NV12 video) go straight to `over_buffer`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_on_surface_swizzle(
    buffer: *mut NmbBuffer,
    descriptor_: *const NmbTextureDescriptor,
    offset: u64,
    bytes_per_row: u64,
    pixel_format: u32,
    _plane: u64,
    _width: u64,
    _height: u64,
    chroma_offset: u64,
    chroma_bytes_per_row: u64,
    swizzle: u32,
) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let asked = raw::<rt::PixelFormat>(get(descriptor_)?.format, "pixel format")?;
        if chroma_bytes_per_row != 0 {
            if let Some(conversion) = ycbcr_conversion(asked, pixel_format) {
                let b = get(buffer)?;
                let d = device_of(b.device);
                let (desc, source) = descriptor(descriptor_, swizzle)?;
                let planes = [(offset, bytes_per_row), (chroma_offset, chroma_bytes_per_row)];
                let (t, index) = at_index(d, desc.pixel_format, desc.usage, |i| {
                    b.buffer.new_ycbcr_texture(&desc, i, planes, conversion)
                })
                .map_err(|w| format!("ycbcr texture over a surface: {w}"))?;
                return Ok(boxed(NmbTexture::new(t, d, index, source, b.key)));
            }
        }
        over_buffer(buffer, descriptor_, offset, bytes_per_row, swizzle)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_on_surface(
    buffer: *mut NmbBuffer,
    descriptor_: *const NmbTextureDescriptor,
    offset: u64,
    bytes_per_row: u64,
    pixel_format: u32,
    plane: u64,
    width: u64,
    height: u64,
    chroma_offset: u64,
    chroma_bytes_per_row: u64,
) -> *mut NmbTexture {
    nmb_texture_new_on_surface_swizzle(
        buffer,
        descriptor_,
        offset,
        bytes_per_row,
        pixel_format,
        plane,
        width,
        height,
        chroma_offset,
        chroma_bytes_per_row,
        0,
    )
}

/// `newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:` (Apple SPI): as over a buffer, of one image.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_linear_swizzle(
    buffer: *mut NmbBuffer,
    descriptor_: *const NmbTextureDescriptor,
    offset: u64,
    bytes_per_row: u64,
    _bytes_per_image: u64,
    swizzle: u32,
) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || over_buffer(buffer, descriptor_, offset, bytes_per_row, swizzle))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_linear(
    buffer: *mut NmbBuffer,
    descriptor_: *const NmbTextureDescriptor,
    offset: u64,
    bytes_per_row: u64,
    bytes_per_image: u64,
) -> *mut NmbTexture {
    nmb_texture_new_linear_swizzle(buffer, descriptor_, offset, bytes_per_row, bytes_per_image, 0)
}

fn view(
    texture: *mut NmbTexture,
    format: u64,
    kind: Option<u64>,
    levels: *const u64,
    slices: *const u64,
    swizzle: Option<u32>,
) -> Result<*mut NmbTexture, String> {
    let t = get(texture)?;
    let d = device_of(t.device);
    let parent = t.texture.descriptor();
    let asked = format;
    let raw_fmt = raw::<rt::PixelFormat>(format, "pixel format")?;
    let format = super::stored(raw_fmt);
    let (kind, l, s) = match kind {
        None => {
            let slices = match parent.texture_type {
                TextureType::Cube | TextureType::CubeArray => parent.array_length * 6,
                _ => parent.array_length,
            };
            (parent.texture_type, 0..parent.mipmap_level_count, 0..slices)
        }
        Some(kind) => {
            let (l, s) = (words(levels, 2, "levels")?, words(slices, 2, "slices")?);
            let l = u32_of(l[0], "level")?..u32_of(l[0].checked_add(l[1]).ok_or("levels overflow")?, "level")?;
            let s = u32_of(s[0], "slice")?..u32_of(s[0].checked_add(s[1]).ok_or("slices overflow")?, "slice")?;
            (raw::<TextureType>(kind, "texture type")?, l, s)
        }
    };
    let swizzle_channels = swizzle.map(|w| {
        let channel =
            |shift: u32| raw::<TextureSwizzle>(((w >> shift) & 0xff) as u64, "texture swizzle").expect("a swizzle");
        TextureSwizzleChannels { red: channel(0), green: channel(8), blue: channel(16), alpha: channel(24) }
    });
    let (v, index) = at_index(d, format, parent.usage, |i| {
        match swizzle_channels {
            None => t.texture.new_texture_view(format, kind, l, s, i),
            Some(channels) => t.texture.new_texture_view_with_swizzle(format, kind, l, s, channels, i),
        }
    })
    .map_err(|w| format!("texture view: {w}"))?;
    let mut out = NmbTexture::new(
        v,
        d,
        index,
        &NmbTextureDescriptor {
            kind: 0,
            format: 0,
            width: 0,
            height: 0,
            depth: 0,
            levels: 0,
            samples: 0,
            array_length: 0,
            usage: 0,
            options: t.options,
            rotation: t.rotation,
            framebuffer_only: t.framebuffer_only as u64,
            is_drawable: 0,
        },
        t.key,
    );
    out.framebuffer_only = t.framebuffer_only;
    out.asked = asked;
    Ok(boxed(out))
}

/// A view of `texture`: of the whole texture as `format` where `whole`, else of `levels` and `slices` (start, count) as `format`
/// and `kind`.
#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_view(
    texture: *mut NmbTexture,
    format: u64,
    kind: u64,
    levels: *const u64,
    slices: *const u64,
    whole: bool,
) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || view(texture, format, (!whole).then_some(kind), levels, slices, None))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_new_view_swizzle(
    texture: *mut NmbTexture,
    format: u64,
    kind: u64,
    levels: *const u64,
    slices: *const u64,
    swizzle: u32,
) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        for shift in [0, 8, 16, 24] {
            raw::<TextureSwizzle>(((swizzle >> shift) & 0xff) as u64, "texture swizzle")?;
        }
        view(texture, format, Some(kind), levels, slices, Some(swizzle))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_set_purgeable_state(texture: *const NmbTexture, state: u64) -> u64 {
    guard(0, || Ok(purgeable(&get(texture)?.purgeable, state)))
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_release(texture: *mut NmbTexture) {
    release(texture)
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_describe(texture: *const NmbTexture, out: *mut NmbTextureDescriptor) {
    guard((), || {
        let t = get(texture)?;
        let d = t.texture.descriptor();
        let out = get_mut(out)?;
        *out = NmbTextureDescriptor {
            kind: d.texture_type.as_raw() as u64,
            format: if t.asked != 0 { t.asked } else { d.pixel_format.as_raw() as u64 },
            width: d.width as u64,
            height: d.height as u64,
            depth: d.depth as u64,
            levels: d.mipmap_level_count as u64,
            samples: d.sample_count as u64,
            array_length: d.array_length as u64,
            usage: d.usage.as_raw() as u64,
            options: t.options,
            rotation: t.rotation,
            framebuffer_only: t.framebuffer_only as u64,
            is_drawable: t.is_drawable as u64,
        };
        Ok(())
    })
}

fn region(r: *const u64) -> Result<rt::Region, String> {
    let r = words(r, 6, "region")?;
    Ok(rt::Region {
        origin: [u32_of(r[0], "x")?, u32_of(r[1], "y")?, u32_of(r[2], "z")?],
        size: [u32_of(r[3], "width")?, u32_of(r[4], "height")?, u32_of(r[5], "depth")?],
    })
}

/// For 1D `replaceRegion`/`getBytes` with `bytesPerRow == 0`, the frontend's `row * rows` length is 0; compute the exact
/// tightly packed `width * texel_bytes` span so 1D textures work without over-reading past the caller's buffer.
fn effective_length(t: &NmbTexture, r: &rt::Region, bytes_per_row: u64, length: u64) -> u64 {
    if length != 0 || bytes_per_row != 0 || r.size[1] > 1 || r.size[2] > 1 {
        return length;
    }
    let pf = t.texture.descriptor().pixel_format;
    let info = device_of(t.device).device.pixel_format_info(pf.as_raw() as u64);
    let texel = if info.flags & 0x400 == 0 {
        info.words[0]
    } else {
        0
    };
    u64::from(r.size[0]).saturating_mul(texel)
}

/// # Safety
/// `bytes` holds `length` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_texture_replace(
    texture: *mut NmbTexture,
    region_words: *const u64,
    level: u64,
    slice: u64,
    bytes: *const c_void,
    bytes_per_row: u64,
    bytes_per_image: u64,
    length: u64,
) -> bool {
    guard(false, || {
        if bytes.is_null() {
            return Err("null bytes".into());
        }
        let t = get(texture)?;
        let r = region(region_words)?;
        let len = effective_length(t, &r, bytes_per_row, length);
        // SAFETY: the caller's contract.
        let host = unsafe { rt::HostBytes::from_raw(bytes as *const u8, len as usize) };
        t.texture
            .replace_region(r, u32_of(level, "level")?, u32_of(slice, "slice")?, host, bytes_per_row, bytes_per_image)
            .map_err(e("replace region"))?;
        Ok(true)
    })
}

/// # Safety
/// `bytes` holds `length` writable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nmb_texture_get_bytes(
    texture: *const NmbTexture,
    bytes: *mut c_void,
    bytes_per_row: u64,
    bytes_per_image: u64,
    length: u64,
    region_words: *const u64,
    level: u64,
    slice: u64,
) -> bool {
    guard(false, || {
        if bytes.is_null() {
            return Err("null bytes".into());
        }
        let t = get(texture)?;
        let r = region(region_words)?;
        let len = effective_length(t, &r, bytes_per_row, length);
        // SAFETY: the caller's contract.
        let out = unsafe { std::slice::from_raw_parts_mut(bytes as *mut u8, len as usize) };
        t.texture
            .get_bytes(out, bytes_per_row, bytes_per_image, r, u32_of(level, "level")?, u32_of(slice, "slice")?)
            .map_err(e("get bytes"))?;
        Ok(true)
    })
}

/// A texture in the heap, placed as `nmb_heap_new_buffer` places a buffer (`u64::MAX`: the heap places it).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new_texture_swizzle(
    heap: *const NmbHeap,
    descriptor_: *const NmbTextureDescriptor,
    offset: u64,
    swizzle: u32,
) -> *mut NmbTexture {
    guard(std::ptr::null_mut(), || {
        let h = get(heap)?;
        let d = device_of(h.device);
        let (mut desc, source) = descriptor(descriptor_, swizzle)?;
        desc.storage_mode = Options(h.options).storage_mode();
        let (at, placed) = if offset == u64::MAX {
            let sa = d.device.heap_texture_size_and_align(&desc).map_err(e("heap texture size"))?;
            let size = sa.size.div_ceil(sa.align.max(1)) * sa.align.max(1);
            let at = h.inner.place(size, sa.align).ok_or("the heap has no room")?;
            (at, Some((at, size)))
        } else {
            (offset, None)
        };
        match at_index(d, desc.pixel_format, desc.usage, |i| d.device.new_heap_texture(&desc, i, h.inner.range(), at)) {
            Ok((t, index)) => {
                let end = placed.map_or(h.inner.size, |(_, size)| at.saturating_add(size));
                let key = MemoryKey::Block { block: h.inner.block.id.get() as u64, start: at, end };
                let mut out = NmbTexture::new(t, d, index, source, key);
                out.options = h.options;
                out.heap = Some((h.inner.clone(), placed));
                Ok(boxed(out))
            }
            Err(why) => {
                if let Some(range) = placed {
                    h.inner.free(range);
                }
                Err(format!("heap texture: {why}"))
            }
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_heap_new_texture(
    heap: *const NmbHeap,
    descriptor_: *const NmbTextureDescriptor,
    offset: u64,
) -> *mut NmbTexture {
    nmb_heap_new_texture_swizzle(heap, descriptor_, offset, 0)
}

/// `heapTextureSizeAndAlignWithDescriptor:`: the size rounded up to a multiple of the alignment, as Metal's answers are (a heap
/// sized as the sum of its textures' answers then holds them; NativeMetal 0017).
#[unsafe(no_mangle)]
pub extern "C" fn nmb_device_heap_texture_size_and_align(
    device: *const NmbDevice,
    descriptor_: *const NmbTextureDescriptor,
    out: *mut u64,
) -> bool {
    guard(false, || {
        let (desc, _) = descriptor(descriptor_, 0)?;
        let sa = get(device)?.device.heap_texture_size_and_align(&desc).map_err(e("heap texture size"))?;
        let align = sa.align.max(1);
        let out = words(out as *const u64, 2, "answer")?.as_ptr() as *mut u64;
        // SAFETY: the header's two words.
        unsafe { (*out, *out.add(1)) = (sa.size.div_ceil(align) * align, align) };
        Ok(true)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nmb_texture_resource_id(texture: *const NmbTexture) -> u64 {
    guard(0, || Ok(get(texture)?.texture.gpu_resource_id().to_bits()))
}

#[cfg(test)]
mod tests {
    use super::reached;
    use metal2vulkan_runtime::{PixelFormat as P, TextureUsage as U};

    #[test]
    fn depth_stencil_render_target_is_not_reached() {
        assert!(!reached(P::Depth32FloatStencil8, U::RENDER_TARGET));
        assert!(!reached(P::Depth16Unorm, U::RENDER_TARGET));
        assert!(!reached(P::Depth32Float, U::RENDER_TARGET));
        assert!(!reached(P::Stencil8, U::RENDER_TARGET));
        assert!(reached(P::Depth32FloatStencil8, U::RENDER_TARGET | U::SHADER_READ));
        assert!(reached(P::Depth32FloatStencil8, U::empty()));
        assert!(reached(P::BGRA8Unorm, U::RENDER_TARGET));
    }
}
