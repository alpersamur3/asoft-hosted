//! The generators against the frozen output of the Python scripts they replaced (tests/kernelgen/golden), for
//! everything that needs no kernel build tree:
//!
//!   - the bindings and the header that come from a record in the repository alone (aes, gpu, the display's header),
//!     against the files of the Python build (golden/build);
//!   - every edit list on a made-up source (golden/synthetic/NAME.in), against what the Python script's own staging
//!     function wrote for it (NAME.out);
//!   - drivers/build.py's compile command for a made-up record;
//!   - build-record.py's record of a made-up build.
//!
//! No file of another project and none of Apple's is read. What needs compiled objects (the vtable checks, hid's,
//! net's and the display's bindings) is compared in a build tree: tests/kernelgen/compare-golden.sh.

use oneios_kernel::{build_oneios_aes, build_oneios_audio, build_oneios_display, build_oneios_gpu, build_oneios_hid, build_oneios_keystore,
                    build_oneios_net, build_record, drivers_build};
use std::path::{Path, PathBuf};

fn repo() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../..").canonicalize().expect("the repository")
}

/// A pinned external source (`NativeMobileDisplay/...`, `UniXNU-droidvm/...`): under ONEIOS_EXTERNAL when that is set,
/// else under the repository's external/. None where it is not checked out.
fn external(rel: &str) -> Option<PathBuf> {
    let root = match std::env::var_os("ONEIOS_EXTERNAL") {
        Some(dir) => PathBuf::from(dir),
        None => repo().join("external"),
    };
    let path = root.join(rel);
    path.exists().then_some(path)
}

fn golden(name: &str) -> String {
    let path = repo().join("tools/oneios-tool/tests/kernelgen/golden").join(name);
    std::fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()))
}

fn hosted(name: &str) -> PathBuf {
    repo().join("kernel/patches/oneios-hosted").join(name)
}

#[test]
fn the_aes_bindings_are_the_python_builds() {
    let (stubs, targets) = build_oneios_aes::bindings(&hosted("aes/IOAESAccelerator-24A446-v54.json")).unwrap();
    assert_eq!(stubs, golden("build/oneios-aes/IOAESAccelerator-bindings.S"));
    assert_eq!(targets, golden("build/oneios-aes/IOAESAccelerator-originals.S"));
}

#[test]
fn the_gpu_bindings_are_the_python_builds() {
    let (stubs, targets, bound) = build_oneios_gpu::bindings(&hosted("gpu/IOAcceleratorES-24A446-v54.json")).unwrap();
    assert_eq!(stubs, golden("build/oneios-gpu/adreno/accelerator/IOAcceleratorES-bindings.S"));
    assert_eq!(targets, golden("build/oneios-gpu/adreno/accelerator/IOAcceleratorES-originals.S"));
    assert_eq!(bound.len(), 3);
}

#[test]
fn the_displays_header_is_the_python_builds() {
    let abi = build_oneios_display::Abi::load(&hosted("display/legacy-display-24A446-v54.json")).unwrap();
    assert_eq!(build_oneios_display::header(&abi).unwrap(), golden("build/native-legacy-display/OriginalLegacyFramebufferABI.h"));
}

#[test]
fn the_displays_header_without_the_vsync_names_is_af739c6s() {
    // watchOS and iOS 16: the record before slots 214 and 324 got names (profile display-record legacy-display-24A446-v54-novsync.json)
    let abi = build_oneios_display::Abi::load(&hosted("display/legacy-display-24A446-v54-novsync.json")).unwrap();
    assert_eq!(build_oneios_display::header(&abi).unwrap(), golden("build/native-legacy-display/OriginalLegacyFramebufferABI-novsync.h"));
}

#[test]
fn the_discriminator_is_clangs() {
    // ptrauth_string_discriminator("isa"): the constant objc4 writes out (ISA_SIGNING_DISCRIMINATOR). The display's
    // header() checks every reviewed slot name of its record against the slot's diversity with the same function.
    assert_eq!(build_oneios_display::discriminator("isa"), 0x6ae1);
}

#[test]
fn the_probe_sources_are_the_python_builds() {
    assert_eq!(build_oneios_hid::PROBE, golden("build/oneios-hid/OneiOSHidLayoutCheck.cpp"));
    assert_eq!(build_oneios_net::PROBE, golden("build/oneios-net/OneiOSNetCheck.cpp"));
    assert_eq!(build_oneios_net::CRUMBS, golden("build/oneios-net/ionetworking-include/oneios-mbuf-crumbs.h"));
}

#[test]
fn the_edit_lists_write_what_the_python_functions_wrote() {
    let made_up = |name: &str| golden(&format!("synthetic/{name}.in"));
    let expected = |name: &str| golden(&format!("synthetic/{name}.out"));
    assert_eq!(build_oneios_aes::staged_text(made_up("aes"), "// made-up keys\n").unwrap(), expected("aes"));
    assert_eq!(build_oneios_keystore::staged_text(made_up("keystore")).unwrap(), expected("keystore"));
    assert_eq!(build_oneios_audio::staged_text(made_up("audio")).unwrap(), expected("audio"));
    assert_eq!(build_oneios_audio::staged_transport_text(made_up("audio_transport")).unwrap(), expected("audio_transport"));   // no Python original
    assert_eq!(build_oneios_hid::staged_hid(made_up("hid")).unwrap(), expected("hid"));
    // the macOS guest's set (with the pointer device) and the iOS 27 guest's (without)
    assert_eq!(build_oneios_hid::staged_transport(made_up("hid_transport"), "// made-up side keys\n", "// made-up touch time\n",
                                                  Some("// made-up pointer\n")).unwrap(),
               expected("hid_transport"));
    assert_eq!(build_oneios_hid::staged_transport(made_up("hid_transport_ios"), "// made-up side keys\n", "// made-up touch time\n", None).unwrap(),
               expected("hid_transport_ios"));
    assert_eq!(build_oneios_net::staged_text(made_up("net_transport")).unwrap(), expected("net_transport"));
    assert_eq!(build_oneios_gpu::staged_text(made_up("gpu")).unwrap(), expected("gpu"));
    assert_eq!(build_oneios_gpu::staged_3d_text(made_up("gpu3d")).unwrap(), expected("gpu3d"));   // no Python original
    assert!(build_oneios_gpu::staged_3d_text(made_up("gpu3d").repeat(2)).is_err());
    assert_eq!(build_oneios_display::staged_text(made_up("display")).unwrap(), expected("display"));
    assert_eq!(build_oneios_display::staged_text_ios(made_up("display_ios")).unwrap(), expected("display_ios"));
    assert_eq!(build_oneios_display::staged_scanout(made_up("display_scanout")).unwrap(), expected("display_scanout"));
    assert_eq!(build_oneios_display::staged_vsync(made_up("display_vsync")).unwrap(), expected("display_vsync"));
}

/// The display's vsync tick grid (staged/display.rs VSYNC, perf-s24u-120fps) fits the pinned NativeMobileDisplay:
/// its tick's cadence lines exactly once, and the staged tick keeps both cadences (the grid opt-in and the old one)
/// behind the one boot argument. Skipped where external/ is not checked out, as the codec's is.
#[test]
fn the_vsync_tick_edit_fits_the_pinned_source() {
    let Some(source) = external("NativeMobileDisplay/NativeLegacyDisplay.cpp") else {
        eprintln!("external/NativeMobileDisplay is not here: the vsync tick's edit was checked on the synthetic source only");
        return;
    };
    let made = std::fs::read_to_string(&source).unwrap();
    assert_eq!(
        made.matches("native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);").count(),
        1,
        "the tick's notify once in the pinned NativeLegacyDisplay.cpp"
    );
    let staged = build_oneios_display::staged_vsync(made).unwrap();
    assert!(staged.contains("PE_parse_boot_argn(\"sheng-vsync-grid\""), "the boot argument read once");
    assert!(staged.contains("while(vsyncNext<=now){vsyncNext+=vsyncInterval;"), "the absolute grid kept");
    assert!(staged.contains("}else{\n        native_legacy_vsync_notify"), "the old cadence kept as the else");
    // The else branch keeps the stock cadence lines (so the anchor is inside the staged text too): the transform is
    // for the pinned source only and is applied once by the build, so this asserts the shape, not idempotence.
    assert_eq!(
        staged.matches("native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);").count(),
        2,
        "the notification once per cadence"
    );
}

/// The tick on xnuhost's vsync page (staged/display.rs VSYNC_LOCK, asoft-vsync-lock) fits the pinned NativeMobileDisplay
/// after VSYNC: the four anchors once each, the page asked before the stock cadence, the beat cancelled in stopVsync, and
/// both of VSYNC's cadences still there. Skipped where the source is not checked out.
#[test]
fn the_vsync_lock_edit_fits_the_pinned_source() {
    let Some(source) = external("NativeMobileDisplay/NativeLegacyDisplay.cpp") else {
        eprintln!("external/NativeMobileDisplay is not here: the vsync lock's edit was not checked");
        return;
    };
    let made = std::fs::read_to_string(&source).unwrap();
    let staged = build_oneios_display::staged_vsync_lock(build_oneios_display::staged_vsync(made).unwrap()).unwrap();
    let ask = staged.find("if(asoft_vsync_tick(this,&NativeLegacyDisplay::asoftVsyncFired,now,vsyncNext,").expect("the page asked in vsyncTick");
    let stock = staged.find("PE_parse_boot_argn(\"sheng-vsync-grid\"").expect("VSYNC's grid opt-in kept");
    assert!(ask < stock, "the page is asked before the stock cadence");
    assert!(staged.contains("        if(!vsyncTimer)return;\n        asoft_vsync_stop();\n        vsyncTimer->cancelTimeout();\n"), "stopVsync cancels the beat");
    assert_eq!(staged.matches("static IOReturn asoftVsyncFired(").count(), 1, "one gated entry");
    assert_eq!(staged.matches("native_legacy_vsync_notify(this,now,mach_continuous_time(),").count(), 3, "a notification per cadence");
    assert!(build_oneios_display::staged_vsync_lock(staged).is_err(), "applied once: stopVsync's anchor is gone after one");
}

/// The render server's timer on xnuhost's page (staged/display.rs FRAME_INFO, asoft-vsync frame info) fits the pinned
/// NativeMobileDisplay after VSYNC_LOCK: the refresh interval passes the page, the completion reports and selector 74 ask
/// the kernel side first and keep their old answers after it, and slots 214 and 324 end at the backend guard as their
/// leaves did. Skipped where the source is not checked out.
#[test]
fn the_frame_info_edit_fits_the_pinned_source() {
    let Some(source) = external("NativeMobileDisplay/NativeLegacyDisplay.cpp") else {
        eprintln!("external/NativeMobileDisplay is not here: the frame info edit was not checked");
        return;
    };
    let made = std::fs::read_to_string(&source).unwrap();
    let locked = build_oneios_display::staged_vsync_lock(build_oneios_display::staged_vsync(made).unwrap()).unwrap();
    let staged = build_oneios_display::staged_frame_info(locked).unwrap();
    let refresh = staged.find("asoft_vsync_refresh(&interval,&machTime);").expect("the page's period asked");
    assert!(refresh < staged.find("words[0]=interval;words[1]=machTime;").unwrap(), "before the words are written");
    assert!(staged.contains("        asoft_frameinfo_retired(swap,requested);\n        if(count)*count=0;\n"), "a report per completion, the old answer kept");
    assert!(staged.contains("        if(asoft_frameinfo_supported(index,count,key,mask,&status))return status;   // asoft-vsync: Presentation_time\n        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;\n"),
            "selector 74's old answer kept after the page's");
    assert!(staged.contains("native_legacy_backend_guard(214,this,__builtin_return_address(0));"), "slot 214 guarded without the page");
    assert!(staged.contains("native_legacy_backend_guard(324,this,__builtin_return_address(0));"), "slot 324 guarded without the page");
    assert!(build_oneios_display::staged_frame_info(staged).is_err(), "applied once");
    assert!(build_oneios_display::staged_frame_info(build_oneios_display::staged_vsync(std::fs::read_to_string(&source).unwrap()).unwrap()).is_err(),
            "only after VSYNC_LOCK");
}

/// The swap's wait for the GPU's writes of its surface (staged/display.rs GPU_WAIT, G1) fits the pinned NativeMobileDisplay
/// after iOS 27's other edits: the kext is asked in kickOnce after the surface's checks and before the scanout is taken, the
/// direct scanout's fence wait and the offer stay after it, the poll is cancelled at stop, and the set applies once.
/// Skipped where the source is not checked out.
#[test]
fn the_gpu_wait_edit_fits_the_pinned_source() {
    let Some(source) = external("NativeMobileDisplay/NativeLegacyDisplay.cpp") else {
        eprintln!("external/NativeMobileDisplay is not here: the GPU wait's edit was not checked");
        return;
    };
    let made = std::fs::read_to_string(&source).unwrap();
    let before = build_oneios_display::staged_frame_info(build_oneios_display::staged_vsync_lock(
        build_oneios_display::staged_vsync(build_oneios_display::staged_legacy(made).unwrap()).unwrap()).unwrap()).unwrap();
    let staged = build_oneios_display::staged_gpu_wait(before.clone()).unwrap();
    let checks = staged.find("        if(!surface->metaCast(\"IOSurface\"))return;\n").expect("the surface's checks");
    let wait = staged.find("        if(!gpuWritten(request,surface)){transferred=true;return;}\n").expect("the wait in kickOnce");
    let scanout = staged.find("            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}\n        }\n        noteSurface(surface,memory);")
        .expect("the scanout taken for the GPU path");
    let fence = staged.find("            if(!gpuWrote(request)) {transferred=true;return;}").expect("the direct scanout's fence wait kept");
    let offer = staged.find("native_legacy_gpu_offer(this,memory,sourceStride,width,height,").expect("the offer kept");
    assert!(checks < wait && wait < scanout && scanout < fence && fence < offer, "asked after the checks, before the scanout and the offer");
    assert_eq!(staged.matches("asoft_gpu_surface_pending(").count(), 2, "declared and asked once");
    assert!(staged.contains("        if(gpuWaitTimer){gpuWaitTimer->cancelTimeout();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(gpuWaitTimer);OSSafeReleaseNULL(gpuWaitTimer);}\n"),
            "stop cancels the poll");
    assert!(staged.contains("    void gpuWaitTick() {transferred=false;kickSwapQueue();}\n"), "the poll kicks the queue again");
    assert_eq!(staged.len() - before.len(), oneios_kernel::staged::display::GPU_WAIT.iter().map(|(a, r)| r.len() - a.len()).sum::<usize>(),
               "nothing but the five insertions");
    assert!(build_oneios_display::staged_gpu_wait(staged).is_err(), "applied once");
}

/// The refresh range edit (staged/display.rs LEGACY, fix/s24-fps-heat-camera) fits the pinned NativeMobileDisplay.
/// Skipped where the source is not checked out.
#[test]
fn the_refresh_range_edit_fits_the_pinned_source() {
    let Some(source) = external("NativeMobileDisplay/NativeLegacyDisplay.cpp") else {
        eprintln!("NativeMobileDisplay is not here: the refresh range's edit was not checked");
        return;
    };
    let made = std::fs::read_to_string(&source).unwrap();
    let staged = build_oneios_display::staged_legacy(made.clone()).unwrap();
    assert!(staged.contains("PE_parse_boot_argn(\"sheng-vsync-min\""));
    assert_eq!(staged.matches("sheng-vsync-min").count(), 1);
    assert!(staged.contains("words[2]=longest;words[3]=longestTime;"));
    // a source without the anchor stops the generator
    assert!(build_oneios_display::staged_legacy(made.replace("if(fixed || locked==1){", "if(fixed){")).is_err());
}

/// The framebuffer's dot pitch (staged/display.rs DOT_PITCH, 0131) on a made-up source that has the two anchors once: the
/// stated density is asked before the class's own code, which stays as it was; a source with either anchor gone or doubled
/// stops the generator.
#[test]
fn the_dot_pitch_edit_asks_the_stated_density_first() {
    let own = "        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;\n";
    let made = format!(
        "extern \"C\" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);\n\
         class X {{\n    IOReturn getDotPitch(uint32_t *pitch) override {{\n        if(!pitch)return kIOReturnBadArgument;\n{own}        return kIOReturnNotFound;\n    }}\n}};\n"
    );
    let staged = build_oneios_display::staged_dot_pitch(made.clone()).unwrap();
    assert_eq!(staged.matches("asoft_display_dot_pitch").count(), 2, "declared once, asked once");
    let declared = staged.find("extern \"C\" bool asoft_display_dot_pitch(uint32_t *);").expect("the declaration");
    let asked = staged.find("if(asoft_display_dot_pitch(pitch))return kIOReturnSuccess;").expect("the question");
    let checked = staged.find("if(!pitch)return kIOReturnBadArgument;").expect("the null check");
    let own_code = staged.find(own).expect("the class's own code, unchanged");
    assert!(declared < checked && checked < asked && asked < own_code, "null check, then the stated density, then the class's own code");
    // what is not the two edits is as it was
    assert_eq!(staged.replace("extern \"C\" bool asoft_display_dot_pitch(uint32_t *);\n", "").lines().count() - 1, made.lines().count());
    assert!(build_oneios_display::staged_dot_pitch(made.replace(own, "")).is_err(), "the class's own code gone");
    assert!(build_oneios_display::staged_dot_pitch(made.repeat(2)).is_err(), "the anchors twice");
    assert!(build_oneios_display::staged_dot_pitch(made.replace("native_legacy_gop_mapping_observed", "x")).is_err(), "the declaration anchor gone");
}

/// The same edit on the pinned NativeMobileDisplay: both anchors exactly once. Skipped where it is not checked out.
#[test]
fn the_dot_pitch_edit_fits_the_pinned_source() {
    let Some(source) = external("NativeMobileDisplay/NativeLegacyDisplay.cpp") else {
        eprintln!("NativeMobileDisplay is not here: the dot pitch's edit was not checked");
        return;
    };
    let made = std::fs::read_to_string(&source).unwrap();
    let staged = build_oneios_display::staged_dot_pitch(made.clone()).unwrap();
    assert_eq!(staged.matches("asoft_display_dot_pitch").count(), 2);
    assert!(staged.contains("if(asoft_display_dot_pitch(pitch))return kIOReturnSuccess;"));
    // it composes with the other two edits in the order the build applies them
    let all = build_oneios_display::staged_dot_pitch(build_oneios_display::staged_vsync(build_oneios_display::staged_legacy(made).unwrap()).unwrap()).unwrap();
    assert_eq!(all.matches("asoft_display_dot_pitch").count(), 2);
}

/// The scanout worker's edit (staged/display.rs SCANOUT, upstream 98977e93) fits the pinned Droid-VM source: its anchor
/// once, the staged line once, the old line gone. Skipped where the source is not checked out.
#[test]
fn the_scanout_edit_fits_the_pinned_source() {
    let Some(source) = external("UniXNU-droidvm/package/DroidVMVirtioGpuDisplay.cpp") else {
        eprintln!("UniXNU-droidvm is not here: the scanout worker's edit was not checked");
        return;
    };
    let old = "        if (!pending.memory && !bootDirty) {\n";
    let new = "        if (!pending.memory && !bootDirty && !inFlight) {\n";
    let made = std::fs::read_to_string(&source).unwrap();
    assert_eq!(made.matches(old).count(), 1, "the anchor once in the pinned DroidVMVirtioGpuDisplay.cpp");
    let staged = build_oneios_display::staged_scanout(made).unwrap();
    assert_eq!(staged.matches(new).count(), 1);
    assert_eq!(staged.matches(old).count(), 0);
}

/// iOS 27's virtio display (staged/display.rs VIRTIO_DISPLAY, then SCANOUT) fits the pinned Droid-VM source: every anchor once,
/// the 2D resource made in its scanout format, the half-float offer open to the 2D device the engine names. Skipped where the
/// source is not checked out.
#[test]
fn the_half_float_2d_edit_fits_the_pinned_source() {
    let Some(source) = external("UniXNU-droidvm/package/DroidVMVirtioGpuDisplay.cpp") else {
        eprintln!("UniXNU-droidvm is not here: iOS 27's virtio display edit was not checked");
        return;
    };
    let made = std::fs::read_to_string(&source).unwrap();
    let staged = build_oneios_display::staged_scanout(build_oneios_display::staged_virtio(made).unwrap()).unwrap();
    assert_eq!(staged.matches("r.id, r.format ? r.format : 2u, uint32_t(stride / asoft_scanout_bytes(r.format)), height};").count(), 1);
    assert_eq!(staged.matches("uint32_t(stride / 4)").count(), 0, "no 2D resource is made at 4 bytes a pixel whatever its format");
    assert_eq!(staged.matches("(droidvm_virtio_display_blob || asoft_display_half_2d()) &&").count(), 1);
    assert_eq!(staged.matches("extern \"C\" bool asoft_display_half_2d(void);").count(), 1);
    assert_eq!(staged.matches("        if (!pending.memory && !bootDirty && !inFlight) {\n").count(), 1);
}

#[test]
fn the_software_aes_keys_add_fairplays_key() {
    // 2026-11-18: FairPlayIOKit asks for hardware key 0x899; Droid-VM's list has only AppleImage4's 0x8a4
    let keys = "// keys\nstatic bool droidvmHardwareKey(unsigned selector) { return selector == 0x8a4; }\n\nstatic int x;\n";
    let staged = build_oneios_aes::oneios_keys(keys.to_string()).unwrap();
    assert!(staged.contains("{ return selector == 0x8a4 || selector == 0x899; }\n\nstatic int x;\n"));
    assert!(build_oneios_aes::oneios_keys(staged).is_err());          // applied once: the anchor is gone
    assert!(build_oneios_aes::oneios_keys("// other keys\n".to_string()).is_err());
}

#[test]
fn the_macs_software_aes_keys_add_the_uid_key() {
    // 2026-12-01: macOS's AppleVirtualPlatformXART asks for 0x7d0 (UID, 256 bits); 0x7d1 must stay unsupported
    let keys = "// keys\nstatic bool droidvmHardwareKey(unsigned selector) { return selector == 0x8a4; }\n\nstatic int x;\n";
    let staged = build_oneios_aes::mac_keys(build_oneios_aes::oneios_keys(keys.to_string()).unwrap()).unwrap();
    assert!(staged.contains("{ return selector == 0x8a4 || selector == 0x899 || selector == 0x7d0; }\n\nstatic int x;\n"));
    assert!(!staged.contains("0x7d1"));
    assert!(build_oneios_aes::mac_keys(staged).is_err());             // applied once
    assert!(build_oneios_aes::mac_keys(keys.to_string()).is_err());    // only after oneios_keys
}

#[test]
fn the_contact_identifier_is_a_free_one_of_1_to_28_and_the_pointer_gets_29() {
    // hid, 2026-11-12 (a6346c1): backboardd drops a touch whose identifier is 30 or more (MAX_PATH_COUNT)
    let staged = golden("synthetic/hid_transport.out");
    assert!(staged.contains("uint8_t id = 29;\n"));
    assert!(staged.contains("oneios_next_id = c >= 28 ? 1 : (uint8_t)(c + 1);\n"));
    assert!(!staged.contains("% 120"));
}

#[test]
fn the_buttons_descriptor_has_a_consumer_control_collection_for_variants_1_and_2() {
    // hid, 2026-11-23: iOS 27 took the one boot-keyboard collection as a hardware keyboard (eventSource externalKeyboard), and the side key
    // (Consumer / Power) never reached SpringBoard. Variants 1 and 2 of asoft-hid-buttons describe report 2 in a Consumer Control collection.
    let staged = golden("synthetic/hid.out");
    assert!(staged.contains("    0x05,0x0c,0x09,0x01,0xa1,0x01,0x85,0x02,\n    0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x15,0x00,0x25,0x01,\n"));
    assert!(staged.contains("if(oneios_hid_buttons_variant==0){size=sizeof(descriptor);memcpy(combined,descriptor,size);}\n"));
    assert!(staged.contains("else{size=sizeof(descriptorConsumer);memcpy(combined,descriptorConsumer,size);}\n"));
}

#[test]
fn an_anchor_that_is_gone_stops_the_generator() {
    let error = build_oneios_keystore::staged_text("namespace {\n".to_string()).unwrap_err().to_string();
    assert_eq!(error, "build-oneios-keystore: NativeKeyStoreEvents.cpp no longer has exactly one default: break;");
    let twice = golden("synthetic/net_transport.in").repeat(2);
    assert!(build_oneios_net::staged_text(twice).unwrap_err().to_string().starts_with("build-oneios-net: DroidVMVirtioNet.c no longer has exactly one 'if ("));
}

#[test]
fn the_compile_command_is_drivers_build_pys() {
    let record = drivers_build::record(&repo().join("tools/oneios-tool/tests/kernelgen/golden/synthetic"), "command.record.json").unwrap();
    for kind in ["c", "cpp"] {
        let command = drivers_build::command(Path::new("/REPO/drivers"), &record, Path::new(&format!("/s/b.{kind}")), Path::new("/o/b.o"));
        let list = format!("[{}]\n", command.iter().map(|part| format!("\"{part}\"")).collect::<Vec<_>>().join(", "));
        assert_eq!(list, golden(&format!("synthetic/command.{kind}.json")));
    }
}

/// The made-up build of the frozen record: a checkout with one patch and one UniXNU patch, a work directory with a
/// made-up kernel, its inputs, its configuration, UniXNU's record and two archives' listings.
fn made_up_build(root: &Path) -> PathBuf {
    let write = |path: PathBuf, data: &[u8]| {
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        std::fs::write(path, data).unwrap();
    };
    write(root.join("kernel/patches/unixnu/0001-made-up.patch"), b"a made-up UniXNU patch\n");
    write(root.join("kernel/patches/a.patch"), b"x");
    let work = root.join("out/kernel/unixnu/oneios/ios-test/oneios_test");
    write(work.join("kernel/kernel.macho"), &build_record::fake_kernel());
    write(work.join("kernel/kernel.json"), br#"{"kernelcache_kexts_added": false, "prelink_skipped": true}"#);
    let inputs = format!(r#"{{"commit": "{}", "patches": [{{"path": "{}", "sha256": "2d711642b726b04401627ca9fbac32f5c8530fb1903cc4db02258717921a4881"}}]}}"#,
                         "c".repeat(40), root.join("kernel/patches/a.patch").display());
    write(work.join("xnu-inputs.json"), inputs.as_bytes());
    write(work.join(".config"), b"CONFIG_XNU_ARMCPU=y\n# a comment\nCONFIG__XNU_VERSION=\"12377.121.6\"\nCONFIG_NAME=\"a b\"\nCONFIG_XNU_SOURCE_CORECRYPTO14=y\n");
    write(work.join("tree/build/oneios-board/objects.json"), br#"{"sources": [{"path": "external/x.c", "universe": "mach", "sha256": "ab"}]}"#);
    write(work.join("tree/build/oneios-drivers/objects.json"),
          br#"{"records": "r", "sources": [{"path": "drivers/a.c", "universe": "mach", "sha256": "cd"}]}"#);
    work
}

#[test]
fn the_build_record_is_build_record_pys() {
    use oneios_common::pyjson::{self, Value};
    let root = std::env::temp_dir().join(format!("oneios-kernel-golden-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&root);
    std::fs::create_dir_all(&root).unwrap();
    let root = root.canonicalize().unwrap();
    let work = made_up_build(&root);
    let out = root.join("out/kernel");
    build_record::finish(&root, "linux", &work, "oneios_test_defconfig", &out).unwrap();
    let target = out.join("current").canonicalize().unwrap();
    // the machine's part (the compiler's and the linker's versions) and the checkouts' commits are not frozen
    let record = pyjson::load(target.join("xnu.macho.build.json")).unwrap();
    let Value::Dict(items) = record else { panic!("the record is no object") };
    let kept = Value::Dict(items.into_iter().filter(|(key, _)| key != "host" && key != "sources").collect());
    assert_eq!(pyjson::dumps(&kept, Some(2), false) + "\n", golden("synthetic/build-record.json"));
    assert_eq!(std::fs::read_to_string(target.join("series.txt")).unwrap(), golden("synthetic/build-record.series.txt"));
    assert_eq!(std::fs::read(target.join("xnu.macho")).unwrap(), build_record::fake_kernel());
    let _ = std::fs::remove_dir_all(&root);
}

/// The refused surface's line (staged/display.rs REFUSED, 0162) on a made-up probe with the two anchors once: the call stays inside
/// the function and follows the stores of the numbers; either anchor gone or doubled stops the generator.
#[test]
fn the_refused_surface_edit_says_the_surface() {
    let store = "    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;\n";
    let made = format!("#include \"DroidVMVirtioGpu.h\"\nvoid native_legacy_surface_rejected(uint64_t width,uint64_t height,uint32_t format,uint32_t planes,uint64_t stride,uint64_t allocation,uint64_t bytes) {{\n{store}}}\n");
    let staged = build_oneios_display::staged_refused(made.clone()).unwrap();
    assert_eq!(staged.matches("oneios_display_surface_refused").count(), 2, "declared once, called once");
    assert!(staged.find("extern \"C\" void oneios_display_surface_refused").unwrap() < staged.find("void native_legacy_surface_rejected").unwrap());
    assert!(staged.find(store).unwrap() < staged.find("oneios_display_surface_refused(width,height,format,planes,stride,allocation,bytes);").unwrap());
    assert!(build_oneios_display::staged_refused(made.replace(store, "")).is_err(), "the stores gone");
    assert!(build_oneios_display::staged_refused(made.repeat(2)).is_err(), "the anchors twice");
    assert!(build_oneios_display::staged_refused(made.replace("DroidVMVirtioGpu.h", "x.h")).is_err(), "the include gone");
}

/// The 10-bit packed formats (staged/display.rs PACKED10, 0162) on a made-up NativeLegacyDisplay.cpp that has the five anchors once:
/// BGRA and the half-float form are taken as before, the new formats never go to the direct flip or the GPU offer, and a source with any
/// anchor gone or doubled stops the generator.
#[test]
fn the_packed10_edit_keeps_the_other_formats_and_routes_the_new_ones_to_the_cpu() {
    let made = concat!(
        "static inline bool nativeScanoutFormat(uint32_t format,uint32_t planes) {return nativeBgra(format,planes) || nativeHalf(format,planes);}\n",
        "            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;\n",
        "        uint64_t sourceStride=native_legacy_surface_stride(surface);\n",
        "!native_legacy_surface_bounds(width,height,sourceStride,allocation,memory->getLength()) ||\n",
        "                       native_legacy_surface_bounds(width,height,native_legacy_surface_stride(surface),\n                           native_legacy_surface_allocation(surface),memory->getLength())) {\n",
        "        const bool half=nativeHalf(native_legacy_surface_format(surface),native_legacy_surface_planes(surface));\n",
        "        if(directOn && !half && !gpuBypass && latchRequest)stat(5);\n",
        "        if(directOn && !half && !gpuBypass && !latchRequest) {\n",
        "        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height,half?halfOfferFormat():NGP_BGRX8888)) {\n",
        "        if(half) {\n",
        "            if(!convertHalfRows(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,\n",
        "                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height)) {\n",
    ).to_string();
    let staged = build_oneios_display::staged_packed10(made.clone()).unwrap();
    assert!(staged.contains("nativeBgra(format,planes) || nativeHalf(format,planes) || nativePacked10(format,planes)"));
    assert!(staged.contains("format==0x6c313072 || format==0x77333072") && staged.contains("format==0x62336138"), "l10r, w30r and b3a8");
    assert_eq!(staged.matches("&& !packed10 &&").count(), 3, "the two direct-flip lines and the GPU offer");
    assert!(staged.contains("if(half || packed10) {"));
    assert!(staged.contains("if(packed10){droidvm_virtio_gpu_boot_dirty();oneios_display_frame_seen(0,width,height);}"), "the CPU copy tells the scanout");
    assert!(staged.find("droidvm_virtio_gpu_boot_dirty();oneios_display_frame_seen").unwrap() > staged.find("transferred=true;").unwrap());
    assert!(staged.contains("oneios_display_plane0_stride(native_legacy_surface_format(surface)"), "the transfer's stride is plane 0's");
    assert_eq!(staged.matches("oneios_display_surface_fits(").count(), 3, "declared once, asked in the transfer and in the validator");
    assert!(!staged.contains("native_legacy_surface_bounds("), "no plain bounds check left on the source surface");
    assert!(staged.contains("half?convertHalfRows(") && staged.contains(":oneios_display_convert_packed10("));
    for gone in ["        if(half) {\n", "nativeScanoutFormat(uint32_t format,uint32_t planes)", "stat(5);\n", "NGP_BGRX8888)) {\n"] {
        assert!(build_oneios_display::staged_packed10(made.replacen(gone, "", 1)).is_err(), "anchor gone: {gone}");
    }
    assert!(build_oneios_display::staged_packed10(made.repeat(2)).is_err(), "the anchors twice");
}

/// A made-up source with every anchor of the lists once, for lists that have no Python original.
fn anchors(lists: &[&[(&str, &str)]]) -> String {
    lists.iter().flat_map(|list| list.iter()).map(|(anchor, _)| anchor.to_string() + "\n").collect()
}

#[test]
fn a_foldables_inner_panel_edits() {
    use oneios_kernel::staged::{fold_display::{INNER, INNER_SCANOUT}, fold_hid};
    for (list, edit) in [(INNER, build_oneios_display::staged_inner as fn(String) -> anyhow::Result<String>),
                         (INNER_SCANOUT, build_oneios_display::staged_inner_scanout)] {
        let text = edit(anchors(&[list])).unwrap();
        assert!(list.iter().all(|(_, new)| text.contains(new)));
        assert!(edit(anchors(&[list]).repeat(2)).is_err());   // an anchor twice stops the build
        assert!(edit(anchors(&[&list[1..]])).is_err());       // and one that is gone
    }
    let (transport, hid) = (anchors(&[fold_hid::INNER_TRANSPORT]), anchors(&[fold_hid::INNER_HID]));
    let (transport, hid, names) = build_oneios_hid::staged_inner(transport, hid).unwrap();
    assert!(transport.contains("/arm-io/asoft-inner-input-%u") && !transport.contains("/arm-io/input-%u"));
    assert!(hid.contains("class ASoftInnerTouch : public IOHIDDevice") && !hid.contains("NativeHidInput"));
    assert_eq!(names.matches("#define ").count(), fold_hid::NAMES.len());
    // No two names of the copies are one, and none is a name of the first pair.
    let own: std::collections::BTreeSet<_> = fold_hid::NAMES.iter().map(|(_, own)| own).collect();
    assert_eq!(own.len(), fold_hid::NAMES.len());
    assert!(fold_hid::NAMES.iter().all(|(name, own)| own.starts_with("asoft_inner_") && !name.starts_with("asoft_inner_")));
}

#[test]
fn the_24c69_record_names_the_framebuffer_id() {
    // Slot 265, a constant 17 in the family: the inner panel's object answers 18 (staged/fold_display.rs).
    let abi = build_oneios_display::Abi::load(&hosted("display/legacy-display-24C69-v54.json")).unwrap();
    let header = build_oneios_display::header(&abi).unwrap();
    assert!(header.contains("#define NATIVE_LEGACY_FRAMEBUFFER_ID 1") && header.contains("virtual uint32_t framebufferId();"));
    assert!(header.contains("#define framebufferId opaque265_106590"));
}
