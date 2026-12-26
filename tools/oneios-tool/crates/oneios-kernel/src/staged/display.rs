// From build-oneios-display.py (STAGED), written out by a helper of the port and kept by hand since.
/// The probe's lines that change. Each anchor must be there exactly once.
pub const DISPLAY: &[(&str, &str)] = &[
    ("#include \"DroidVMVirtioGpu.h\"\n",
     concat!("#include \"DroidVMVirtioGpu.h\"\n",
             "extern \"C\" bool oneios_display_parent_bound(void);\n",
             "extern \"C\" void oneios_display_parent_slide(void);\n",
             "extern \"C\" void oneios_display_client_seen(IOReturn,int,uint32_t,IOUserClient *);\n",
             "extern \"C\" void oneios_display_frame_seen(unsigned,uint64_t,uint64_t);\n",
             "extern \"C\" void oneios_display_swap_seen(bool,unsigned,const void *);\n",
             "extern \"C\" bool oneios_display_wide(void);\n",
             "extern \"C\" bool oneios_virtio_gpu_offer_format(void *,IOMemoryDescriptor *,uint64_t,uint32_t,uint32_t,uint32_t);\n")),
    // the bindings are for one kernel collection: nothing is registered under another class
    ("    native_legacy_stage=1;void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);\n",
     concat!("    native_legacy_stage=1;if(!oneios_display_parent_bound()){native_legacy_display_checkpoint();return;}\n",
             "    void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);\n")),
    // the superclass link is the parent's link address until it is slid (OneiOSDisplay.cpp)
    ("native_legacy_display_static_init();native_gop_presenter_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);",
     "native_legacy_display_static_init();native_gop_presenter_static_init();oneios_display_parent_slide();native_legacy_meta_status=OSMetaClass::postModLoad(handle);"),
    // the log: who opened the framebuffer, the first swaps (and each surface format the compositor swaps), the first frames
    ("    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;\n",
     concat!("    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;\n",
             "    oneios_display_client_seen(status,native_legacy_client_pid,native_legacy_client_type,client);\n")),
    ("    if(kind<2)droidvm_virtio_gpu_boot_dirty();\n",
     concat!("    if(kind<2)droidvm_virtio_gpu_boot_dirty();\n",
             "    oneios_display_frame_seen(kind,maxx,maxy);\n")),
    ("    if(accepted)native_legacy_swap_stage(0);\n",
     concat!("    if(accepted)native_legacy_swap_stage(0);\n",
             "    oneios_display_swap_seen(accepted,reason,surface);\n")),
    // a half-float frame (NGP_RGBA16F_LINEAR, iOS's 'RGhA') goes to the virtio scanout as it is when xnuhost keeps half
    // floats (oneios-display-wide=1, display-format=rgba16f), instead of the CPU's conversion to 8 bits
    ("    offeredToVirtioDisplay=format==1 && droidvm_virtio_gpu_offer(display,memory,stride,width,height);\n",
     concat!("    offeredToVirtioDisplay=(format==1 || (format==2 && oneios_display_wide())) &&\n",
             "        oneios_virtio_gpu_offer_format(display,memory,stride,width,height,format);\n")),
];

/// The virtio scanout client's lines that change (DroidVMVirtioGpuDisplay.cpp): a resource and a frame carry their
/// scanout format, so that a half-float surface is created and scanned out as xnuhost's 'RGhA'
/// (runtime/xnuhost/include/xnuhost/pixels.h, XH_VIRTIO_GPU_FORMAT_RGBA16F) with 8 bytes a pixel, and every other one
/// as before (B8G8R8X8, format 2). Each anchor must be there exactly once.
pub const SCANOUT: &[(&str, &str)] = &[
    ("    uint32_t width, height, id;\n    bool prepared, usable;\n};\n",
     concat!("    uint32_t width, height, id;\n    bool prepared, usable;\n",
             "    uint32_t format;   // OneiOS: 0 B,G,R,X; OneiOSHalf: half floats (oneios-display-wide=1)\n",
             "};\n")),
    ("struct Frame { IOService *display; IOMemoryDescriptor *memory; uint64_t stride; uint32_t width, height; uint64_t work, holds; int pid; };\n",
     concat!("struct Frame { IOService *display; IOMemoryDescriptor *memory; uint64_t stride; uint32_t width, height; uint64_t work, holds; int pid;\n",
             "               uint32_t format; };\n",
             "// OneiOS: xnuhost's scanout format for half floats, IOSurface's 'RGhA' (virtio-gpu has none of its own).\n",
             "constexpr uint32_t OneiOSHalf = 0x52476841;\n",
             "uint32_t scanoutFormat(const Resource &r) { return r.format == OneiOSHalf ? OneiOSHalf : 2; }\n",
             "uint64_t scanoutBpp(const Resource &r) { return r.format == OneiOSHalf ? 8 : 4; }\n")),
    ("r.id, 2, uint32_t(stride / 4), height};\n",
     "r.id, scanoutFormat(r), uint32_t(stride / scanoutBpp(r)), height};\n"),
    (concat!("r.width, r.height, 2, 0, {uint32_t(r.stride)}, {}};\n",
             "            status = DroidVMVirtioGpu::post(&scanout,"),
     concat!("r.width, r.height, scanoutFormat(r), 0, {uint32_t(r.stride)}, {}};\n",
             "            status = DroidVMVirtioGpu::post(&scanout,")),
    (concat!("r.width, r.height, 2, 0, {uint32_t(r.stride)}, {}};\n",
             "            status = send(scanout);\n"),
     concat!("r.width, r.height, scanoutFormat(r), 0, {uint32_t(r.stride)}, {}};\n",
             "            status = send(scanout);\n")),
    ("        r.width == frame.width && r.height == frame.height) { r.used = ++useClock; return &r; }\n",
     "        r.width == frame.width && r.height == frame.height && r.format == frame.format) { r.used = ++useClock; return &r; }\n"),
    ("    IOReturn status = create(*slot, frame.memory, frame.stride, frame.width, frame.height, true);\n",
     concat!("    slot->format = frame.format;\n",
             "    IOReturn status = create(*slot, frame.memory, frame.stride, frame.width, frame.height, true);\n")),
    ("extern \"C\" bool droidvm_virtio_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height) {\n",
     concat!("static bool oneiosOffer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format);\n",
             "extern \"C\" bool droidvm_virtio_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height) {\n",
             "    return oneiosOffer(display, memory, stride, width, height, 1);\n",
             "}\n",
             "// OneiOS: the offer with the frame's NGP format (1 B,G,R,X; 2 half floats of linear light, LegacyDisplayProbe.cpp).\n",
             "extern \"C\" bool oneios_virtio_gpu_offer_format(void *, IOMemoryDescriptor *, uint64_t, uint32_t, uint32_t, uint32_t);\n",
             "extern \"C\" bool oneios_virtio_gpu_offer_format(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width,\n",
             "                                                uint32_t height, uint32_t format) {\n",
             "    return (format == 1 || format == 2) && oneiosOffer(display, memory, stride, width, height, format);\n",
             "}\n",
             "static bool oneiosOffer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format) {\n")),
    ("        pending = {service, memory, stride, width, height, droidvm_virtgpu_submitted(), droidvm_virtgpu_holds(), pid};\n",
     concat!("        pending = {service, memory, stride, width, height, droidvm_virtgpu_submitted(), droidvm_virtgpu_holds(), pid,\n",
             "                   format == 2 ? OneiOSHalf : 0};\n")),
    // OneiOS (2026-11-28, v0.1.47 S24 Ultra live boot): with droidvm_virtio_complete_on_post=0 and
    // droidvm_virtio_present_pipeline=1, sleeping here while a posted swap is still inFlight deadlocks IOMFB's
    // swap_wait_gated for 5 s ("CommandWake didn't happen even after 5 seconds") because land() at the top of the
    // loop never runs to retire the swap until another frame is offered. Loop back immediately to land() when inFlight.
    ("        if (!pending.memory && !bootDirty) {\n",
     "        if (!pending.memory && !bootDirty && !inFlight) {\n"),
];

/// NativeMobileDisplay's NativeLegacyDisplay.cpp (2026-11-25, fix/s24-fps-heat-camera; default fixed restored
/// 2026-11-28): refresh range reported to the render server. `sheng-vsync-fixed=1` (default in OneiOSDisplay.cpp and
/// xnuhost's `display_boot_args` above 60 Hz) forces the panel's `1/hz` interval at both ends so CoreAnimation's VRR
/// scheduler does not hold frames 100+ ms waiting for unsupported completion reports. With `sheng-vsync-fixed=0`
/// (explicit opt-in), `sheng-vsync-min=HZ` (OneiOSDisplay.cpp's default 60; 24 or 0: the family's 1/24 s) sets the
/// longest interval to 1/HZ s. The kernel's log says the range once: `oneios-display: refresh range MIN..MAX Hz`.
pub const LEGACY: &[(&str, &str)] = &[
    ("        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}\n",
     concat!("        unsigned oneiosFixed=0;PE_parse_boot_argn(\"sheng-vsync-fixed\",&oneiosFixed,sizeof(oneiosFixed));\n",
             "        if(fixed || locked==1 || oneiosFixed==1){words[2]=interval;words[3]=machTime;}\n",
             "        unsigned least=0;PE_parse_boot_argn(\"sheng-vsync-min\",&least,sizeof(least));\n",
             "        if(!fixed && locked!=1 && oneiosFixed!=1 && least>24 && least<hz) {   // OneiOS: the slowest rate reported, 1/least s\n",
             "            const uint64_t longest=(1ull<<32)/least;\n",
             "            uint64_t longestTime=0;nanoseconds_to_absolutetime(longest*1000000000ull>>32,&longestTime);\n",
             "            words[2]=longest;words[3]=longestTime;\n",
             "        }\n",
             "        static bool oneiosRangeSaid;\n",
             "        if(!oneiosRangeSaid){oneiosRangeSaid=true;\n",
             "            IOLog(\"oneios-display: refresh range %u..%u Hz%s\\n\",(fixed || locked==1 || oneiosFixed==1)?hz:(least>24 && least<hz)?least:24u,hz,\n",
             "                  (fixed || locked==1 || oneiosFixed==1)?\" (fixed)\":\"\");}\n")),
];

/// NativeMobileDisplay's NativeLegacyDisplay.cpp (perf-s24u-120fps, 2026-12-03): the vsync tick's cadence after a late
/// fire. The work-loop timer stands in for the panel's vblank at `sheng-vsync=HZ` while a client has vsync enabled;
/// its `vsyncTick` restarted the cadence from the late time (`vsyncNext=now+interval`) after every late fire, so each
/// host hiccup moved the tick's phase that CoreAnimation smooths its deadlines over, and the next beat drifted by the
/// whole lateness. Opt-in boot argument `sheng-vsync-grid=1` (OneiOSDisplay.cpp's defaults table, 0 = off; xnuhost's
/// `display-ack=send` puts it on the boot args with `sheng-vsync` above 60 Hz): the next beat rejoins the tick's
/// absolute 1/hz grid (whole missed beats are skipped - one notification either way, no burst - and the `late` event
/// is counted per skipped beat), and it is scheduled before the client notifications go out, so their cost cannot
/// delay the beat after them. The intervals stay a constant 1/hz apart across a late fire; the timestamps in the
/// notifications stay the real `mach_absolute_time()`, as before.
pub const VSYNC: &[(&str, &str)] = &[(
    concat!(
        "        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);\n",
        "        native_legacy_vsync_observed(1,vsyncHz);\n",
        "        vsyncNext+=vsyncInterval;\n",
        "        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}\n",
        "        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);\n",
    ),
    concat!(
        "        static bool oneiosGridSaved=false;static uint32_t oneiosGrid=0;\n",
        "        if(!oneiosGridSaved){oneiosGridSaved=true;PE_parse_boot_argn(\"sheng-vsync-grid\",&oneiosGrid,sizeof(oneiosGrid));}\n",
        "        if(oneiosGrid){   // OneiOS: the tick's absolute 1/hz grid (sheng-vsync-grid=1)\n",
        "            vsyncNext+=vsyncInterval;\n",
        "            while(vsyncNext<=now){vsyncNext+=vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}\n",
        "            vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);   // the next beat is scheduled before the notifications go out\n",
        "            native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);\n",
        "            native_legacy_vsync_observed(1,vsyncHz);\n",
        "        }else{\n",
        "        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);\n",
        "        native_legacy_vsync_observed(1,vsyncHz);\n",
        "        vsyncNext+=vsyncInterval;\n",
        "        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}\n",
        "        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);\n",
        "        }\n",
    ),
)];

/// NativeMobileDisplay's NativeLegacyDisplay.cpp (opt-in `oneios-display-relbuf=1`, default 0):
/// 24B156 IOMobileFramebufferRelbufInfo (SupportRelbufInfoCb, notification type 7, EnableNotifications selector 72).
/// Captures the swap request's swapId (`kRequestMasks - 4`, offset 0x3d4 in 24A446/24B156) before completeCurrentSwap()
/// releases the request, and notifies ready clients lock-free via OneiOSDisplay.cpp right after swap retirement
/// (and before any frame_info notification). Primary client attachment and hardware start publish hooks stay inert
/// unless `oneios-display-relbuf=1` is passed on the boot arguments.
pub const RELBUF: &[(&str, &str)] = &[
    (
        "extern \"C\" void native_legacy_client_observed(IOReturn,IOUserClient *);\n",
        concat!(
            "extern \"C\" void native_legacy_client_observed(IOReturn,IOUserClient *);\n",
            "extern \"C\" void oneios_display_relbuf_start(IOService *);\n",
            "extern \"C\" void oneios_display_relbuf_attach(IOUserClient *,task_t);\n",
            "extern \"C\" void oneios_display_relbuf_notify(uint32_t,uint64_t);\n",
        ),
    ),
    (
        concat!(
            "        if(!activateOnlyPendingSwap(request))return false;\n",
            "        stat(11);note(6,-1,request);\n",
            "        removeValidated(request);\n",
            "        IOMobileFramebufferLegacy::completeCurrentSwap();\n",
            "        native_legacy_retirement_observed(this);\n",
        ),
        concat!(
            "        if(!activateOnlyPendingSwap(request))return false;\n",
            "        uint32_t retiredId=0;\n",
            "        if(primary && request)memcpy(&retiredId,reinterpret_cast<const unsigned char *>(request)+(kRequestMasks-4),sizeof(retiredId));\n",
            "        stat(11);note(6,-1,request);\n",
            "        removeValidated(request);\n",
            "        IOMobileFramebufferLegacy::completeCurrentSwap();\n",
            "        native_legacy_retirement_observed(this);\n",
            "        if(primary && retiredId)oneios_display_relbuf_notify(retiredId,mach_absolute_time());\n",
        ),
    ),
    (
        "        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;\n",
        concat!(
            "        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);\n",
            "        if(status==kIOReturnSuccess && client && *client && primary)oneios_display_relbuf_attach(*client,task);\n",
            "        return status;\n",
        ),
    ),
    (
        "                if(valid)valid=installDefaultSurface(width,height);\n",
        concat!(
            "                if(valid)valid=installDefaultSurface(width,height);\n",
            "                if(valid && primary)oneios_display_relbuf_start(this);\n",
        ),
    ),
];
