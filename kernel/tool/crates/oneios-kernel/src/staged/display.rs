// From build-oneios-display.py (STAGED), written out by a helper of the port and kept by hand since.
/// The probe's lines that change. Each anchor must be there exactly once.
pub const DISPLAY: &[(&str, &str)] = &[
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
    // 0134: 10-bit packed surfaces ('w30r', 'l10r', and plane 0 of 'b3a8') go to the host as they are, SET_SCANOUT_BLOB with the format in
    // place of the 2 (B8G8R8X8) that was fixed in present(). A resource is for one format: the cache key has it. Each anchor must be there exactly once.
    ("    bool prepared, usable;\n};\n",
     "    uint32_t scan;   // asoft (0134): 0 = B8G8R8X8, else the 10-bit scanout format the host was told\n    bool prepared, usable;\n};\n"),
    ("struct Frame { IOService *display; IOMemoryDescriptor *memory; uint64_t stride; uint32_t width, height; uint64_t work, holds; int pid; };\n",
     "struct Frame { IOService *display; IOMemoryDescriptor *memory; uint64_t stride; uint32_t width, height; uint64_t work, holds; int pid; uint32_t scan; };\n"),
    ("        r.width == frame.width && r.height == frame.height) { r.used = ++useClock; return &r; }\n",
     "        r.width == frame.width && r.height == frame.height && r.scan == frame.scan) { r.used = ++useClock; return &r; }\n"),
    ("    slot->used = ++useClock;\n    return slot;\n",
     "    slot->used = ++useClock;\n    slot->scan = frame.scan;\n    return slot;\n"),
    ("r.height, 2, 0, {uint32_t(r.stride)}, {}};\n            status = DroidVMVirtioGpu::post(&scanout,",
     "r.height, r.scan ? r.scan : 2, 0, {uint32_t(r.stride)}, {}};\n            status = DroidVMVirtioGpu::post(&scanout,"),
    ("r.height, 2, 0, {uint32_t(r.stride)}, {}};\n            status = send(scanout);",
     "r.height, r.scan ? r.scan : 2, 0, {uint32_t(r.stride)}, {}};\n            status = send(scanout);"),
    // asked once when the worker starts, before the first frame is taken: the boot framebuffer is shown as 'w30r' and at once as B8G8R8X8 again. A host that
    // does not know the format answers INVALID_PARAMETER and the 10-bit frames stay on the CPU (scan10State 2) for good; asoft-scanout-10bit=0 does the same.
    ("void worker(void *, wait_result_t) {\n",
     concat!(
"// asoft (0134): 10-bit packed words ('w30r' BGR10_XR and plane 0 of 'b3a8' RGB10A8_2P_XR10: extended range; 'l10r' ARGB2101010: unorm) scanned out by the host.\n",
"// 0: not asked, 1: the host takes the formats, 2: off (asoft-scanout-10bit=0, no blob scanout, or the host refused one).\n",
"constexpr uint32_t Scan10Xr = 0x77333072, Scan10Unorm = 0x6c313072;\n",
"uint32_t scan10State;\n",
"void scan10Failed(IOReturn status) {\n",
"    if (scan10State == 2) return;\n",
"    scan10State = 2;\n",
"    IOLog(\"asoft-display: the host refused a 10-bit scanout (status %x): 10-bit frames are copied by the CPU\\n\", status);\n",
"}\n",
"void scan10Probe() {\n",
"    unsigned wanted = 1;\n",
"    PE_parse_boot_argn(\"asoft-scanout-10bit\", &wanted, sizeof wanted);\n",
"    if (!wanted) { scan10State = 2; IOLog(\"asoft-display: 10-bit scanout is off (asoft-scanout-10bit=0): 10-bit frames are copied by the CPU\\n\"); return; }\n",
"    if (!droidvm_virtio_display_blob || !boot.id) { scan10State = 2; IOLog(\"asoft-display: no blob scanout: 10-bit frames are copied by the CPU\\n\"); return; }\n",
"    struct Scan { Header h; Rect rect; uint32_t scanout, id, width, height, format, padding, strides[4], offsets[4]; };\n",
"    Scan cmd = {{0x10d, 0, 0, 0, 0, {}}, {0, 0, boot.width, boot.height}, 0, boot.id, boot.width, boot.height, Scan10Xr, 0, {uint32_t(boot.stride)}, {}};\n",
"    const IOReturn status = send(cmd);\n",
"    cmd.format = 2;\n",
"    send(cmd);\n",
"    activeResource = 0;   // present() says its scanout again\n",
"    if (status) { scan10State = 2; IOLog(\"asoft-display: the host does not take the 10-bit scanout format (status %x): 10-bit frames are copied by the CPU\\n\", status); return; }\n",
"    scan10State = 1;\n",
"    IOLog(\"asoft-display: 10-bit frames go to the virtio-gpu scanout (format %#x extended range, %#x unorm)\\n\", Scan10Xr, Scan10Unorm);\n",
"}\n",
"void worker(void *, wait_result_t) {\n")),
    ("    droidvm_virtio_display_state = 2;\n    unsigned idle = 100;\n",
     "    scan10Probe();\n    droidvm_virtio_display_state = 2;\n    unsigned idle = 100;\n"),
    // a 10-bit frame the host fails to show: the formats are off from then on (the next frame takes the CPU copy)
    ("        if (!flight.completed) native_legacy_gpu_complete(f.display, result);\n",
     "        if (result && f.scan) scan10Failed(result);\n        if (!flight.completed) native_legacy_gpu_complete(f.display, result);\n"),
    ("                native_legacy_gpu_complete(frame.display, status);\n",
     "                if (status && frame.scan && r) scan10Failed(status);\n                native_legacy_gpu_complete(frame.display, status);\n"),
    ("extern \"C\" bool droidvm_virtio_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height) {\n",
     concat!(
"static bool offerFrame(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t scan);\n",
"extern \"C\" bool droidvm_virtio_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height) {\n",
"    return offerFrame(display, memory, stride, width, height, 0);\n",
"}\n",
"// asoft (0134): a 10-bit frame (format 'w30r' or 'l10r', stride plane 0's): taken only while the host takes the formats.\n",
"extern \"C\" bool droidvm_virtio_gpu_offer10(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t format) {\n",
"    return scan10State == 1 && (format == Scan10Xr || format == Scan10Unorm) && offerFrame(display, memory, stride, width, height, format);\n",
"}\n",
"static bool offerFrame(void *display, IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height, uint32_t scan) {\n")),
    ("        pending = {service, memory, stride, width, height, droidvm_virtgpu_submitted(), droidvm_virtgpu_holds(), pid};\n",
     "        pending = {service, memory, stride, width, height, droidvm_virtgpu_submitted(), droidvm_virtgpu_holds(), pid, scan};\n"),
];

/// LegacyDisplayProbe.cpp (0134): the GPU offer takes the 10-bit formats to the virtio scanout (droidvm_virtio_gpu_offer10) and, when it does not take
/// them, answers false at once: no other consumer (the GOP presenter, the wait for the GPU) knows these format codes, so the CPU conversion runs.
/// BGRA's line is as it was. The anchor must be there exactly once.
pub const PROBE10: &[(&str, &str)] = &[
    (concat!("bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t format) {\n",
             "    offeredToVirtioDisplay=format==1 && droidvm_virtio_gpu_offer(display,memory,stride,width,height);\n",
             "    if(offeredToVirtioDisplay)return true;\n"),
     concat!("extern \"C\" bool droidvm_virtio_gpu_offer10(void *,IOMemoryDescriptor *,uint64_t,uint32_t,uint32_t,uint32_t);   // asoft (0134)\n",
             "bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t format) {\n",
             "    const bool scan10=format==0x6c313072 || format==0x77333072;   // asoft (0134): 'l10r', 'w30r'\n",
             "    offeredToVirtioDisplay=(format==1 && droidvm_virtio_gpu_offer(display,memory,stride,width,height)) ||\n",
             "                           (scan10 && droidvm_virtio_gpu_offer10(display,memory,stride,width,height,format));\n",
             "    if(offeredToVirtioDisplay)return true;\n",
             "    if(scan10)return false;\n")),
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
    // 0134: a 10-bit frame is offered to the virtio-gpu scanout like a BGRA one, with its own format code ('w30r' for the extended-range forms, plane 0
    // of 'b3a8' included, 'l10r' for the unorm one: the codes the host's SET_SCANOUT_BLOB takes); where the scanout does not take it (the host refused
    // the format, asoft-scanout-10bit=0, a frame still in flight) the offer is false and the CPU conversion below runs as before.
    ("        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {\n",
     concat!("        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,\n",
             "               packed10?(native_legacy_surface_format(surface)==0x6c313072?0x6c313072u:0x77333072u):half?halfOfferFormat():NGP_BGRX8888)) {   // asoft (0134)\n")),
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
