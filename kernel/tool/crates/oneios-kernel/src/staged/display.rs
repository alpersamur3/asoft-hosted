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
