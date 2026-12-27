// From build-oneios-display.py (STAGED), written out by a helper of the port and kept by hand since.
/// The probe's lines that change. Each anchor must be there exactly once.
pub const DISPLAY: &[(&str, &str)] = &[
    ("#include \"DroidVMVirtioGpu.h\"\n",
     concat!("#include \"DroidVMVirtioGpu.h\"\n",
             "extern \"C\" bool oneios_display_parent_bound(void);\n",
             "extern \"C\" void oneios_display_parent_slide(void);\n",
             "extern \"C\" void oneios_display_client_seen(IOReturn,int,uint32_t,IOUserClient *);\n",
             "extern \"C\" void oneios_display_frame_seen(unsigned,uint64_t,uint64_t);\n",
             "extern \"C\" void oneios_display_swap_seen(bool,unsigned);\n",
             "extern \"C\" bool asoft_display_half_scanout(void);\n",
             "extern \"C\" bool asoft_virtio_gpu_offer_half(void *,IOMemoryDescriptor *,uint64_t,uint32_t,uint32_t,bool);\n")),
    // the bindings are for one kernel collection: nothing is registered under another class
    ("    native_legacy_stage=1;void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);\n",
     concat!("    native_legacy_stage=1;if(!oneios_display_parent_bound()){native_legacy_display_checkpoint();return;}\n",
             "    void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);\n")),
    // the superclass link is the parent's link address until it is slid (OneiOSDisplay.cpp)
    ("native_legacy_display_static_init();native_gop_presenter_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);",
     "native_legacy_display_static_init();native_gop_presenter_static_init();oneios_display_parent_slide();native_legacy_meta_status=OSMetaClass::postModLoad(handle);"),
    // the log: who opened the framebuffer, the first swaps, the first frames
    ("    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;\n",
     concat!("    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;\n",
             "    oneios_display_client_seen(status,native_legacy_client_pid,native_legacy_client_type,client);\n")),
    ("    if(kind<2)droidvm_virtio_gpu_boot_dirty();\n",
     concat!("    if(kind<2)droidvm_virtio_gpu_boot_dirty();\n",
             "    oneios_display_frame_seen(kind,maxx,maxy);\n")),
    ("    if(accepted)native_legacy_swap_stage(0);\n",
     concat!("    if(accepted)native_legacy_swap_stage(0);\n",
             "    oneios_display_swap_seen(accepted,reason);\n")),
    // a half-float frame (NGP_RGBA16F_LINEAR 2, NGP_RGBA16F_ENCODED 3: macOS's WindowServer swaps only these, iOS 27's render
    // server once the reims Metal device renders) goes to the virtio scanout as it is, as a B8G8R8X8 one does; the host converts
    // it (xnuhost virtio_gpu.c, 'RGhA' / 'RGhL'). asoft_display_half_scanout() says whether (OneiOSDisplay.cpp).
    ("    offeredToVirtioDisplay=format==1 && droidvm_virtio_gpu_offer(display,memory,stride,width,height);\n",
     concat!("    offeredToVirtioDisplay=(format==1 && droidvm_virtio_gpu_offer(display,memory,stride,width,height)) ||\n",
             "        ((format==2 || format==3) && asoft_display_half_scanout() &&\n",
             "         asoft_virtio_gpu_offer_half(display,memory,stride,width,height,format==3));\n")),
];

/// DroidVMVirtioGpuDisplay.cpp's lines that change: a resource and a frame carry their scanout format (virtio's B8G8R8X8, or
/// the half-float 'RGhA' / 'RGhL' of xnuhost), and asoft_virtio_gpu_offer_half takes a half-float surface (a blob resource, or a
/// 2D one made in that format where the engine said asoft-half-2d=1). macOS and iOS 27 (with SCANOUT after it). Each anchor once.
pub const VIRTIO_DISPLAY: &[(&str, &str)] = &[
    ("#include <pexpert/pexpert.h>\n",
     concat!("#include <pexpert/pexpert.h>\n",
             "// OneiOS (build-oneios-display): half-float surfaces are scanned out as they are and the host converts them (xnuhost\n",
             "// virtio_gpu.c). 'RGhA': RGBA half floats whose values are already encoded for the panel (shown as they are, clamped\n",
             "// to [0, 1]); 'RGhL': linear ones (the host encodes them as sRGB). 8 bytes a pixel.\n",
             "#define ASOFT_SCANOUT_RGHA 0x52476841u\n",
             "#define ASOFT_SCANOUT_RGHL 0x5247684cu\n",
             "static inline uint64_t asoft_scanout_bytes(uint32_t format) {\n",
             "    return format == ASOFT_SCANOUT_RGHA || format == ASOFT_SCANOUT_RGHL ? 8 : 4;\n",
             "}\n",
             "// The engine's 2D device takes them too when it says so (asoft-half-2d=1, OneiOSDisplay.cpp): iOS 27 with the reims GPU.\n",
             "extern \"C\" bool asoft_display_half_2d(void);\n")),
    ("    uint32_t width, height, id;\n    bool prepared, usable;\n};\n",
     "    uint32_t width, height, id;\n    bool prepared, usable;\n    uint32_t format;  // the scanout's (virtio) format: 2 (B8G8R8X8) or 'RGhA' / 'RGhL'\n};\n"),
    ("struct Frame { IOService *display; IOMemoryDescriptor *memory; uint64_t stride; uint32_t width, height; uint64_t work, holds; int pid; };",
     "struct Frame { IOService *display; IOMemoryDescriptor *memory; uint64_t stride; uint32_t width, height; uint64_t work, holds; int pid; uint32_t format; };"),
    ("IOReturn create(Resource &r, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, bool surface = false) {\n    if (!width || width > 16384 || !height || height > 16384 || stride < uint64_t(width) * 4 ||",
     "IOReturn create(Resource &r, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, bool surface = false,\n                uint32_t format = 2) {\n    if (!width || width > 16384 || !height || height > 16384 || stride < uint64_t(width) * asoft_scanout_bytes(format) ||"),
    ("    r.memory = memory; memory->retain(); r.stride = stride; r.width = width; r.height = height;\n",
     "    r.memory = memory; memory->retain(); r.stride = stride; r.width = width; r.height = height; r.format = format;\n"),
    ("cmd = {{0x101, 0, 0, 0, 0, {}}, r.id, 2, uint32_t(stride / 4), height};",
     "cmd = {{0x101, 0, 0, 0, 0, {}}, r.id, r.format ? r.format : 2u, uint32_t(stride / asoft_scanout_bytes(r.format)), height};"),
    ("r.width, r.height, 2, 0, {uint32_t(r.stride)}, {}};\n            status = DroidVMVirtioGpu::post(",
     "r.width, r.height, r.format ? r.format : 2u, 0, {uint32_t(r.stride)}, {}};\n            status = DroidVMVirtioGpu::post("),
    ("r.width, r.height, 2, 0, {uint32_t(r.stride)}, {}};\n            status = send(scanout);",
     "r.width, r.height, r.format ? r.format : 2u, 0, {uint32_t(r.stride)}, {}};\n            status = send(scanout);"),
    ("        r.width == frame.width && r.height == frame.height) { r.used = ++useClock; return &r; }",
     "        r.width == frame.width && r.height == frame.height && r.format == (frame.format ? frame.format : 2u)) { r.used = ++useClock; return &r; }"),
    ("    IOReturn status = create(*slot, frame.memory, frame.stride, frame.width, frame.height, true);",
     "    IOReturn status = create(*slot, frame.memory, frame.stride, frame.width, frame.height, true, frame.format ? frame.format : 2u);"),
    ("extern \"C\" bool droidvm_virtio_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height) {\n",
     "static bool asoft_virtio_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format) {\n"),
    ("        pending = {service, memory, stride, width, height, droidvm_virtgpu_submitted(), droidvm_virtgpu_holds(), pid};",
     "        pending = {service, memory, stride, width, height, droidvm_virtgpu_submitted(), droidvm_virtgpu_holds(), pid, format};"),
    ("extern \"C\" void droidvm_virtio_gpu_boot_dirty(void) {\n",
     concat!("extern \"C\" bool droidvm_virtio_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height) {\n",
             "    return asoft_virtio_offer(display, memory, stride, width, height, 2);\n",
             "}\n",
             "// A half-float surface as it is: a blob resource, or a 2D one where the engine takes half-float 2D resources (asoft-half-2d=1;\n",
             "// an older engine refuses the format). encoded: 'RGhA', else 'RGhL'.\n",
             "extern \"C\" bool asoft_virtio_gpu_offer_half(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width,\n",
             "                                             uint32_t height, bool encoded) {\n",
             "    return (droidvm_virtio_display_blob || asoft_display_half_2d()) &&\n",
             "           asoft_virtio_offer(display, memory, stride, width, height, encoded ? ASOFT_SCANOUT_RGHA : ASOFT_SCANOUT_RGHL);\n",
             "}\n",
             "extern \"C\" void droidvm_virtio_gpu_boot_dirty(void) {\n")),
];

/// NativeMobileDisplay's NativeLegacyDisplay.cpp (2026-11-25, fix/s24-fps-heat-camera; default fixed restored
/// 2026-11-28): refresh range reported to the render server. `sheng-vsync-fixed=1` forces the panel's `1/hz` interval
/// at both ends so CoreAnimation's VRR scheduler does not hold frames 100+ ms waiting for unsupported completion
/// reports. Upstream's defaults are `sheng-vsync-fixed=1` and `sheng-vsync-min=60` (its xnuhost also passes the
/// former above 60 Hz). OUR OneiOSDisplay.cpp table has `sheng-vsync-fixed=0` and `sheng-vsync-min=24`, the family's
/// 24..hz range as before this list existed (ours does not pass either argument); fixed and 60 are opt-in. With
/// `sheng-vsync-fixed=0`, `sheng-vsync-min=HZ` (24 or 0: the family's 1/24 s) sets the longest interval to 1/HZ s.
/// The kernel's log says the range once: `oneios-display: refresh range MIN..MAX Hz`.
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

/// Droid-VM's DroidVMVirtioGpuDisplay.cpp: the lines that change. (Upstream's list also carries the half-float scanout
/// format entries of 1f7dd1f2, which this tree does not take.)
pub const SCANOUT: &[(&str, &str)] = &[
    // OneiOS (2026-11-28, v0.1.47 S24 Ultra live boot): with droidvm_virtio_complete_on_post=0 and
    // droidvm_virtio_present_pipeline=1, sleeping here while a posted swap is still inFlight deadlocks IOMFB's
    // swap_wait_gated for 5 s ("CommandWake didn't happen even after 5 seconds") because land() at the top of the
    // loop never runs to retire the swap until another frame is offered. Loop back immediately to land() when inFlight.
    // With oneios-complete-on-post=1 (our default) the swap is already retired for the compositor, and the only effect is
    // that the frame in flight lands (its references are released) without waiting for the next offer.
    ("        if (!pending.memory && !bootDirty) {\n",
     "        if (!pending.memory && !bootDirty && !inFlight) {\n"),
];

/// NativeMobileDisplay's NativeLegacyDisplay.cpp (perf-s24u-120fps, 2026-12-03): the vsync tick's cadence after a late
/// fire. The work-loop timer stands in for the panel's vblank at `sheng-vsync=HZ` while a client has vsync enabled;
/// its `vsyncTick` restarted the cadence from the late time (`vsyncNext=now+interval`) after every late fire, so each
/// host hiccup moved the tick's phase that CoreAnimation smooths its deadlines over, and the next beat drifted by the
/// whole lateness. Opt-in boot argument `sheng-vsync-grid=1` (OneiOSDisplay.cpp's defaults table, 0 = off; our xnuhost
/// does not pass it: give it as a boot argument for an A/B run): the next beat rejoins the tick's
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

/// asoft-vsync (xnuhost branch asoft-vsync-lock, 2026-12-13): the vsync tick on the Android panel's vsync grid. xnuhost with
/// `asoft-vsync-lock=1` fits the panel's grid from the helper's Choreographer times, steers the tick's phase so that the
/// guest's frames reach surfaceflinger a margin before its latch, and publishes the grid in a page of its own memory whose
/// address it passes as boot argument `asoft-vsync=0x...` (OneiOSDisplay.cpp reads it). Each tick asks `asoft_vsync_tick`
/// for the next beat: on the grid it is armed on a thread call of OneiOSDisplay.cpp's with THREAD_CALL_DELAY_SYS_CRITICAL
/// (the work-loop timer's wakeAtTime has SYS_NORMAL urgency, whose coalescing slop puts a 120 Hz beat up to 1 ms late),
/// which runs the tick gated on the work loop as the timer does; the notification carries the grid's period. When it
/// answers false (no boot argument, the page not locked, stale or torn) the tick goes on exactly as before (the stock
/// cadence, or VSYNC's grid opt-in). No new members: one static gated entry and two calls. Applied after VSYNC; its
/// anchors are lines VSYNC does not touch.
pub const VSYNC_LOCK: &[(&str, &str)] = &[
    ("extern \"C\" void native_legacy_vsync_observed(unsigned event,unsigned hz);\n",
     concat!(
         "extern \"C\" void native_legacy_vsync_observed(unsigned event,unsigned hz);\n",
         "// asoft-vsync (OneiOSDisplay.cpp): the next beat on the panel's vsync grid that xnuhost publishes, armed without\n",
         "// coalescing slop (false: the tick's own cadence); asoft_vsync_stop cancels a beat armed there.\n",
         "extern \"C\" bool asoft_vsync_tick(IOService *owner,IOWorkLoop::Action action,uint64_t now,uint64_t due,uint64_t *next,uint64_t *interval);\n",
         "extern \"C\" void asoft_vsync_stop(void);\n",
     )),
    ("    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}\n",
     concat!(
         "    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}\n",
         "    static IOReturn asoftVsyncFired(OSObject *owner,void *,void *,void *,void *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();return kIOReturnSuccess;}\n",
     )),
    (concat!(
         "        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}\n",
         "        const uint64_t now=mach_absolute_time();\n",
     ),
     concat!(
         "        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}\n",
         "        const uint64_t now=mach_absolute_time();\n",
         "        uint64_t asoftNext=0,asoftInterval=0;\n",
         "        if(asoft_vsync_tick(this,&NativeLegacyDisplay::asoftVsyncFired,now,vsyncNext,&asoftNext,&asoftInterval)){\n",
         "            vsyncNext=asoftNext;vsyncArmed=true;   // asoft-vsync: the next beat is armed on the panel's grid before the notifications go out\n",
         "            native_legacy_vsync_notify(this,now,mach_continuous_time(),asoftInterval);\n",
         "            native_legacy_vsync_observed(1,vsyncHz);\n",
         "            return;\n",
         "        }\n",
     )),
    (concat!(
         "        if(!vsyncTimer)return;\n",
         "        vsyncTimer->cancelTimeout();\n",
     ),
     concat!(
         "        if(!vsyncTimer)return;\n",
         "        asoft_vsync_stop();\n",
         "        vsyncTimer->cancelTimeout();\n",
     )),
];

/// asoft-vsync frame info (2026-12-13): the render server's own display timer on xnuhost's vsync page. QuartzCore's
/// CADisplayTimer runs at the refresh interval the display reports and takes its phase only from IOMobileFramebuffer's
/// frame-info reports (Presentation_time of each swap: frame_info_callback, add_timing, timing_reference,
/// CADisplayTimerAlignPhase). The display offered no frame-info key, so the timer kept its start's phase and 1/hz, whatever
/// the vsync tick did. With the page (OneiOSDisplay.cpp, `asoft_frameinfo_*`, `asoft_vsync_refresh`):
///   - getRefreshAttributes reports the page's period while it is locked;
///   - selector 74 (supportedFrameInfo) offers one key, Presentation_time, on the user client's shared data queue;
///   - slots 214 (changeFrameInfo, selector 73's gated body) and 324 (frameInfoClientChanged, the client's enable and
///     disable) keep the client, where both were backend guards;
///   - collectCompletionReports, which the family calls once per completed swap with the current request's swap id, hands
///     that swap and its requested presentation time (record request.present_time, the render server's target) to the kernel side,
///     which reports a presentation time on the page's grid when it has passed.
/// Without the page (no `asoft-vsync=` boot argument: xnuhost's asoft-vsync-lock=0) or with `asoft-vsync-frameinfo=0`
/// every one of them answers as before, the two slots stopping at the backend guard as the leaves did. Applied after
/// VSYNC_LOCK (its first anchor is VSYNC_LOCK's declaration); the record makes slots 214 and 324 methods.
pub const FRAME_INFO: &[(&str, &str)] = &[
    ("extern \"C\" void asoft_vsync_stop(void);\n",
     concat!(
         "extern \"C\" void asoft_vsync_stop(void);\n",
         "#include \"OriginalLegacyFramebufferOffsets.h\"\n",
         "// asoft-vsync frame info (OneiOSDisplay.cpp): false (or nothing changed) without xnuhost's page or with asoft-vsync-frameinfo=0.\n",
         "extern \"C\" bool asoft_frameinfo_supported(uint32_t index,uint32_t *count,char *key,uint32_t *mask,IOReturn *status);\n",
         "extern \"C\" bool asoft_frameinfo_change(uint32_t type,void *node,uint32_t mask,IOReturn *status);\n",
         "extern \"C\" bool asoft_frameinfo_client(void *node,bool enable);\n",
         "extern \"C\" bool asoft_frameinfo_wanted(void);\n",
         "extern \"C\" void asoft_frameinfo_retired(uint32_t swap,uint64_t requested);\n",
         "extern \"C\" void asoft_vsync_refresh(uint64_t *interval,uint64_t *machTime);\n",
     )),
    (concat!(
         "        const uint64_t interval=(1ull<<32)/hz;\n",
         "        uint64_t machTime=0;nanoseconds_to_absolutetime(interval*1000000000ull>>32,&machTime);\n",
         "        words[0]=interval;words[1]=machTime;\n",
     ),
     concat!(
         "        uint64_t interval=(1ull<<32)/hz;\n",
         "        uint64_t machTime=0;nanoseconds_to_absolutetime(interval*1000000000ull>>32,&machTime);\n",
         "        asoft_vsync_refresh(&interval,&machTime);   // asoft-vsync: the panel's period from xnuhost's page while it is locked\n",
         "        words[0]=interval;words[1]=machTime;\n",
     )),
    (concat!(
         "    IOReturn collectCompletionReports(uint32_t,void *,uint32_t *count,uint32_t) override {\n",
         "        // The original completion helper passes null optional outputs and\n",
         "        // ignores this IOReturn. GOP exposes no hardware completion telemetry.\n",
         "        if(count)*count=0;\n",
     ),
     concat!(
         "    IOReturn collectCompletionReports(uint32_t swap,void *,uint32_t *count,uint32_t) override {\n",
         "        // The original completion helper passes null optional outputs and\n",
         "        // ignores this IOReturn. GOP exposes no hardware completion telemetry.\n",
         "        // asoft-vsync: it runs once per completed swap with the current request's (kLegacyCurrentRequest) swap id (kRequestSwapId);\n",
         "        // the request's requested presentation time (kRequestPresentTime, IOMFB's display-presentation: the render server's target, in\n",
         "        // the kernel's continuous time) goes with it to the frame-info report.\n",
         "        // Without xnuhost's page nothing of the request is read (asoft_frameinfo_wanted is false).\n",
         "        if(asoft_frameinfo_wanted()){\n",
         "            const unsigned char *current=nullptr;memcpy(&current,reinterpret_cast<const unsigned char *>(this)+kLegacyCurrentRequest,sizeof current);\n",
         "            uint32_t currentSwap=0;uint64_t requested=0;\n",
         "            if(current){memcpy(&currentSwap,current+kRequestSwapId,sizeof currentSwap);if(currentSwap==swap)memcpy(&requested,current+kRequestPresentTime,sizeof requested);}\n",
         "            asoft_frameinfo_retired(swap,requested);\n",
         "        }\n",
         "        if(count)*count=0;\n",
     )),
    (concat!(
         "    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key,uint32_t *mask) override {\n",
         "        if(!count || !key || !mask)return kIOReturnBadArgument;\n",
         "        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;\n",
         "    }\n",
     ),
     concat!(
         "    IOReturn supportedFrameInfo(uint32_t index,uint32_t *count,char *key,uint32_t *mask) override {\n",
         "        if(!count || !key || !mask)return kIOReturnBadArgument;\n",
         "        IOReturn status=kIOReturnUnsupported;\n",
         "        if(asoft_frameinfo_supported(index,count,key,mask,&status))return status;   // asoft-vsync: Presentation_time\n",
         "        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;\n",
         "    }\n",
         "    // asoft-vsync: selector 73's gated body (type, the client's node, the keys' mask) and the frame-info client's enable\n",
         "    // and disable (its node). Without xnuhost's page they stop at the backend guard, as the leaves did.\n",
         "    IOReturn changeFrameInfo(uint32_t type,void *node,uint32_t mask) override {\n",
         "        IOReturn status=kIOReturnUnsupported;\n",
         "        if(asoft_frameinfo_change(type,node,mask,&status))return status;\n",
         "        native_legacy_backend_guard(214,this,__builtin_return_address(0));\n",
         "    }\n",
         "    void frameInfoClientChanged(void *node,bool enable) override {\n",
         "        if(asoft_frameinfo_client(node,enable))return;\n",
         "        native_legacy_backend_guard(324,this,__builtin_return_address(0));\n",
         "    }\n",
     )),
];

/// NativeLegacyDisplay.cpp's edits for iOS 27 with the reims GPU (G1, asoft-gpu-wait): a swap goes to the scanout once the
/// GPU has written its surface. The compositor submits a swap when its command buffer is committed, not when the GPU has
/// drawn it, and the display took every swap as written: on the copy route (an Adreno driver refuses the host imports, so
/// reims copies each surface in at the commit and back at the completion) the scanout copied the surface's pages before the
/// frame had come back into them, and showed an older picture of that surface (G1 run 16 on the S25: one framebuffer shown
/// four times in 120 ms with a frame 14 s old, A-B-A-B alternation of two frames, frames torn at a row). The reims kext
/// answers whether the GPU's writes of a surface are pending, as a CPU lock of it would wait for them
/// (asoft_gpu_surface_pending, RgfxAcceleratorLocks.cpp; OneiOSDisplay.cpp's weak default: -1, follows none); kickOnce
/// asks it of the swapped surface before the frame is offered or copied, and while it answers 1 the swap stays pending
/// (transferred, as the direct scanout's fence wait does) and a 500 us timer kicks the queue again. The wait gives up after
/// asoft-gpu-wait-ms (3000 by default; 0 = no wait, the display as before). asoft_gpu_wait_stats: [0] swaps that waited,
/// [1] total and [2] longest wait (us), [3] waits that gave up, [4] waits of 8 ms or more, [5] polls. Applied after
/// FRAME_INFO; its anchors are the pinned source's own.
pub const GPU_WAIT: &[(&str, &str)] = &[
    ("extern \"C\" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) __attribute__((weak_import));\n",
     concat!(
         "extern \"C\" bool native_adreno_fences(uint32_t *submitted,uint32_t *retired) __attribute__((weak_import));\n",
         "// asoft-gpu-wait (staged/display.rs GPU_WAIT): the reims kext's look at a swapped surface: 1 while the GPU's writes of it are pending,\n",
         "// 0 once none is, -1 where the kext follows none (OneiOSDisplay.cpp's weak default). [0] swaps that waited, [1] total and [2] longest\n",
         "// wait (us), [3] waits that gave up, [4] waits of 8 ms or more, [5] polls.\n",
         "extern \"C\" int asoft_gpu_surface_pending(OSObject *surface) __attribute__((weak_import));\n",
         "extern \"C\" {volatile uint32_t asoft_gpu_wait_stats[6];}\n",
     )),
    ("    IOTimerEventSource *fenceTimer=nullptr;\n",
     concat!(
         "    IOTimerEventSource *fenceTimer=nullptr;\n",
         "    // asoft-gpu-wait: the request whose surface the GPU still writes, since when, the poll, and the bound (ms; ~0u: not read yet).\n",
         "    const OriginalLegacySwapRequest *gpuWaitFor=nullptr;\n",
         "    uint64_t gpuWaitSince=0;\n",
         "    IOTimerEventSource *gpuWaitTimer=nullptr;\n",
         "    uint32_t gpuWaitBound=~0u;\n",
     )),
    ("    void fenceTick() {transferred=false;kickSwapQueue();}\n",
     concat!(
         "    void fenceTick() {transferred=false;kickSwapQueue();}\n",
         "    // asoft-gpu-wait: true once the reims kext has no pending GPU write of the swap's surface (or follows none, or the wait gave up after\n",
         "    // asoft-gpu-wait-ms); otherwise arms the poll, and the swap stays pending.\n",
         "    bool gpuWritten(const OriginalLegacySwapRequest *request,OSObject *surface) {\n",
         "        if(gpuWaitBound==~0u){gpuWaitBound=3000;PE_parse_boot_argn(\"asoft-gpu-wait-ms\",&gpuWaitBound,sizeof(gpuWaitBound));}\n",
         "        if(!gpuWaitBound || !&asoft_gpu_surface_pending)return true;\n",
         "        if(gpuWaitFor!=request){gpuWaitFor=request;gpuWaitSince=0;}\n",
         "        asoft_gpu_wait_stats[5]=asoft_gpu_wait_stats[5]+1;\n",
         "        if(asoft_gpu_surface_pending(surface)<=0){gpuWaitDone(request,false);return true;}\n",
         "        if(!gpuWaitSince) {\n",
         "            gpuWaitSince=mach_absolute_time();asoft_gpu_wait_stats[0]=asoft_gpu_wait_stats[0]+1;note(2,-1,request);\n",
         "            if(asoft_gpu_wait_stats[0]==1)IOLog(\"oneios-display: a swap waits for the GPU's writes of its surface (asoft-gpu-wait-ms %u)\\n\",gpuWaitBound);\n",
         "        }\n",
         "        uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-gpuWaitSince,&ns);\n",
         "        if(ns>=uint64_t(gpuWaitBound)*1000000ull){gpuWaitDone(request,true);return true;}\n",
         "        if(!gpuWaitTimer) {\n",
         "            IOWorkLoop *loop=getWorkLoop();\n",
         "            gpuWaitTimer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::gpuWaitFired):nullptr;\n",
         "            if(!gpuWaitTimer || loop->addEventSource(gpuWaitTimer)!=kIOReturnSuccess) {\n",
         "                OSSafeReleaseNULL(gpuWaitTimer);gpuWaitBound=0;\n",
         "                IOLog(\"oneios-display: no timer for the GPU wait: swaps are taken as written\\n\");\n",
         "                gpuWaitDone(request,true);return true;\n",
         "            }\n",
         "        }\n",
         "        gpuWaitTimer->setTimeoutUS(500);\n",
         "        return false;\n",
         "    }\n",
         "    // The wait of `request` ended: written, or given up. The counters, and a line per 1000 waits and at the first give-ups.\n",
         "    void gpuWaitDone(const OriginalLegacySwapRequest *request,bool gaveUp) {\n",
         "        if(gpuWaitSince) {\n",
         "            uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time()-gpuWaitSince,&ns);\n",
         "            const uint32_t us=uint32_t(ns/1000);\n",
         "            asoft_gpu_wait_stats[1]=asoft_gpu_wait_stats[1]+us;\n",
         "            if(us>asoft_gpu_wait_stats[2])asoft_gpu_wait_stats[2]=us;\n",
         "            if(us>=8000)asoft_gpu_wait_stats[4]=asoft_gpu_wait_stats[4]+1;\n",
         "            if(gaveUp) {\n",
         "                asoft_gpu_wait_stats[3]=asoft_gpu_wait_stats[3]+1;\n",
         "                if(asoft_gpu_wait_stats[3]<=8)IOLog(\"oneios-display: gave up waiting %u us for the GPU's writes of a swapped surface\\n\",us);\n",
         "            } else note(3,-1,request);\n",
         "            if(asoft_gpu_wait_stats[0]%1000==0)\n",
         "                IOLog(\"oneios-display: GPU waits: %u swaps waited, %u us in all, longest %u us, %u of 8 ms or more, %u gave up, %u polls\\n\",\n",
         "                      asoft_gpu_wait_stats[0],asoft_gpu_wait_stats[1],asoft_gpu_wait_stats[2],asoft_gpu_wait_stats[4],asoft_gpu_wait_stats[3],\n",
         "                      asoft_gpu_wait_stats[5]);\n",
         "        }\n",
         "        gpuWaitFor=nullptr;gpuWaitSince=0;\n",
         "    }\n",
         "    static void gpuWaitFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->gpuWaitTick();}\n",
         "    void gpuWaitTick() {transferred=false;kickSwapQueue();}\n",
     )),
    ("        if(fenceTimer){fenceTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceTimer);OSSafeReleaseNULL(fenceTimer);}\n",
     concat!(
         "        if(fenceTimer){fenceTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceTimer);OSSafeReleaseNULL(fenceTimer);}\n",
         "        if(gpuWaitTimer){gpuWaitTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(gpuWaitTimer);OSSafeReleaseNULL(gpuWaitTimer);}\n",
         "        gpuWaitFor=nullptr;gpuWaitSince=0;\n",
     )),
    ("        }\n        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much\n",
     concat!(
         "        }\n",
         "        // asoft-gpu-wait: the frame is offered or copied once the GPU has written the surface (gpuWritten); the swap stays pending till then.\n",
         "        if(!gpuWritten(request,surface)){transferred=true;return;}\n",
         "        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much\n",
     )),
];

/// LegacyDisplayProbe.cpp's edits for watchOS and iOS 16: the list above (macOS, iOS 27) without the half-float scanout (the two
/// extern lines and the offer of NGP_RGBA16F frames).
pub const DISPLAY_IOS: &[(&str, &str)] = &[
    ("#include \"DroidVMVirtioGpu.h\"\n",
     concat!("#include \"DroidVMVirtioGpu.h\"\n",
             "extern \"C\" bool oneios_display_parent_bound(void);\n",
             "extern \"C\" void oneios_display_parent_slide(void);\n",
             "extern \"C\" void oneios_display_client_seen(IOReturn,int,uint32_t,IOUserClient *);\n",
             "extern \"C\" void oneios_display_frame_seen(unsigned,uint64_t,uint64_t);\n",
             "extern \"C\" void oneios_display_swap_seen(bool,unsigned);\n")),
    // the bindings are for one kernel collection: nothing is registered under another class
    ("    native_legacy_stage=1;void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);\n",
     concat!("    native_legacy_stage=1;if(!oneios_display_parent_bound()){native_legacy_display_checkpoint();return;}\n",
             "    void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);\n")),
    // the superclass link is the parent's link address until it is slid (OneiOSDisplay.cpp)
    ("native_legacy_display_static_init();native_gop_presenter_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);",
     "native_legacy_display_static_init();native_gop_presenter_static_init();oneios_display_parent_slide();native_legacy_meta_status=OSMetaClass::postModLoad(handle);"),
    // the log: who opened the framebuffer, the first swaps, the first frames
    ("    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;\n",
     concat!("    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;\n",
             "    oneios_display_client_seen(status,native_legacy_client_pid,native_legacy_client_type,client);\n")),
    ("    if(kind<2)droidvm_virtio_gpu_boot_dirty();\n",
     concat!("    if(kind<2)droidvm_virtio_gpu_boot_dirty();\n",
             "    oneios_display_frame_seen(kind,maxx,maxy);\n")),
    ("    if(accepted)native_legacy_swap_stage(0);\n",
     concat!("    if(accepted)native_legacy_swap_stage(0);\n",
             "    oneios_display_swap_seen(accepted,reason);\n")),
];

/// NativeMobileDisplay's NativeLegacyDisplay.cpp (0131): the framebuffer's dot pitch. The class overrides the family's
/// getDotPitch (slot 190, the one the user client's IOMobileFramebufferGetDotPitch, the float getter and the physical size
/// all call) and answers what the provider's `dot-pitch` property says; the provider here is a plain nub made at runtime,
/// which has none, so the answer was kIOReturnNotFound (0xe00002f0). MobileGestalt reads the pitch for its main screen class
/// and without it every process of a watch logs "Screen class invalid". When the density was stated (the boot argument
/// asoft-display-ppi, read once by OneiOSDisplay.cpp into asoft_display_dot_pitch) it is the answer, in pixels per inch, a
/// plain integer (the family divides the panel's pixels by it for the physical size). Not stated: the class's own code as it
/// was. Each anchor must be there exactly once.
pub const DOT_PITCH: &[(&str, &str)] = &[
    ("extern \"C\" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);\n",
     concat!("extern \"C\" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);\n",
             "extern \"C\" bool asoft_display_dot_pitch(uint32_t *);\n")),
    ("        if(!pitch)return kIOReturnBadArgument;\n        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;\n",
     concat!("        if(!pitch)return kIOReturnBadArgument;\n",
             "        if(asoft_display_dot_pitch(pitch))return kIOReturnSuccess;   // asoft: the stated density (asoft-display-ppi)\n",
             "        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;\n")),
];

/// LegacyDisplayProbe.cpp (0162): the surface the validator refuses is said once per distinct set (OneiOSDisplay.cpp,
/// oneios_display_surface_refused); upstream's native_legacy_surface_rejected only keeps the numbers in globals. Each anchor must be
/// there exactly once.
pub const REFUSED: &[(&str, &str)] = &[
    ("#include \"DroidVMVirtioGpu.h\"\n",
     concat!("#include \"DroidVMVirtioGpu.h\"\n",
             "extern \"C\" void oneios_display_surface_refused(uint64_t,uint64_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);\n")),
    ("    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;\n",
     concat!("    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;\n",
             "    oneios_display_surface_refused(width,height,format,planes,stride,allocation,bytes);   // asoft: said once per distinct set\n")),
];

/// NativeLegacyDisplay.cpp (0162): 10-bit packed framebuffers, as candidates for what CoreAnimation makes for a Metal frame on a watch
/// ('l10r', 'w30r', and the two-plane 'b3a8' whose plane 0 is read like 'w30r'). They are converted by the CPU to the scanout's BGRA
/// (OneiOSDisplay.cpp, oneios_display_convert_packed10) like the half floats are, never by the direct flip or the GPU offer. BGRA and the
/// half-float form are taken exactly as before. Each anchor must be there exactly once.
pub const PACKED10: &[(&str, &str)] = &[
    ("static inline bool nativeScanoutFormat(uint32_t format,uint32_t planes) {return nativeBgra(format,planes) || nativeHalf(format,planes);}\n",
     concat!("// asoft (0162): 10-bit packed formats, candidates for a Metal frame on a watch. 'l10r' (ARGB2101010) and 'w30r' (BGR10_XR) are one\n",
             "// plane of 32-bit words (R<<20|G<<10|B, the top two bits alpha or padding), 'b3a8' (RGB10A8_2P_XR10) has the same words in plane 0 and\n",
             "// 8-bit alpha in plane 1. The copy converts plane 0 (oneios_display_convert_packed10); the log says which surface was refused.\n",
             "extern \"C\" bool oneios_display_convert_packed10(volatile void *,uint64_t,uint64_t,const void *,uint64_t,uint64_t,uint32_t,uint32_t,uint32_t);\n",
             "static inline bool nativePacked10(uint32_t format,uint32_t planes) {\n",
             "    return ((format==0x6c313072 || format==0x77333072) && planes<=1) || (format==0x62336138 && (planes==1 || planes==2));\n",
             "}\n",
             "static inline bool nativeScanoutFormat(uint32_t format,uint32_t planes) {return nativeBgra(format,planes) || nativeHalf(format,planes) || nativePacked10(format,planes);}\n",
             "extern \"C\" uint64_t oneios_display_plane0_stride(uint32_t,uint32_t,uint64_t,uint32_t);\n",
             "extern \"C\" bool oneios_display_surface_fits(uint32_t,uint32_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);\n",
             "extern \"C\" void droidvm_virtio_gpu_boot_dirty(void);\n",
             "extern \"C\" void oneios_display_frame_seen(unsigned,uint64_t,uint64_t);\n")),
    // a frame copied to the boot video by the CPU must be told to the scanout (the BGRA scan block does it through native_legacy_frame_observed, the
    // 10-bit path did not: nothing new was ever presented), before the swap retires
    ("            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;\n",
     "            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;\n            if(packed10){droidvm_virtio_gpu_boot_dirty();oneios_display_frame_seen(0,width,height);}   // asoft (0162)\n"),
    // the stride the surface reports is the last plane's for b3a8: plane 0's rows and the allocation are checked as they are (OneiOSDisplay.cpp)
    ("        uint64_t sourceStride=native_legacy_surface_stride(surface);\n",
     "        uint64_t sourceStride=oneios_display_plane0_stride(native_legacy_surface_format(surface),native_legacy_surface_planes(surface),native_legacy_surface_stride(surface),width);\n"),
    ("!native_legacy_surface_bounds(width,height,sourceStride,allocation,memory->getLength()) ||\n",
     "!oneios_display_surface_fits(native_legacy_surface_format(surface),native_legacy_surface_planes(surface),width,height,native_legacy_surface_stride(surface),allocation,memory->getLength()) ||\n"),
    (concat!("                       native_legacy_surface_bounds(width,height,native_legacy_surface_stride(surface),\n",
             "                           native_legacy_surface_allocation(surface),memory->getLength())) {\n"),
     concat!("                       oneios_display_surface_fits(native_legacy_surface_format(surface),native_legacy_surface_planes(surface),width,height,\n",
             "                           native_legacy_surface_stride(surface),native_legacy_surface_allocation(surface),memory->getLength())) {\n")),
    (concat!("        const bool half=nativeHalf(native_legacy_surface_format(surface),native_legacy_surface_planes(surface));\n",
             "        if(directOn && !half && !gpuBypass && latchRequest)stat(5);\n",
             "        if(directOn && !half && !gpuBypass && !latchRequest) {\n"),
     concat!("        const bool half=nativeHalf(native_legacy_surface_format(surface),native_legacy_surface_planes(surface));\n",
             "        const bool packed10=nativePacked10(native_legacy_surface_format(surface),native_legacy_surface_planes(surface));\n",
             "        if(directOn && !half && !packed10 && !gpuBypass && latchRequest)stat(5);\n",
             "        if(directOn && !half && !packed10 && !gpuBypass && !latchRequest) {\n")),
    ("        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {\n",
     "        if(!gpuBypass && !packed10 && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {\n"),
    ("        if(half) {\n",
     "        if(half || packed10) {\n"),
    (concat!("            if(!convertHalfRows(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,\n",
             "                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height)) {\n"),
     concat!("            const bool converted=half?convertHalfRows(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,\n",
             "                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height)\n",
             "                :oneios_display_convert_packed10(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,\n",
             "                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height,native_legacy_surface_format(surface));\n",
             "            if(!converted) {\n")),
];
