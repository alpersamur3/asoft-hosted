# a7gl: OpenGL ES 1/2/3 for iOS 7 (hosted XNU guest)

Mesa's GL state tracker with the zink gallium driver on the in-guest Turnip, and softpipe as the CPU fallback, behind
the C API of `a7gl.h`. No EGL, no window system, no LLVM, no generated code at run time.

## Build

    userland/gl7/build.sh all       # mesa checkout, host build, host tests, iOS 7 build and checks
    userland/gl7/build.sh ios       # only the iOS 7 archive, trial dylib and checks
    userland/gl7/build.sh link      # redo archive + trial link from an existing iOS build

Products in `/root/ios7/gl` (`GL7`):

| path | what |
|---|---|
| `mesa/` | `git clone --shared` of the Turnip build's Mesa tree, its patches as a base commit, then `patches/` |
| `out/liba7gl.a` | everything, 887 objects; link it with `-force_load` |
| `out/liba7gl.dylib`, `out/liba7gl.stripped.dylib` | trial link exporting only `_a7gl_*` |
| `out/check.txt` | output of `tools/check-dylib.py` |
| `tbd/` | link stubs made from the iOS 7.1.2 dyld cache (`tools/ios7-tbds.py`) |
| `host/` | Linux build, `test_quad` |

Linking the archive (what the trial link does):

    tools/a7-clang++ --target=arm64-apple-ios7.0 -isysroot $IOS_SDK -dynamiclib ... \
        -Wl,-force_load,liba7gl.a -Wl,-exported_symbol,'_a7gl_*' -Wl,-dead_strip -framework IOKit -lz

A consumer also needs libc++ (iOS 7's `libc++.1.dylib`): use the `++` wrapper or add `-lc++`.

## State of `/root/ios7/gl` (2026-12-22, disk cleanup)

D: was nearly full, so `mesa/`, `host/` and `ios/` were deleted (all rebuilt by `build.sh all`; `build.sh link` needs
`ios/`). Kept: `out/liba7gl.a` (32,441,840 bytes), `include/` (GLES headers and `a7gl.h`), `tbd/`, `obj/`, test logs.

That archive is from a from-scratch rebuild that was stopped before its trial link: **this exact file has not been
linked or checked**. The link and the checks below are of the previous build of the same sources (one comment in
`a7gl.c` differs), whose archive was 32,442,760 bytes. No dylib is on disk. To check the kept archive:

    cd userland/gl7
    tools/a7-clang++ --target=arm64-apple-ios7.0 -isysroot $IOS_SDK -dynamiclib -install_name /usr/lib/liba7gl.dylib \
        -Wl,-force_load,/root/ios7/gl/out/liba7gl.a -Wl,-exported_symbol,'_a7gl_*' -Wl,-dead_strip \
        -framework IOKit -lz -o /root/ios7/gl/out/liba7gl.dylib
    python3 tools/check-dylib.py /root/ios7/cache /root/ios7/gl/out/liba7gl.dylib

Checker output of that previous build (on the stripped dylib):

    ok    arm64, subtype 0 (no pointer authentication); a dylib
    load commands: LC_DYLD_INFO_ONLY, LC_VERSION_MIN_IPHONEOS
    ok    LC_VERSION_MIN_IPHONEOS 7.0; no LC_BUILD_VERSION; LC_DYLD_INFO binding; no chained fixups, no export trie
    ok    no thread-local variable sections; segments 16 KiB aligned; no writable and executable segment
    ok    dependencies in the cache: IOKit, libz.1.dylib, libc++.1.dylib, libSystem.B.dylib
    undefined symbols: 247, from IOKit 8, libz.1.dylib 5, libc++.1.dylib 38, libSystem.B.dylib 196
    ok    every undefined symbol is exported by its iOS 7 library
    ok    every weak import exists on iOS 7 (_pthread_mutexattr_destroy _pthread_mutexattr_init _pthread_mutexattr_settype)
    ok    exports only _a7gl_* (9 symbols)
    static initialisers: 2
    0 failures

The rebased-pointer check (no rebased pointer outside the image or holding 0) passed in the run on the unstripped
dylib.

## Sizes (measured)

| file | bytes |
|---|---|
| `liba7gl.a` | 32,442,760 (kept copy: 32,441,840) |
| `liba7gl.dylib` | 21,443,560 |
| `liba7gl.stripped.dylib` (`strip -x`) | 19,786,616 |

## What the iOS build does differently

- Compiled as `arm64-apple-ios8.0` and linked as 7.0: clang refuses `thread_local` below iOS 8 even with
  `-femulated-tls`. The link is only against what iOS 7.1.2 exports, and `tools/archive.py` writes 7.0 into the
  objects' `LC_VERSION_MIN_IPHONEOS`.
- SDK headers are MacOSX27.2's; libc++ says "the selected platform is no longer supported by libc++" (a warning).
- `compat/a7_compat.c`: `__emutls_get_address`, `clock_gettime`, `dispatch_activate`, `_os_log_internal`,
  `open_memstream`, `fmemopen`, `kIOMainPortDefault`. `compat/a7_shared_mutex.cpp`: `std::shared_mutex`'s
  out-of-line members.
- libc++ is iOS 7's own `libc++.1.dylib` (no static libc++: there are no libc++ sources on the machine). The checker
  compares every imported symbol with that library's export trie.
- Turnip is linked in; zink calls `vk_icdGetInstanceProcAddr` directly (no loader, no dlopen, no MoltenVK).
- The 5,597 Vulkan entrypoints Turnip only references weakly are defined as absolute zero (NULL). The checker verifies
  that no rebased pointer holds 0 or leaves the image; no code relocation refers to them (checked once by hand with
  `llvm-objdump -r`, not by the script).
- Turnip's memory-pressure source is compiled out (iOS 8 API): its freed-buffer cache is emptied only when an
  allocation fails.

Mesa changes are in `patches/` (library target; zink static Vulkan and `zink_resource_from_user_memory_stride`;
Turnip without WSI frameworks).

## API notes for the shim

- Surfaceless: draw into FBOs. A new context has viewport and scissor 0x0.
- An ES2 context is an ES 3.x context to Mesa (`GL_VERSION` says 3.1 on the host drivers): answer `glGetString`
  yourself if apps must see 2.0.
- `a7gl_bind_surface_*` use `OES_EGL_image` internally; the context must be current; they return -1 when the memory
  cannot be used in place. GPU: `base + offset` and `bytes_per_row` multiples of 64. There is no copying fallback.
- Row 0 of GL is the first row of the surface (no flip).
- CPU writes to a sampled surface: bind it again (softpipe caches texels).
- `BGRA` surfaces and uploads work with internal format `GL_RGBA` and `GL_BGRA_EXT`.

## Extensions iOS 7 relies on

Measured on the Linux host with `test/test_quad` (softpipe, and zink on lavapipe). Turnip itself has not been run.

| extension | softpipe ES1 / ES2,3 | zink(lavapipe) ES1 / ES2,3 | what the shim does |
|---|---|---|---|
| `EXT_texture_format_BGRA8888` | yes / yes | yes / yes | advertise also as `APPLE_texture_format_BGRA8888` (uploads with internal `GL_RGBA` work) |
| `EXT_read_format_bgra` | yes / yes | yes / yes | - |
| `APPLE_texture_max_level` | yes / yes | yes / yes | - |
| `APPLE_sync` (`glFenceSyncAPPLE`, ...) | yes / yes | yes / yes | - |
| `EXT_discard_framebuffer` | yes / yes | yes / yes | - |
| `OES_rgb8_rgba8` | yes / yes | yes / yes | - |
| `EXT_sRGB` | no / yes | no / yes | ES1: none |
| `EXT_shader_framebuffer_fetch` (`gl_LastFragData`) | no / no | no / no | see below |
| `APPLE_framebuffer_multisample` | no / no | no / no | emulate: ES2/3 `glRenderbufferStorageMultisample` + `glBlitFramebuffer` |
| `EXT_multisampled_render_to_texture` | no / no | no / yes | - |
| `APPLE_rgb_422`, `APPLE_row_bytes`, `EXT_debug_marker` | no / no | no / no | emulate or do not advertise |

- **Framebuffer fetch**: neither host driver has it (the `gl_LastFragData` program does not compile). From the
  source, zink enables the coherent extension when the Vulkan driver has `KHR_dynamic_rendering_local_read` and
  `EXT_rasterization_order_attachment_access`, both of which Turnip lists, so it is expected on the GPU. Not tested.
  softpipe has no fetch at all and the shim cannot emulate it from outside the shader.
- **Multisampling**: softpipe has none (`glRenderbufferStorageMultisample` with 4 samples gives
  `GL_INVALID_OPERATION`; use 0 samples, the blit then works). zink/lavapipe: 4x storage and resolve into a surface
  work in ES2/3. ES1 contexts: neither the multisample storage nor the blit works through Mesa.
- Also present in ES2/3 on both: `OES_mapbuffer`, `OES_vertex_array_object`, `OES_depth24`,
  `OES_packed_depth_stencil`, `OES_standard_derivatives`, `EXT_texture_rg`, `EXT_texture_storage`,
  `EXT_shadow_samplers`, `EXT_occlusion_query_boolean`, `EXT_debug_label`, float/half-float textures.

## Tested

- Host, softpipe: 410 checks, 0 failures (GLSL ES 1.00 textured quads into `BGRA` renderbuffer and texture targets
  with padded rows and a plane offset; sampling of every fourcc; BGRA uploads; ES1 fixed function; shared context;
  multisample resolve; the extension calls).
- Host, zink on lavapipe: 368 checks, 0 failures (same, without the padded-row sampling cases).
- iOS 7: compile, archive, trial link and static checks only.

## Not tested / open

- Nothing has run on iOS 7 or on Turnip: not dyld loading, not the IOKit path, not GPU rendering.
- The explicit-row-pitch import (`VK_EXT_image_drm_format_modifier`, linear) that Turnip would use has not run:
  lavapipe lacks the extension, so the host takes the plain linear path, which only accepts the driver's own pitch.
- No multi-threaded use was tested. zink and Mesa start threads of their own when there is more than one CPU.
- Turnip's KMD calls 8 IOKit functions; the checker confirms iOS 7 exports them, not that the guest's GPU service
  behaves as on iOS 16.
- The shader cache is disabled: every process compiles its shaders.
- `ASOFT7_GL=soft|gpu` (environment, or `ASOFT7_GL=...` in the boot-args) is read once in `a7gl_init`; only the
  environment form was run.
