//! The edits for a foldable's inner panel (iPhone Duo, iOS 27.3): a second NativeLegacyDisplay over virtio-gpu scanout 1.
//! Applied to the iOS 27 texts after every list of staged/display.rs. Without /product/display1 in the device tree no such
//! object is made (OneiOSDisplay.cpp asoft_inner_display_create), and the panel's own object behaves as before.

/// NativeLegacyDisplay.cpp, after GPU_WAIT.
pub const INNER: &[(&str, &str)] = &[
    ("extern \"C\" void asoft_vsync_stop(void);\n", r#"extern "C" void asoft_vsync_stop(IOService *owner);
// A foldable's inner panel (staged/fold_display.rs INNER): scanout 1 of the virtio display (DroidVMVirtioGpuDisplay.cpp).
extern "C" bool asoft_inner_gpu_offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
extern "C" void asoft_inner_gpu_dirty(void);
"#),
    ("extern \"C\" bool asoft_frameinfo_change(uint32_t type,", "extern \"C\" bool asoft_frameinfo_change(uint32_t panel,uint32_t type,"),
    ("extern \"C\" bool asoft_frameinfo_client(void *node,", "extern \"C\" bool asoft_frameinfo_client(uint32_t panel,void *node,"),
    ("extern \"C\" void asoft_frameinfo_retired(uint32_t swap,", "extern \"C\" void asoft_frameinfo_retired(uint32_t panel,uint32_t swap,"),
    ("    bool primary=false;\n", r#"    bool primary=false;
    // A foldable's inner panel: the object's video is its own buffer, not the boot console's (no initializers: see validatedAt).
    bool inner;
    uint32_t innerWidth,innerHeight;
    uint64_t innerBase;
    int consoleVideo(PE_Video *video) {
        if(!inner)return PE_current_console(video);
        bzero(video,sizeof(*video));
        video->v_baseAddr=innerBase;video->v_rowBytes=(unsigned long)innerWidth*4;video->v_width=innerWidth;video->v_height=innerHeight;
        video->v_depth=32;return 0;
    }
"#),
    ("public:\n    // Called by the GPU client's completion (any thread)", r#"public:
    void makeInner(uint64_t base,uint32_t width,uint32_t height) {inner=true;innerBase=base;innerWidth=width;innerHeight=height;}
#if defined(NATIVE_LEGACY_FRAMEBUFFER_ID)
    // The family's framebuffer id (the constant 17), which its request_power_change line names: the inner panel's is 18, so the
    // host knows which of the two panels iOS switches (xnuhost fold.c).
    uint32_t framebufferId() override {return inner?18:IOMobileFramebufferLegacy::framebufferId();}
#endif
    // Called by the GPU client's completion (any thread)"#),
    ("        asoft_vsync_stop();\n", "        asoft_vsync_stop(this);\n"),
    ("IOService::registerService(options);native_legacy_registration_observed(this);", "IOService::registerService(options);if(!inner)native_legacy_registration_observed(this);"),
    ("    bool isMainDisplay() override {return primary;}\n", "    bool isMainDisplay() override {return primary && !inner;}\n"),
    ("            if(PE_current_console(&blank) ||", "            if(consoleVideo(&blank) ||"),
    ("            native_legacy_frame_observed(1,0,0,0,0,0);\n", "            if(inner)asoft_inner_gpu_dirty();else native_legacy_frame_observed(1,0,0,0,0,0);\n"),
    ("           PE_current_console(&video) || video.v_baseAddr!=bootMapping", "           consoleVideo(&video) || video.v_baseAddr!=bootMapping"),
    ("if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {",
     "if(!gpuBypass && (inner?asoft_inner_gpu_offer:native_legacy_gpu_offer)(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {"),
    ("            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;\n",
     "            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;if(inner)asoft_inner_gpu_dirty();\n"),
    ("        if(scanBudget) {\n", "        if(scanBudget && !inner) {\n"),
    ("native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}\n        OSSafeReleaseNULL(source);transferred=true;\n",
     "native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}\n        OSSafeReleaseNULL(source);transferred=true;if(inner)asoft_inner_gpu_dirty();\n"),
    ("            asoft_frameinfo_retired(swap,requested);\n", "            asoft_frameinfo_retired(inner,swap,requested);\n"),
    ("if(asoft_frameinfo_change(type,node,mask,&status))", "if(asoft_frameinfo_change(inner,type,node,mask,&status))"),
    ("if(asoft_frameinfo_client(node,enable))return;", "if(asoft_frameinfo_client(inner,node,enable))return;"),
    ("        if(!provider || PE_current_console(&video) ||", "        if(!provider || consoleVideo(&video) ||"),
    ("primary=video.v_display==1;\n                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);",
     "primary=inner || video.v_display==1;\n                valid=inner || native_legacy_gop_mapping_observed(this,bootMapping,width,height);"),
    ("IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}", r#"IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}
extern "C" IOService *asoft_inner_display_allocate(uint64_t base,uint32_t width,uint32_t height) {
    NativeLegacyDisplay *display=new NativeLegacyDisplay;
    if(display)display->makeInner(base,width,height);
    return display;
}"#),
];

/// DroidVMVirtioGpuDisplay.cpp, after SCANOUT: frames of either scanout through the one worker, in turn.
pub const INNER_SCANOUT: &[(&str, &str)] = &[
    ("uint64_t work, holds; int pid; uint32_t format; };", "uint64_t work, holds; int pid; uint32_t format, scanout; };"),
    ("Resource resources[32], boot;\n", "Resource resources[32], boot, innerBoot;     // innerBoot: a foldable's inner panel's own buffer, made when it is first drawn\n"),
    ("Frame pending;\nbool started,", r#"Frame pending, pendingInner;   // scanout 0's next frame, and a foldable's inner panel's (scanout 1)
IOBufferMemoryDescriptor *innerBuffer;
uint32_t innerWidth, innerHeight;
bool innerDirty, innerLast;    // innerLast: the frame taken last was the inner panel's
bool started,"#),
    ("uint32_t activeResource;\n", "uint32_t activeResource, activeInner;\n"),
    ("IOReturn present(Resource &r, Posted *posted = nullptr) {\n    IOReturn status;\n",
     "IOReturn present(Resource &r, Posted *posted = nullptr, uint32_t scanoutId = 0) {\n    IOReturn status;\n    uint32_t &active = scanoutId ? activeInner : activeResource;\n"),
    ("        posted->count = 0;\n        if (activeResource != r.id) {", "        posted->count = 0;\n        if (active != r.id) {"),
    ("0, r.id, r.width, r.height, r.format ? r.format : 2u, 0, {uint32_t(r.stride)}, {}};\n            status = DroidVMVirtioGpu::post(&scanout",
     "scanoutId, r.id, r.width, r.height, r.format ? r.format : 2u, 0, {uint32_t(r.stride)}, {}};\n            status = DroidVMVirtioGpu::post(&scanout"),
    ("            posted->count++;\n            activeResource = r.id;\n", "            posted->count++;\n            active = r.id;\n"),
    ("    }\n    if (activeResource != r.id) {", "    }\n    if (active != r.id) {"),
    ("0, r.id, r.width, r.height, r.format ? r.format : 2u, 0, {uint32_t(r.stride)}, {}};\n            status = send(scanout);",
     "scanoutId, r.id, r.width, r.height, r.format ? r.format : 2u, 0, {uint32_t(r.stride)}, {}};\n            status = send(scanout);"),
    ("scanout = {{0x103, 0, 0, 0, 0, {}}, {0, 0, r.width, r.height}, 0, r.id};", "scanout = {{0x103, 0, 0, 0, 0, {}}, {0, 0, r.width, r.height}, scanoutId, r.id};"),
    ("        if (status) return status;\n        activeResource = r.id;\n", "        if (status) return status;\n        active = r.id;\n"),
    ("if (r.id != activeResource && (", "if (r.id != activeResource && r.id != activeInner && ("),
    ("        Frame frame = pending; pending = {};\n", r#"        const bool innerTurn = pendingInner.memory && (!pending.memory || !innerLast);
        Frame &next = innerTurn ? pendingInner : pending;
        Frame frame = next; next = {};
        if (frame.memory) innerLast = innerTurn;
        const bool showInner = innerDirty && !frame.memory;
        if (showInner) innerDirty = false;
"#),
    ("present(*r, droidvm_virtio_present_pipeline ? &posted : nullptr) :", "present(*r, droidvm_virtio_present_pipeline ? &posted : nullptr, frame.scanout) :"),
    ("        // Until the next frame is offered (offer() wakes this),", r#"        // The inner panel's own buffer: a blank swap, or a frame the CPU copied into it.
        if (showInner && ready() && innerBuffer) {
            if (!innerBoot.memory) create(innerBoot, innerBuffer, uint64_t(innerWidth) * 4, innerWidth, innerHeight);
            status = innerBoot.usable ? present(innerBoot, nullptr, 1) : kIOReturnNoMemory;
            droidvm_virtio_display_last_status = status;
        }
        // Until the next frame is offered (offer() wakes this),"#),
    ("if (!pending.memory && !bootDirty && !inFlight) {", "if (!pending.memory && !pendingInner.memory && !bootDirty && !innerDirty && !inFlight) {"),
    ("uint32_t width, uint32_t height, uint32_t format) {\n    if (droidvm_virtio_display_state != 2",
     "uint32_t width, uint32_t height, uint32_t format,\n                               uint32_t scanout = 0) {\n    if (droidvm_virtio_display_state != 2"),
    ("    if (lastOfferUs) {\n", "    if (lastOfferUs && !scanout) {\n"),
    ("    lastOfferUs = now;\n    bool accepted = !pending.memory;\n", "    if (!scanout) lastOfferUs = now;\n    Frame &slot = scanout ? pendingInner : pending;\n    bool accepted = !slot.memory;\n"),
    ("        pending = {service, memory, stride, width, height, droidvm_virtgpu_submitted(), droidvm_virtgpu_holds(), pid, format};\n",
     "        slot = {service, memory, stride, width, height, droidvm_virtgpu_submitted(), droidvm_virtgpu_holds(), pid, format, scanout};\n"),
    ("extern \"C\" void droidvm_virtio_gpu_boot_dirty(void) {\n", r#"// A foldable's inner panel, scanout 1 (NativeLegacyDisplay.cpp's inner object). format as native_legacy_gpu_offer's: 1 BGRX,
// 2 linear and 3 encoded half floats.
extern "C" bool asoft_display_half_scanout(void);
extern "C" bool asoft_inner_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format) {
    if (format == 1) return asoft_virtio_offer(display, memory, stride, width, height, 2, 1);
    return (format == 2 || format == 3) && asoft_display_half_scanout() && (droidvm_virtio_display_blob || asoft_display_half_2d()) &&
           asoft_virtio_offer(display, memory, stride, width, height, format == 3 ? ASOFT_SCANOUT_RGHA : ASOFT_SCANOUT_RGHL, 1);
}
extern "C" void asoft_inner_gpu_dirty(void) {
    if (!frameLock) return;
    IOLockLock(frameLock); innerDirty = true; IOLockWakeup(frameLock, &pending, true); IOLockUnlock(frameLock);
}
// The size of scanout 1 as the host says it (GET_DISPLAY_INFO); false: it has none.
extern "C" bool asoft_inner_gpu_mode(uint32_t *width, uint32_t *height) {
    if (!DroidVMVirtioGpu::start()) return false;
    struct { Header h; } cmd = {{0x100, 0, 0, 0, 0, {}}};
    struct { Header h; uint32_t modes[16][6]; } reply = {};
    if (command(&cmd, sizeof cmd, nullptr, 0, &reply, sizeof reply) || reply.h.type != 0x1101 || !reply.modes[1][4]) return false;
    *width = reply.modes[1][2]; *height = reply.modes[1][3];
    return *width && *height;
}
extern "C" void asoft_inner_gpu_start(IOBufferMemoryDescriptor *buffer, uint32_t width, uint32_t height) {
    if (!frameLock) return;
    IOLockLock(frameLock); innerBuffer = buffer; innerWidth = width; innerHeight = height; IOLockUnlock(frameLock);
}
extern "C" void droidvm_virtio_gpu_boot_dirty(void) {
"#),
];
