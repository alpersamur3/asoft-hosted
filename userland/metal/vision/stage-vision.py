#!/usr/bin/env python3
"""What a visionOS build changes in the staged copy of the kernel base's build scripts (userland/metal/vision/build.sh, after
`oneios-tool ios metal-stage-edit`). Each edit says what it is and fails when the line it edits is not there exactly once.

  stage-vision.py STAGED_ROOT [MESA_PATCHES_DIR] [REPO]

The iOS recipe is not edited: these are edits of the staged copy under METAL_WORK only. The target triple the two scripts
hard-code (arm64e-apple-ios27.0) is read from IOS_TARGET instead (scripts/ios/env.sh: arm64e-apple-xros27.0 for visionOS);
without IOS_TARGET they keep it. The watch recipe's WatchThreadApi.h is not needed: the macOS SDK marks thread_suspend,
thread_get_state and thread_resume unavailable on watchOS only.
"""
import sys
from pathlib import Path

root = Path(sys.argv[1])
mine = Path(sys.argv[2]) if len(sys.argv) > 2 else None
repo = Path(sys.argv[3]) if len(sys.argv) > 3 else None


def edit(path, pairs):
    p = root / path
    text = p.read_text()
    for old, new, why in pairs:
        if text.count(old) != 1:
            sys.exit(f'vision-metal: {path} has {text.count(old)} of {old!r}, not 1')
        text = text.replace(old, new)
        print(f'vision-metal: staged {path}: {why}')
    p.write_text(text)


TRIPLE = "os.environ.get('IOS_TARGET', 'arm64e-apple-ios27.0')"
edit('scripts/build-turnip-darwin.py', [
    ("triple = 'arm64e-apple-ios27.0' if args.target == 'ios27' else 'arm64-apple-ios17.0'",
     f"triple = {TRIPLE} if args.target == 'ios27' else 'arm64-apple-ios17.0'",
     'the Mesa cross file takes the clang target from IOS_TARGET'),
])
edit('scripts/build-adreno-metal-plugin.py', [
    ("'arm64e-apple-ios27.0' if IOS27 else 'arm64-apple-ios17.0'",
     "__import__('os').environ.get('IOS_TARGET', 'arm64e-apple-ios27.0') if IOS27 else 'arm64-apple-ios17.0'",
     'the plug-in, RustPacBoundary and the probe daemon are compiled for IOS_TARGET'),
])

# This target's own Mesa patches (MESA_PATCHES_DIR/*.patch, in name order) are recorded in the pins' list after the others: the
# Turnip script refuses a Mesa tree that the recorded patches do not reconstruct (scripts/mesa_patch_identity.py).
if mine and mine.is_dir():
    import json, shutil
    pins_path = root / 'scripts/data/adreno-compiler-inputs.json'
    pins = json.loads(pins_path.read_text())
    for patch in sorted(mine.glob('*.patch')):
        entry = 'patches/mesa/' + patch.name
        (root / 'patches/mesa').mkdir(parents=True, exist_ok=True)
        shutil.copy(patch, root / entry)
        if entry not in pins['patches']:
            pins['patches'].append(entry)
            print(f'vision-metal: staged scripts/data/adreno-compiler-inputs.json: patch {entry} recorded')
    pins_path.write_text(json.dumps(pins, indent=2) + '\n')

# A tree with userland/metal/ShaderCacheRow.inc has its stage edit (oneios-ios metal.rs, pool_row_edits) declare and call
# asoft_shcache_row_start next to the command pool row's start. The oneios-tool binary at hand may be an older one: make the
# same three edits here, once.
if repo and (repo / 'userland/metal/ShaderCacheRow.inc').is_file():
    pl = root / 'drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm'
    text = pl.read_text()
    if 'asoft_shcache_row_start(gpu->port)' not in text:
        for old, new in (
            ('extern "C" void oneios_gpu_pool_row_start(unsigned port);   // CommandPoolRow.inc (OneiOS)\n',
             'extern "C" void oneios_gpu_pool_row_start(unsigned port);   // CommandPoolRow.inc (OneiOS)\nextern "C" void asoft_shcache_row_start(unsigned port);   // ShaderCacheRow.inc (ASoftware)\n'),
            ('        oneios_gpu_pool_row_start(gpu->port);\n', '        oneios_gpu_pool_row_start(gpu->port);\n        asoft_shcache_row_start(gpu->port);\n'),
            ('        oneios_gpu_pool_row_start(port);\n', '        oneios_gpu_pool_row_start(port);\n        asoft_shcache_row_start(port);\n'),
        ):
            if text.count(old) != 1:
                sys.exit(f'vision-metal: NativeAdrenoMetalPlugin.mm has {text.count(old)} of {old!r}, not 1')
            text = text.replace(old, new)
        pl.write_text(text)
        print('vision-metal: staged NativeAdrenoMetalPlugin.mm: the shader cache row start declared and called (as the newer stage edit does)')

# The plug-in's own text: its failure rows name the Turnip build's last start-up step (VisionVirtgpu.inc's visionTurnipNote), and the
# place where the device is made says once when the constructor's TU_DARWIN_VIRTGPU chose the route (visionRouteNote). Both functions
# are defined at the end of the file (the include is appended there); their declarations go before the first use.
VISION_EDITS = (
    ('snprintf(text, sizeof text, "PUB no device: %.40s", nmb_last_error());',
     'snprintf(text, sizeof text, "PUB %.22s | %.30s", visionTurnipNote(), nmb_last_error());'),
    # the client's failure rows go through clientFailure: its "no-device" and "no-cachedir" rows get the note in front of the reason
    # (the call's own line stays as it is: the plug-in script anchors on it)
    ('static void clientFailure(unsigned port, const char *step, const char *detail) {\n    if (Gpu *gpu = makeGpu(port)) {\n',
     'static void clientFailure(unsigned port, const char *step, const char *detail) {\n    if (Gpu *gpu = makeGpu(port)) {\n'
     '        std::string visionMerged;\n'
     '        if (!strncmp(step, "no-", 3)) {visionMerged = std::string(visionTurnipNote()) + " | " + (detail ? detail : ""); detail = visionMerged.c_str();}\n'),
    ('        gpu->mark(0x6802);\n', '        gpu->mark(0x6802);\n        visionRouteNote(gpu->port);\n'),
    ('    if (device) {\n        gClientPort = port;\n', '    if (device) {\n        visionRouteNote(port);\n        gClientPort = port;\n'),
    # kit 56: the iOS plug-in's own rows follow the census switch. Only rows go: the pool thread still trims Turnip's cache, the
    # shader cache itself is the bridge's. CP, GM and RP rows go through oneiosRow; the memory thread (MM, a walk of the task's
    # regions a row) and the boot and shader cache rows' threads are not started.
    ('static void oneiosRow(Gpu &gpu, const char *row) {\n', 'static void oneiosRow(Gpu &gpu, const char *row) {\n    if (!visionCensusRows()) return;\n'),
    ('    if (!memoryStarted.exchange(true)) std::thread(oneiosMemoryRows, gpu).detach();\n',
     '    if (visionCensusRows() && !memoryStarted.exchange(true)) std::thread(oneiosMemoryRows, gpu).detach();\n'),
    ('    if (!&nmb_shcache_row) return;\n', '    if (!&nmb_shcache_row || !visionCensusRows()) return;\n'),
    ('        if (device && i == 2)\n            if (Gpu *gpu = makeGpu(port)) {\n', '        if (device && i == 2 && visionCensusRows())\n            if (Gpu *gpu = makeGpu(port)) {\n'),
)
# Binary archives (NativeBridgeMetalFrontend.mm). visionOS's RenderServer (FusedDepth's BaseCompute, RSRenderer init) builds an
# MTLBinaryArchive from Apple's precompiled archive file when the device says Apple7 and aborts when the archive is nil. An archive
# the bridge will not make from that file is given empty instead (a lookup in it misses and the pipeline is made from its function, as
# with any miss: the bridge reads neither an archive nor MTLPipelineOptionFailOnBinaryArchiveMiss when it makes a pipeline). An archive
# made from a file never writes over it: serializeToURL: to the file the archive was made from is ignored (it answers YES), since the
# bridge's serialize writes an empty file at the path it is given.
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('@"native-metal: binary archive refused",@"native-metal: texture layouts are"]',
     '@"native-metal: binary archive refused",@"native-metal: binary archive ",@"native-metal: texture layouts are"]',
     'the notes of an archive given empty are harmless problems'),
    ('@interface NBBinaryArchive : NBObject\n@property(nonatomic) NmbBinaryArchive *handle;\n',
     '@interface NBBinaryArchive : NBObject\n@property(nonatomic) NmbBinaryArchive *handle;\n'
     '@property(nonatomic,copy) NSString *sourcePath;   // the file it was made from (a file is never written over by serializeToURL:)\n',
     'an archive remembers the file it was made from'),
    ('- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {\n if(!url.isFileURL){if(error)*error=nbError(@"a file URL is required");return NO;}\n',
     '- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {\n if(!url.isFileURL){if(error)*error=nbError(@"a file URL is required");return NO;}\n'
     ' if(_sourcePath) {\n'
     '  NSString *target=[[url URLByResolvingSymlinksInPath] path],*source=[[NSURL fileURLWithPath:_sourcePath] URLByResolvingSymlinksInPath].path;\n'
     '  if([target isEqualToString:source] || [url.path isEqualToString:_sourcePath]) {\n'
     '   static std::atomic<int> told{0};\n'
     '   if(told.fetch_add(1)<8)NBLOG(@"native-metal: binary archive %@ is not written over: serializing it to its own file is ignored",_sourcePath.lastPathComponent);\n'
     '   if(error)*error=nil;return YES;\n'
     '  }\n'
     ' }\n',
     'serializeToURL: to the file an archive was made from is ignored'),
    (' NmbBinaryArchive *handle=nmb_binary_archive_new(gDevice,d.url?d.url.fileSystemRepresentation:nullptr);\n if(!handle)return failWith<id<MTLBinaryArchive>>(error,@"binary archive",nil);\n NBBinaryArchive *archive=[NBBinaryArchive new];archive.handle=handle;if(error)*error=nil;return (id<MTLBinaryArchive>)archive;\n',
     ' const char *path=d.url?d.url.fileSystemRepresentation:nullptr;\n'
     ' NmbBinaryArchive *handle=nmb_binary_archive_new(gDevice,path);\n'
     ' if(!handle && path) {\n'
     '  // A file the bridge will not take (Apple\'s precompiled archive on this GPU): an empty archive, told once for each file.\n'
     '  NSString *why=lastError(),*name=d.url.lastPathComponent;\n'
     '  static NSMutableSet *told;static std::mutex toldLock;bool first=false;\n'
     '  {std::lock_guard<std::mutex> lock(toldLock);if(!told)told=[NSMutableSet new];if(![told containsObject:d.url.path]){[told addObject:d.url.path];first=true;}}\n'
     '  if(first)NBLOG(@"native-metal: binary archive %@ not readable on this GPU: an empty archive is given (%@)",name,why);\n'
     '  handle=nmb_binary_archive_new(gDevice,nullptr);\n'
     ' }\n'
     ' if(!handle)return failWith<id<MTLBinaryArchive>>(error,@"binary archive",nil);\n'
     ' NBBinaryArchive *archive=[NBBinaryArchive new];archive.handle=handle;if(path)archive.sourcePath=d.url.path;if(error)*error=nil;return (id<MTLBinaryArchive>)archive;\n',
     'an archive the bridge will not make from a file is made empty'),
])
# MTLGPUFamilyMac1 for FusedDepth. RealityKit's passthrough provider (FusedDepth.framework, in backboardd) asks supportsFamily:2001 as
# its "non uniform threadgroup" probe and aborts ("Device must support non uniform threadgroup") when it is false; rt's families are
# Apple1 to Apple5 and Common1 to Common3. The edit is made in the staged build script's text of the plug-in's per-caller family
# answers (the script adds them to the frontend), in the three places its other callers are.
edit('scripts/build-adreno-metal-plugin.py', [
    (r"""     'enum FamilyCaller {FamilyCallerOther,FamilyCallerRenderBox,FamilyCallerWebGPU,FamilyCallerANGLE};\n'""",
     r"""     'enum FamilyCaller {FamilyCallerOther,FamilyCallerRenderBox,FamilyCallerWebGPU,FamilyCallerANGLE,FamilyCallerFusedDepth};\n'""",
     'a FamilyCallerFusedDepth kind'),
    (r"""     '  else if(strstr(caller.dli_fname,"/libANGLE-shared.dylib"))kind=FamilyCallerANGLE;\n'""" + '\n',
     r"""     '  else if(strstr(caller.dli_fname,"/libANGLE-shared.dylib"))kind=FamilyCallerANGLE;\n'""" + '\n'
     r"""     '  else if(strstr(caller.dli_fname,"/FusedDepth.framework/"))kind=FamilyCallerFusedDepth;\n'""" + '\n',
     'FusedDepth.framework is a family caller'),
    (r"""     'static BOOL familyForCaller(id self,SEL _cmd,NSInteger family) {\n'""" + '\n',
     r"""     '// FusedDepth (FusedDepth.framework, RealityKit\'s passthrough provider in backboardd) asks MTLGPUFamilyMac1 (2001) only as its "non\n'
     '// uniform threadgroup" probe (BaseCompute\'s constructor asserts "Device must support non uniform threadgroup"). This device does\n'
     '// non-uniform dispatch (dispatchThreads:threadsPerThreadgroup: is implemented), so FusedDepth alone is told Mac1; the other rows Mac1\n'
     '// implies (BC textures and the like) are not claimed for anyone else, and its Apple7 probe, which picks Apple\'s precompiled binary\n'
     '// archive, stays false.\n'""" + '\n'
     r"""     'static BOOL familyForCaller(id self,SEL _cmd,NSInteger family) {\n'""" + '\n'
     r"""     ' if(family==2001 && familyCaller(__builtin_return_address(0))==FamilyCallerFusedDepth)return YES;   // MTLGPUFamilyMac1\n'""" + '\n',
     'FusedDepth is told MTLGPUFamilyMac1'),
])
# Shared textures (wakeboardd, visionOS's compositor server). It makes every swapchain texture with -newSharedTextureWithDescriptor: and
# fails ("Can't initialize intermission", Code=-1000) on nil, then names the texture's owner with -setOwnerWithIdentity: (zero is success;
# the plug-in answered KERN_NOT_SUPPORTED, 46, to every resource) and takes the IOSurface from -iosurface or -newSharedTextureHandle. The
# methods are in userland/metal/vision/SharedTexture.inc (texture side) and SharedTextureDevice.inc (device side), inserted before and into
# NBDeviceMethods. Anchors are text the plug-in script does not edit.
if not repo:
    sys.exit('vision-metal: stage-vision.py needs the repo (third argument) for SharedTexture.inc')
shared_texture = (repo / 'userland/metal/vision/SharedTexture.inc').read_text()
shared_texture = shared_texture.replace('ASOFT_FAM_DEFAULT_TOKEN', __import__('os').environ.get('VISION_FAM_DEFAULT', '0'))   # kit 34: the baked default of asoft-fam
shared_texture = (repo / 'userland/metal/vision/ShareLogic.inc').read_text() + shared_texture   # its plain C++ part, in front
shared_texture += (repo / 'userland/metal/vision/Passthrough.inc').read_text()   # the camera in place of the room, behind it
shared_texture += (repo / 'userland/metal/vision/FrameTraceLogic.inc').read_text() + (repo / 'userland/metal/vision/FrameTrace.inc').read_text()   # the frame trace
shared_texture += (repo / 'userland/metal/vision/RefusalLogic.inc').read_text() + (repo / 'userland/metal/vision/Refusal.inc').read_text()   # why a command buffer was refused
shared_device = (repo / 'userland/metal/vision/SharedTextureDevice.inc').read_text()
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('@"native-metal: binary archive ",@"native-metal: texture layouts are"]',
     '@"native-metal: binary archive ",@"native-metal: shared texture served",@"native-metal: texture layouts are"]',
     'a shared texture served as a plain one is a harmless note'),
    ('- (int)setOwnerWithIdentity:(unsigned)identity {(void)identity;return 46; /* KERN_NOT_SUPPORTED */} \\\n',
     '- (int)setOwnerWithIdentity:(unsigned)identity {(void)identity;return 0; /* KERN_SUCCESS: the owner is not transferred (no ledger here) */} \\\n',
     'setOwnerWithIdentity: answers success (wakeboardd treats any other value as a failed texture)'),
    ('@interface NBDeviceMethods : NSObject\n@end\n@implementation NBDeviceMethods\n- (NSString *)name {return gName;}\n',
     shared_texture + '@interface NBDeviceMethods : NSObject\n@end\n@implementation NBDeviceMethods\n- (NSString *)name {return gName;}\n' + shared_device,
     'shared textures: the surface, the texture side and the device methods'),
])
# Shared events (wakeboardd). rt_gpu_shared_event_init (wakeboardd 0x1000b86cc) makes [device newSharedEvent], takes its
# -newSharedEventHandle's -eventPort and builds an IOSurfaceSharedEvent from that port with -initWithMachPort:; that object is what
# -signaledValue / -setSignaledValue: are later sent to (0x1000b8798, 0x1000b87b0: the IMPs of IOSurfaceSharedEvent). A nil handle gave a nil
# peer and wakeboardd's SIGSEGV in -[IOSurfaceSharedEvent signaledValue]. The event keeps the runtime's own event for the GPU and a real
# _MTLSharedEvent (an IOSurfaceSharedEvent: kernel-backed, visible in every process) beside it: its handle is Metal's own
# MTLSharedEventHandle, CPU reads and writes see both, a signal encoded on a command buffer sets the real one when the buffer completes,
# and a wait encoded on one is released when the real one reaches the value (listener).
SHARED_EVENT_PROTOCOL = r"""static bool visionOff(const char *);   // for mirrorWait (the switch asoft-evwait=0)
static void ftHostSet();   // FrameTrace.inc
@protocol NBRealSharedEvent
- (id)initWithOptions:(NSUInteger)options;
- (id)initWithSharedEventHandle:(id)handle;
- (id)initWithMachPort:(mach_port_t)port;
- (id)initWithSharedEvent:(id)event;
@end
@interface NBSharedEvent : NBEvent
@property(nonatomic,strong) id peer;   // a real _MTLSharedEvent (IOSurfaceSharedEvent): the kernel-backed event other processes see
- (void)mirrorSignal:(uint64_t)value onBuffer:(id)buffer;
- (void)mirrorWait:(uint64_t)value;
@end
"""
SHARED_EVENT_VALUE = r"""- (uint64_t)signaledValue {
 uint64_t value=nmb_shared_event_value(self.handle);
 id<MTLSharedEvent> peer=self.peer;
 if(peer){const uint64_t other=[peer signaledValue];if(other>value)value=other;}
 return value;
}
- (void)setSignaledValue:(uint64_t)value {
 ftHostSet();
 nmb_shared_event_set_value(self.handle,value);
 id<MTLSharedEvent> peer=self.peer;
 if(peer)[peer setSignaledValue:value];
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
 if(!self.peer)return nmb_shared_event_wait(self.handle,value,milliseconds);
 // The runtime's event is signalled by this process's GPU, the real one by any process: wait on both, a few ms at a time.
 const CFAbsoluteTime start=CFAbsoluteTimeGetCurrent();
 for(;;) {
  if([self signaledValue]>=value)return YES;
  const double left=milliseconds>1000000000ull?1e9:(double)milliseconds-(CFAbsoluteTimeGetCurrent()-start)*1000.0;
  if(left<=0)return NO;
  if(nmb_shared_event_wait(self.handle,value,left<2?(uint64_t)1:(uint64_t)2))return YES;
 }
}
- (void)mirrorSignal:(uint64_t)value onBuffer:(id)buffer {
 id<MTLSharedEvent> peer=self.peer;
 if(!peer)return;
 [(id<MTLCommandBuffer>)buffer addCompletedHandler:^(id<MTLCommandBuffer>){if([peer signaledValue]<value)[peer setSignaledValue:value];}];
}
- (void)mirrorWait:(uint64_t)value {
 id<MTLSharedEvent> peer=self.peer;
 if(!peer)return;
 // Reached already (signalled by another process): this process's runtime is told too, or its own wait for the value, which no
 // signal of its own meets, holds the queue until some later listener raises it (asoft-evwait=0: as before).
 if([peer signaledValue]>=value){if(!visionOff("evwait"))nmb_shared_event_set_value(self.handle,value);return;}
 static MTLSharedEventListener *listener;static dispatch_once_t once;
 dispatch_once(&once,^{listener=[[MTLSharedEventListener alloc] init];});
 NBSharedEvent *keep=self;
 [peer notifyListener:listener atValue:value block:^(id<MTLSharedEvent>,uint64_t reached){nmb_shared_event_set_value(keep.handle,reached);}];
}
"""
SHARED_EVENT_HANDLE = r"""// The handle is Metal's own (its event port is the real event's): another process builds an IOSurfaceSharedEvent from it.
- (MTLSharedEventHandle *)newSharedEventHandle {
 id peer=self.peer;
 Class handleClass=objc_getClass("MTLSharedEventHandle");
 id handle=(peer && handleClass)?[(id<NBRealSharedEvent>)[handleClass alloc] initWithSharedEvent:peer]:nil;
 if(!handle) {
  static std::atomic<int> told{0};
  if(told.fetch_add(1)<4)NBLOG(@"native-metal: ev handle nil peer=%d cls=%d",peer!=nil,handleClass!=nullptr);
  if(gMissing)gMissing("NBSharedEvent","newSharedEventHandle (no kernel-backed event)");
 }
 return (MTLSharedEventHandle *)handle;
}
"""
SHARED_EVENT_DEVICE = r"""- (id<MTLSharedEvent>)newSharedEvent {
 NmbEvent *handle=nmb_event_new(gDevice,true);if(!handle)return nil;
 NBSharedEvent *event=[NBSharedEvent new];event.handle=handle;
 Class real=objc_getClass("_MTLSharedEvent");
 event.peer=real?[(id<NBRealSharedEvent>)[real alloc] initWithOptions:0]:nil;
 if(!event.peer)NB_SHARED_NOTE(@"native-metal: ev peer nil cls=%d: no kernel-backed event, only this process's runtime sees it",real!=nullptr);
 return (id<MTLSharedEvent>)event;
}
// The same event in another process: from its handle (or its port), a real _MTLSharedEvent over the same kernel event.
- (id<MTLSharedEvent>)newSharedEventWithHandle:(id)handle {
 if(!handle)return nil;   // an event that was not set on the sender (Metal answers nil for a nil handle too)
 Class real=objc_getClass("_MTLSharedEvent");
 id peer=real?[(id<NBRealSharedEvent>)[real alloc] initWithSharedEventHandle:handle]:nil;
 NmbEvent *own=peer?nmb_event_new(gDevice,true):nullptr;
 if(!own){NB_SHARED_NOTE(@"native-metal: ev from handle nil h=%d cls=%d peer=%d",handle!=nil,real!=nullptr,peer!=nil);return nil;}
 NBSharedEvent *event=[NBSharedEvent new];event.handle=own;event.peer=peer;
 return (id<MTLSharedEvent>)event;
}
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)port {
 Class real=objc_getClass("_MTLSharedEvent");
 id peer=real?[(id<NBRealSharedEvent>)[real alloc] initWithMachPort:port]:nil;
 NmbEvent *own=peer?nmb_event_new(gDevice,true):nullptr;
 if(!own){NB_SHARED_NOTE(@"native-metal: ev from port nil cls=%d peer=%d",real!=nullptr,peer!=nil);return nil;}
 NBSharedEvent *event=[NBSharedEvent new];event.handle=own;event.peer=peer;
 return (id<MTLSharedEvent>)event;
}
"""
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('@interface NBSharedEvent : NBEvent\n@end\n', SHARED_EVENT_PROTOCOL, 'a shared event keeps a kernel-backed event beside the runtime\'s'),
    ('- (uint64_t)signaledValue {return nmb_shared_event_value(self.handle);}\n'
     '- (void)setSignaledValue:(uint64_t)value {nmb_shared_event_set_value(self.handle,value);}\n'
     '- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {return nmb_shared_event_wait(self.handle,value,milliseconds);}\n',
     SHARED_EVENT_VALUE, 'shared event values are the runtime\'s and the kernel-backed event\'s'),
    ('- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {\n if(!block)return;\n',
     '- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {\n if(!block)return;\n'
     ' if(self.peer){[(id<MTLSharedEvent>)self.peer notifyListener:listener atValue:value block:block];return;}   // the kernel-backed event sees every process and (mirrored) this GPU\n',
     'listeners are told by the kernel-backed event'),
    ('// A handle for another process needs a kernel-backed event this bridge does not have yet: refused, never a handle that could not work.\n'
     '- (MTLSharedEventHandle *)newSharedEventHandle {\n if(gMissing)gMissing("NBSharedEvent","newSharedEventHandle (cross-process)");\n return nil;\n}\n',
     SHARED_EVENT_HANDLE, 'a shared event handle is Metal\'s own'),
    ('- (id<MTLSharedEvent>)newSharedEvent {\n NmbEvent *handle=nmb_event_new(gDevice,true);if(!handle)return nil;\n NBSharedEvent *event=[NBSharedEvent new];event.handle=handle;return (id<MTLSharedEvent>)event;\n}\n',
     SHARED_EVENT_DEVICE, 'the device makes shared events over a kernel-backed event and takes them from handles'),
    (' if(self.committed){[self refuse:@"event encoded after commit"];return;}\n ENCODE(NmbEvent *handle=[(NBEvent *)event handle];',
     ' if(self.committed){[self refuse:@"event encoded after commit"];return;}\n'
     ' if([(id)event isKindOfClass:[NBSharedEvent class]]) {if(signal)[(NBSharedEvent *)event mirrorSignal:value onBuffer:self];else [(NBSharedEvent *)event mirrorWait:value];}\n'
     ' ENCODE(NmbEvent *handle=[(NBEvent *)event handle];', 'a signal on a shared event sets the kernel-backed one when the buffer completes; a wait is released by it'),
    (' if(!handle){NBLOG(@"native-metal: texture (fmt %lu %lux%lu, %lu levels) refused: %@",(unsigned long)d.pixelFormat,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.mipmapLevelCount,lastError());return nil;}\n NBTexture *texture=[NBTexture new];texture.handle=handle;countAskedTexture(texture,descriptor);',
     ' if(!handle) {\n'
     '  NSString *why=lastError();\n'
     '  NBLOG(@"native-metal: tx f%lu %lux%lux%lu t%lu u%lx L%lu s%lu o%lx: %@",(unsigned long)d.pixelFormat,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)(d.arrayLength?d.arrayLength:1),(unsigned long)d.textureType,(unsigned long)d.usage,(unsigned long)d.mipmapLevelCount,(unsigned long)d.sampleCount,(unsigned long)d.resourceOptions,why);\n'
     '  visionCallerNote("txra",__builtin_return_address(0));\n'
     '  handle=visionShrunkTexture(d,&descriptor,why);\n'
     '  if(!handle)return nil;\n'
     ' }\n NBTexture *texture=[NBTexture new];texture.handle=handle;countAskedTexture(texture,descriptor);',
     'a refused texture says its size, layers, type, usage and why first, and who asked; wakeboardd gets a smaller one for a refused 128 MiB or more'),
    ('@interface NBTexture : NBObject\n',
     'static bool visionVirtualReplace(id texture,MTLRegion r,uint64_t slice,const void *bytes,NSUInteger row);   // SharedTexture.inc\n@interface NBTexture : NBObject\n',
     'a texture made smaller than asked is declared before its class'),
    ('@property(nonatomic) uint32_t pvrtc;   // the PVRTC format the texture was asked for, decoded into its RGBA8 (0: none)\n',
     '@property(nonatomic) uint32_t pvrtc;   // the PVRTC format the texture was asked for, decoded into its RGBA8 (0: none)\n'
     '@property(nonatomic) NSUInteger virtualWidth,virtualHeight;   // the size asked when the texture is smaller (a refused 8184x8184 sheet), else 0\n',
     'a texture keeps the size it was asked for beside the one it has'),
    ('- (NSUInteger)width {return _descriptor.width;}\n- (NSUInteger)height {return _descriptor.height;}\n',
     '- (NSUInteger)width {return _virtualWidth?_virtualWidth:_descriptor.width;}\n- (NSUInteger)height {return _virtualHeight?_virtualHeight:_descriptor.height;}\n',
     'a smaller texture reports the size it was asked for'),
    ('- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {\n',
     '- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {\n'
     ' if(_virtualWidth && level==0 && visionVirtualReplace(self,r,slice,bytes,row))return;\n',
     'an upload of the asked size is averaged down into a smaller texture'),
    (' texture.descriptor=descriptor;\n if(isPvrtc(d.pixelFormat))texture.pvrtc=(uint32_t)d.pixelFormat;\n return (id<MTLTexture>)texture;\n',
     ' texture.descriptor=descriptor;\n if(descriptor.width!=d.width || descriptor.height!=d.height){texture.virtualWidth=d.width;texture.virtualHeight=d.height;}\n'
     ' if(isPvrtc(d.pixelFormat))texture.pvrtc=(uint32_t)d.pixelFormat;\n return (id<MTLTexture>)texture;\n',
     'a texture made smaller than asked says so'),
    ('static void refuseSurface(uint32_t step,IOSurfaceRef surface,MTLTextureDescriptor *d,NSUInteger plane,uint64_t offset,uint64_t row) {\n',
     'static void visionSurfaceNote(char kind,MTLTextureDescriptor *d,IOSurfaceRef surface,NSUInteger plane,uint32_t step);   // SharedTexture.inc\n'
     'static void refuseSurface(uint32_t step,IOSurfaceRef surface,MTLTextureDescriptor *d,NSUInteger plane,uint64_t offset,uint64_t row) {\n'
     ' visionSurfaceNote(\'R\',d,surface,plane,step);\n',
     'a texture over a surface refused names its shape once'),
    (' if(gLogTextures)logTexture("iosurface",d,surface,plane,base,start-(uintptr_t)base,row,texture!=nil);\n',
     ' if(gLogTextures)logTexture("iosurface",d,surface,plane,base,start-(uintptr_t)base,row,texture!=nil);\n visionSurfaceNote(\'G\',d,surface,plane,0);\n',
     'a texture over a surface made names its shape once'),
    ('@interface NBEncoder : NBObject\n',
     'static void visionPassBegin(id encoder,MTLRenderPassDescriptor *d);   // SharedTexture.inc\nstatic void visionPassEnd(id encoder);\n'
     'static void visionPassFirstDraw(id encoder);\n'
     'static void visionCensusDraw(id encoder);\nstatic void visionCensusPipe(id encoder,id state);\nstatic void visionCensusVerts(id encoder,NSUInteger count,NSUInteger instances);\n'
     'static void visionCensusComputeSet(id encoder,id state);\nstatic void visionCensusDispatch(id encoder);\nstatic void visionCensusBlit(id destination);\n'
     'static void visionCensusRefuse(NSString *what);\nstatic void visionSetPipeName(id state);\nstatic void visionCensusKept();\nstatic void visionComputeNote(NSString *name,id state);\n'
     'static void visionCensusComputeFail(NSString *name,NSString *why);\n'
     'static void visionMipmapSoft(const char *what,const char *error);\nstatic void visionPipelineFailDiag(MTLRenderPipelineDescriptor *d,NSString *why);\n'
     'static void visionPassBind(id encoder,id texture,NSUInteger index,uint32_t stage);\nstatic void visionPassBuffer(id encoder,id buffer,NSUInteger offset,NSUInteger index,uint32_t stage);\nstatic void visionPassRecord(id encoder,NSString *key,id value);\nstatic MTLCullMode visionPassCull(id encoder,MTLCullMode mode);\nstatic void visionPassSampler(id encoder,id sampler,NSUInteger index,uint32_t stage);\nstatic void visionPassDraw(id encoder,uint64_t type,uint64_t start,uint64_t count,uint64_t instances,uint64_t base);\n'
     'static void visionPassBytes(id encoder,const void *bytes,NSUInteger length,NSUInteger index,uint32_t stage);\nstatic void visionPassUse(id encoder,id resource);\n'
     '@interface NBEncoder : NBObject\n',
     'a render pass of wakeboardd is noted once by shape'),
    ('@property(nonatomic,strong) NSMutableDictionary *dumpBound;\n',
     '@property(nonatomic,strong) NSMutableDictionary *dumpBound;\n'
     '@property(nonatomic,strong) NSString *rpNote,*rpExtra,*rpFrag;   // wakeboardd\'s pass note: colour 0, load/store/clear, fragment textures at the first draw\n'
     '@property(nonatomic,strong) NSMutableDictionary *rpBound;\n@property(nonatomic) uint64_t rpDraws0;\n@property(nonatomic) BOOL rpFirst;\n'
     '@property(nonatomic,strong) NSString *rpKey,*rpMat;\n@property(nonatomic,strong) NSMutableDictionary *rpRec;\n@property(nonatomic,strong) NSMutableArray *rpVb;\n@property(nonatomic,strong) NSMutableArray *rpTex,*rpNotes;\n@property(nonatomic) uint32_t rpN;\n@property(nonatomic,strong) id cen;\n',
     'an encoder carries the pass note'),
    (' if(self.label.length)for(NSMutableDictionary *entry in _dumpEntries)entry[@"encoder"]=self.label;\n',
     ' visionPassEnd(self);\n if(self.label.length)for(NSMutableDictionary *entry in _dumpEntries)entry[@"encoder"]=self.label;\n',
     'the pass note is said at the end of the encoder'),
    ('- (BOOL)skipDraw {\n', '- (BOOL)skipDraw {\n if(self.rpNote)visionPassFirstDraw(self);\n if(self.cen)visionCensusDraw(self);\n', 'the fragment textures are those of the first draw'),
    (' return made;\n}\n- (void)addScheduledHandler:(MTLCommandBufferHandler)block {',
     ' if(made)visionPassBegin(made,d);\n return made;\n}\n- (void)addScheduledHandler:(MTLCommandBufferHandler)block {',
     'a render pass of wakeboardd is noted at its start'),
    ('@interface NBRenderPipeline : NBObject\n',
     'static void visionPipelineNote(MTLRenderPipelineDescriptor *d,id state);   // SharedTexture.inc\nstatic void visionDepthNote(MTLDepthStencilDescriptor *d,id state);\n'
     '@interface NBRenderPipeline : NBObject\n',
     'the pipeline and depth notes are declared'),
    (' oneiosKeepState(d,state,!reflection);\n',
     ' oneiosKeepState(d,state,!reflection);\n visionPipelineNote(d,state);\n',
     'a render pipeline keeps its names and blend state for the pass rows'),
    (' NBDepthStencil *state=[NBDepthStencil new];state.handle=handle;\n',
     ' NBDepthStencil *state=[NBDepthStencil new];state.handle=handle;\n visionDepthNote(d,state);\n',
     'a depth state keeps its compare function and write'),
    ('@implementation NBCommandBuffer\n',
     'static void visionProbeCommit(NBCommandBuffer *cb,NSSet *written);   // SharedTexture.inc\n@implementation NBCommandBuffer\n',
     'a command buffer of wakeboardd that renders into a surface may be probed for pixels'),
    (' self.committed=YES;\n self.committedUs=nowUs();\n',
     ' self.committed=YES;\n self.committedUs=nowUs();\n visionProbeCommit(self,_writtenSurfaces);\n',
     'the probe is armed at commit'),
    ('- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage {\n',
     '- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassBind(self,texture,index,stage);\n',
     'every texture bind of a pass is noted, nil ones too'),
    ('- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {\n',
     '- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassBuffer(self,buffer,offset,index,stage);\n',
     'every buffer bind of a pass is noted'),
    ('- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage {\n',
     '- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassBytes(self,bytes,length,index,stage);\n',
     'the bytes of a pass are noted'),
    ('- (void)use:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(uint64_t)stages {\n if(!resource)return;\n',
     '- (void)use:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(uint64_t)stages {\n if(!resource)return;\n if(self.rpNote)visionPassUse(self,resource);\n',
     'resources made resident by a pass are noted'),
    ('NB_RESOURCE_SPI\n- (id<MTLTexture>)view:(NmbTexture *)handle {\n if(!handle){NBLOG(@"native-metal: texture view refused: %@",lastError());return nil;}\n',
     'static void visionViewNote(id source,id view);   // SharedTexture.inc\nstatic void visionCtexNote(MTLTextureDescriptor *d,bool made);\nNB_RESOURCE_SPI\n- (id<MTLTexture>)view:(NmbTexture *)handle {\n'
     ' if(!handle){NBLOG(@"native-metal: texture view refused: %@",lastError());if(_surface)visionViewNote(self,nil);return nil;}\n',
     'a refused view of a texture over a surface is noted'),
    (' else if(_surface){view.surface=(IOSurfaceRef)CFRetain(_surface);[view countUse];}\n return (id<MTLTexture>)view;\n',
     ' else if(_surface){view.surface=(IOSurfaceRef)CFRetain(_surface);[view countUse];}\n if(_surface)visionViewNote(self,view);\n return (id<MTLTexture>)view;\n',
     'a view of a texture over a surface is noted'),
    ('@interface NBArgumentEncoder : NBObject\n',
     'static void visionArgTexture(id texture,NSUInteger index);   // SharedTexture.inc\n@interface NBArgumentEncoder : NBObject\n',
     'textures put into argument buffers are noted'),
    ('- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {\n if(t && ![(id)t isKindOfClass:[NBTexture class]]){[self foreign:"setTexture"];return;}\n',
     '- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {\n visionArgTexture(t,i);\n if(t && ![(id)t isKindOfClass:[NBTexture class]]){[self foreign:"setTexture"];return;}\n',
     'a texture put into an argument buffer is noted'),
    ('- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {\n if(![(id)state isKindOfClass:[NBRenderPipeline class]])',
     '- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {\n if(self.rpNote)visionPassRecord(self,@"p",state);\n if(self.cen)visionCensusPipe(self,state);\n if(![(id)state isKindOfClass:[NBRenderPipeline class]])',
     'the pipeline of a pass is kept for the plug-in\'s own replay'),
    ('- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {\n if(state && ![(id)state isKindOfClass:[NBDepthStencil class]])',
     '- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {\n if(self.rpNote)visionPassRecord(self,@"ds",state);\n if(state && ![(id)state isKindOfClass:[NBDepthStencil class]])',
     'the depth state of a pass is kept'),
    ('- (void)setViewport:(MTLViewport)v {\n',
     '- (void)setViewport:(MTLViewport)v {\n if(self.rpNote)visionPassRecord(self,@"vp",@[@(v.originX),@(v.originY),@(v.width),@(v.height),@(v.znear),@(v.zfar)]);\n',
     'the viewport of a pass is kept'),
    ('- (void)setScissorRect:(MTLScissorRect)r {\n',
     '- (void)setScissorRect:(MTLScissorRect)r {\n if(self.rpNote)visionPassRecord(self,@"sc",@[@(r.x),@(r.y),@(r.width),@(r.height)]);\n',
     'the scissor of a pass is kept'),
    ('- (void)setCullMode:(MTLCullMode)m {objc_setAssociatedObject',
     '- (void)setCullMode:(MTLCullMode)m {if(self.rpNote)m=visionPassCull(self,m);objc_setAssociatedObject',
     'the cull mode of a pass is kept'),
    ('- (void)setFrontFacingWinding:(MTLWinding)w {objc_setAssociatedObject',
     '- (void)setFrontFacingWinding:(MTLWinding)w {if(self.rpNote)visionPassRecord(self,@"wind",@(w));objc_setAssociatedObject',
     'the winding of a pass is kept'),
    ('- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {\n if([self skipDraw])return;\n',
     '- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {\n if(self.rpNote)visionPassDraw(self,t,s,n,i,b);\n if(self.cen)visionCensusVerts(self,n,i);\n if([self skipDraw])return;\n',
     'the draw of a pass is kept'),
    ('- (void)sampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage {\n',
     '- (void)sampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassSampler(self,sampler,index,stage);\n',
     'the samplers of a pass are noted'),
    ('[self.commandBuffer refuse:@"missing or foreign blit texture"]',
     '[self.commandBuffer refuse:o?[NSString stringWithFormat:@"blit texture is a %@",NSStringFromClass([o class])]:@"nil blit texture"]',
     'a blit texture that is not the bridge\'s says nil or its class'),
    (' ENCODE([self check:nmb_blit_generate_mipmaps(self.handle,[(NBTexture *)t handle]) what:what.c_str()]);\n',
     ' ENCODE(if(!nmb_blit_generate_mipmaps(self.handle,[(NBTexture *)t handle]))visionMipmapSoft(what.c_str(),nmb_last_error()));\n',
     'kit 22: a texture the runtime cannot filter keeps its levels and its command buffer'),
    ('@implementation NBFunction\n',
     '@interface NBAttribute : NSObject   // MTLVertexAttribute / MTLAttribute / MTLFunctionConstant, answered from the function\'s own signature\n'
     '@property(nonatomic,copy) NSString *name;\n@property(nonatomic) NSUInteger attributeIndex;\n@property(nonatomic) NSUInteger attributeType;\n'
     '@property(nonatomic) NSUInteger index;\n@property(nonatomic) NSUInteger type;\n'
     '@property(nonatomic,getter=isActive) BOOL active;\n@property(nonatomic,getter=isPatchData) BOOL patchData;\n'
     '@property(nonatomic,getter=isPatchControlPointData) BOOL patchControlPointData;\n@property(nonatomic) BOOL required;\n@end\n'
     '@implementation NBAttribute\n- (NSString *)description {return [NSString stringWithFormat:@"%@ [%lu]",_name,(unsigned long)_attributeIndex];}\n@end\n'
     'extern "C" int64_t nmb_function_attribute_count(const NmbFunction *function,uint32_t which);\n'
     'extern "C" size_t nmb_function_attribute(const NmbFunction *function,uint32_t which,uint32_t i,char *name,size_t size,uint64_t *out);\n'
     'extern "C" int64_t nmb_function_constant_count(const NmbFunction *function);\n'
     'extern "C" size_t nmb_function_constant(const NmbFunction *function,uint32_t i,char *name,size_t size,uint64_t *out);\n'
     '// kit 26: what each reflection answer costs, and a switch for each (boot-arg asoft-refl-va=0, -si=0, -fc=0, or a file /private/var/ngpu/debug/refl-off-va, -si, -fc)\n'
     'static std::atomic<uint64_t> gReflCalls[3],gReflNs[3],gReflSpec;\n'
     'static bool visionReflOff(int k) {\n static const std::array<bool,3> off=[]{\n  std::array<bool,3> o={false,false,false};static const char *keys[3]={"va","si","fc"};\n'
     '  char args[1024]={0};size_t size=sizeof args;const bool have=!sysctlbyname("kern.bootargs",args,&size,NULL,0);\n'
     '  for(int i=0;i<3;i++){char key[40],file[96];snprintf(key,sizeof key,"asoft-refl-%s=0",keys[i]);snprintf(file,sizeof file,"/private/var/ngpu/debug/refl-off-%s",keys[i]);\n'
     '   o[i]=(have && strstr(args,key)) || access(file,F_OK)==0;}\n  return o;\n }();\n return off[k];\n}\n'
     'static uint64_t visionReflBegin() {return clock_gettime_nsec_np(CLOCK_MONOTONIC);}\n'
     'static void visionReflEnd(int k,uint64_t t0,bool specialized) {gReflCalls[k]++;gReflNs[k]+=clock_gettime_nsec_np(CLOCK_MONOTONIC)-t0;if(specialized)gReflSpec++;}\n'
     '@implementation NBFunction\n',
     'kit 24: the function reflection classes'),
    ('- (id)returnType {return nil;}\n- (NSArray *)arguments {return @[];}\n@end\n',
     '- (id)returnType {return nil;}\n- (NSArray *)arguments {return @[];}\n'
     '- (NSArray *)attributesOf:(uint32_t)which {\n if(!_handle || visionReflOff((int)which))return nil;\n const uint64_t t0=visionReflBegin();\n const int64_t n=nmb_function_attribute_count(_handle,which);\n if(n<0){visionReflEnd((int)which,t0,!_constantsText.empty());return nil;}\n'
     ' NSMutableArray *list=[NSMutableArray array];\n for(int64_t i=0;i<n;i++) {\n  char name[256]={0};uint64_t out[3]={0,0,0};\n'
     '  nmb_function_attribute(_handle,which,(uint32_t)i,name,sizeof name,out);\n  NBAttribute *a=[NBAttribute new];a.name=@(name);a.attributeIndex=out[0];a.attributeType=out[1];\n'
     '  a.active=(out[2]&1)!=0;a.patchData=(out[2]&2)!=0;a.patchControlPointData=(out[2]&4)!=0;[list addObject:a];\n }\n visionReflEnd((int)which,t0,!_constantsText.empty());return list;\n}\n'
     '- (NSArray *)vertexAttributes {return [self attributesOf:0];}\n- (NSArray *)stageInputAttributes {return [self attributesOf:1];}\n'
     '- (NSDictionary *)functionConstantsDictionary {\n if(!_handle || visionReflOff(2))return nil;\n const uint64_t t0=visionReflBegin();\n const int64_t n=nmb_function_constant_count(_handle);\n NSMutableDictionary *all=[NSMutableDictionary dictionary];\n'
     ' for(int64_t i=0;i<n;i++) {\n  char name[256]={0};uint64_t out[3]={0,0,0};\n  nmb_function_constant(_handle,(uint32_t)i,name,sizeof name,out);\n'
     '  NBAttribute *c=[NBAttribute new];c.name=@(name);c.index=out[0]==UINT64_MAX?0:out[0];c.type=out[1];c.required=out[2]!=0;all[c.name]=c;\n }\n visionReflEnd(2,t0,!_constantsText.empty());return all;\n}\n@end\n',
     'kit 24: vertexAttributes, stageInputAttributes and functionConstantsDictionary answered from the function itself'),
    ('@interface NBRenderEncoder : NBEncoder\n@property(nonatomic) uint64_t passKey;',
     '@interface NBRenderEncoder : NBEncoder\n@property(nonatomic,strong) NSMutableDictionary *vbind;   // kit 25: the vertex buffers bound (index: length, offset, how)\n@property(nonatomic,strong) id curState;\n@property(nonatomic) uint64_t passKey;',
     'kit 25: a render encoder knows its bound vertex buffers and its pipeline'),
    ('static void visionMipmapSoft(const char *what,const char *error);\n',
     'static void visionMipmapSoft(const char *what,const char *error);\nstatic void visionVtxBind(id encoder,NSUInteger index,NSUInteger length,NSUInteger offset,char kind);\n'
     'static bool visionDrawFail(NSDictionary *bound,id state,const char *what,const char *error,NSString *params);\n',
     'kit 25: declarations'),
    ('- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {\n if(self.rpNote)visionPassRecord(self,@"p",state);\n',
     '- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {\n self.curState=state;\n if(self.rpNote)visionPassRecord(self,@"p",state);\n',
     'kit 25: the current pipeline'),
    ('- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {[self buffer:b offset:o index:i stage:1];}\n',
     '- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {visionVtxBind(self,i,b.length,o,\'B\');[self buffer:b offset:o index:i stage:1];}\n',
     'kit 25: setVertexBuffer is noted'),
    ('- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {[self offset:o index:i stage:1];}\n',
     '- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {visionVtxBind(self,i,0,o,\'O\');[self offset:o index:i stage:1];}\n',
     'kit 25: setVertexBufferOffset is noted'),
    (' for(NSUInteger k=0;k<r.length;k++)[self buffer:b[k] offset:o[k] index:r.location+k stage:1];\n',
     ' for(NSUInteger k=0;k<r.length;k++){visionVtxBind(self,r.location+k,b[k].length,o[k],\'S\');[self buffer:b[k] offset:o[k] index:r.location+k stage:1];}\n',
     'kit 25: setVertexBuffers is noted'),
    ('- (void)setVertexBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {[self bytes:p length:n index:i stage:1];}\n',
     '- (void)setVertexBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {visionVtxBind(self,i,n,0,\'Y\');[self bytes:p length:n index:i stage:1];}\n',
     'kit 25: setVertexBytes is noted'),
    (' ENCODE([self check:nmb_render_draw(self.handle,t,(uint32_t)s,(uint32_t)n,(uint32_t)i,(uint32_t)b) what:"drawPrimitives"]);\n',
     ' {NSDictionary *vb=self.cen?[self.vbind copy]:nil;id st=self.curState;NSString *pr=[NSString stringWithFormat:@"c%lu n%lu s%lu b%lu",(unsigned long)n,(unsigned long)i,(unsigned long)s,(unsigned long)b];\n'
     '  ENCODE(if(!nmb_render_draw(self.handle,t,(uint32_t)s,(uint32_t)n,(uint32_t)i,(uint32_t)b)){const char *why=nmb_last_error();if(!visionDrawFail(vb,st,"draw",why,pr))[self check:false what:"drawPrimitives"];});}\n',
     'kit 25: a draw with a vertex buffer missing is skipped and said'),
    (' ENCODE([self check:nmb_render_draw_indexed(self.handle,t,(uint32_t)n,k,[(NBBuffer *)b handle],o,(uint32_t)i,(int32_t)v,(uint32_t)bi) what:"drawIndexedPrimitives"]);\n',
     ' {NSDictionary *vb=self.cen?[self.vbind copy]:nil;id st=self.curState;NSString *pr=[NSString stringWithFormat:@"ix%lu c%lu n%lu v%ld",(unsigned long)k,(unsigned long)n,(unsigned long)i,(long)v];\n'
     '  ENCODE(if(!nmb_render_draw_indexed(self.handle,t,(uint32_t)n,k,[(NBBuffer *)b handle],o,(uint32_t)i,(int32_t)v,(uint32_t)bi)){const char *why=nmb_last_error();if(!visionDrawFail(vb,st,"idraw",why,pr))[self check:false what:"drawIndexedPrimitives"];});}\n',
     'kit 25: an indexed draw with a vertex buffer missing is skipped and said'),
    ('  if(error)*error=nbError([@"render pipeline: " stringByAppendingString:why]);\n  return nil;\n',
     '  visionPipelineFailDiag(d,why);\n  if(error)*error=nbError([@"render pipeline: " stringByAppendingString:why]);\n  return nil;\n',
     'kit 22: the first distinct refusals are said whole'),
    ('static void nbNotePipeline(bool made,bool compute,uint64_t tookUs,uint32_t vsHash,uint32_t fsHash,uint32_t format,const char *fragment,const char *vertex,const char *why) {\n if(!diagOn() || tQuietProblems)return;\n',
     'static void visionCensusPipeCount(bool made,bool compute,const char *fragment,const char *vertex,const char *why);   // SharedTexture.inc\nstatic void nbNotePipeline(bool made,bool compute,uint64_t tookUs,uint32_t vsHash,uint32_t fsHash,uint32_t format,const char *fragment,const char *vertex,const char *why) {\n visionCensusPipeCount(made,compute,fragment,vertex,why);\n if(!diagOn() || tQuietProblems)return;\n',
     'kit 21: every render pipeline made or refused is counted'),
    ('- (void)refuse:(NSString *)what {\n if(!self.encodeFailure){self.encodeFailure=what;',
     '- (void)refuse:(NSString *)what {\n if(!self.encodeFailure){visionCensusRefuse(what);self.encodeFailure=what;',
     'kit 21: the first refusal of every command buffer is counted'),
    (' if(![(id)b isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign index buffer"];return;}\n [self.commandBuffer.resourceOwners addObject:b];\n if([self skipDraw])return;\n',
     ' if(![(id)b isKindOfClass:[NBBuffer class]]){[self.commandBuffer refuse:@"foreign index buffer"];return;}\n [self.commandBuffer.resourceOwners addObject:b];\n if(self.cen)visionCensusVerts(self,n,i);\n if([self skipDraw])return;\n',
     'kit 21: the vertices of an indexed draw are counted'),
    ('- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {\n if(![(id)state isKindOfClass:[NBComputePipeline class]])',
     '- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {\n visionCensusComputeSet(self,state);\n if(![(id)state isKindOfClass:[NBComputePipeline class]])',
     'kit 21: the compute function of a dispatch is known'),
    (' gDispatches++;self.commandBuffer->encodedWork.dispatches++;\n if(dumpMaybe(self.commandBuffer))\n  [self dumpDraw:[NSString stringWithFormat:@"dispatch ',
     ' gDispatches++;self.commandBuffer->encodedWork.dispatches++;visionCensusDispatch(self);\n if(dumpMaybe(self.commandBuffer))\n  [self dumpDraw:[NSString stringWithFormat:@"dispatch ',
     'kit 21: dispatches are counted'),
    (' gDispatches++;self.commandBuffer->encodedWork.dispatches++;\n const std::array<uint64_t,3> g={group.width,group.height,group.depth};\n',
     ' gDispatches++;self.commandBuffer->encodedWork.dispatches++;visionCensusDispatch(self);\n const std::array<uint64_t,3> g={group.width,group.height,group.depth};\n',
     'kit 21: indirect dispatches are counted'),
    (' NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;gPipelines++;if(error)*error=nil;return (id<MTLComputePipelineState>)state;\n',
     ' NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;gPipelines++;visionComputeNote(function.name,state);if(error)*error=nil;return (id<MTLComputePipelineState>)state;\n',
     'kit 21: a compute pipeline made names its function'),
    (' NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;state.label=d.label;gPipelines++;\n',
     ' NBComputePipeline *state=[NBComputePipeline new];state.handle=handle;state.label=d.label;gPipelines++;visionComputeNote(d.computeFunction.name,state);\n',
     'kit 21: a compute pipeline made from a descriptor names its function'),
    ('static void computeRefused(id<MTLFunction> function,NSString *why) {\n static std::atomic<int> told{0};\n',
     'static void computeRefused(id<MTLFunction> function,NSString *why) {\n visionCensusComputeFail(function.name?:@"?",why);\n static std::atomic<int> told{0};\n',
     'kit 21: a compute pipeline refused is counted'),
    (' if(![self textures:NB_OBJECTS(s,d) count:2])return;\n if(dumpMaybe(self.commandBuffer))\n  dumpLine(self.commandBuffer,[NSString stringWithFormat:@"blit copy ',
     ' if(![self textures:NB_OBJECTS(s,d) count:2])return;\n visionCensusBlit(d);\n if(dumpMaybe(self.commandBuffer))\n  dumpLine(self.commandBuffer,[NSString stringWithFormat:@"blit copy ',
     'kit 21: blit copies are counted by destination'),
    (' if(!reflection)if(id kept=oneiosKeptState(d,options)){if(error)*error=nil;return (id<MTLRenderPipelineState>)kept;}\n',
     ' if(!reflection)if(id kept=oneiosKeptState(d,options)){visionPipelineNote(d,kept);visionCensusKept();if(error)*error=nil;return (id<MTLRenderPipelineState>)kept;}\n',
     'kit 21: a kept pipeline state is noted and counted'),
])
# An anchor that a staged build script also edits (scripts/*.py name its first line as a literal) must not be changed here: that script
# would fail at its plug-in step, after the long compiles. Checked for every edit before any is made.
scripts = {p.name: p.read_text() for p in (root / 'scripts').glob('*.py')}
for old, _ in VISION_EDITS:
    lines = [l for l in old.split('\n') if l.strip()]
    line = lines[0].strip() if len(lines) == 1 else old.replace('\n', '\\n')   # a script holds a multi-line anchor with \n escapes
    clash = [name for name, body in scripts.items() if line in body]
    if clash:
        sys.exit(f'vision-metal: the plug-in text {line!r} is also an anchor of {", ".join(clash)}: do not edit it here')
# kit 29: vertex amplification drawn one view at a time (switch: boot-arg asoft-amp=0 or the file /private/var/ngpu/debug/amp-off)
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('@interface NBRenderEncoder : NBEncoder\n@property(nonatomic,strong) NSMutableDictionary *vbind;',
     'extern "C" void nmb_amplification_enable(bool on);\nextern "C" void nmb_render_pipeline_amplification(uint64_t count);\n'
     'extern "C" bool nmb_render_set_vertex_amplification(NmbEncoder *encoder,uint64_t count,const uint32_t *mappings);\n'
     'static bool visionAmpOn(void) {   // kit 29: asoft-amp=0 restores amplification 1 pipelines and no per-view draws\n'
     ' static const bool on=[]{char args[1024]={0};size_t size=sizeof args;const bool have=!sysctlbyname("kern.bootargs",args,&size,NULL,0);\n'
     '  return !((have && strstr(args,"asoft-amp=0")) || access("/private/var/ngpu/debug/amp-off",F_OK)==0);}();\n return on;\n}\n'
     '@interface NBRenderEncoder : NBEncoder\n@property(nonatomic,strong) NSMutableDictionary *vbind;',
     'kit 29: the amplification switch'),
    ('- (void)setLineWidth:(float)width {ENCODE([self check:nmb_render_set_line_width(self.handle,width) what:"setLineWidth"]);}\n',
     '- (void)setLineWidth:(float)width {ENCODE([self check:nmb_render_set_line_width(self.handle,width) what:"setLineWidth"]);}\n'
     '- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)viewMappings {\n'
     ' if(!visionAmpOn())return;\n uint32_t maps[4]={0,0,0,0};\n'
     ' if(viewMappings)for(NSUInteger i=0;i<count && i<2;i++){maps[2*i]=viewMappings[i].renderTargetArrayIndexOffset;maps[2*i+1]=viewMappings[i].viewportArrayIndexOffset;}\n'
     ' const bool mapped=viewMappings!=NULL;\n'
     ' ENCODE([self check:nmb_render_set_vertex_amplification(self.handle,(uint64_t)count,mapped?maps:NULL) what:"setVertexAmplificationCount"]);\n}\n',
     'kit 29: setVertexAmplificationCount:viewMappings: reaches the runtime'),
    (' auto *p=new NBRenderDescriptor();\n if(!renderDescriptor(d,p,error)) {',
     ' nmb_render_pipeline_amplification(visionAmpOn()?(uint64_t)d.maxVertexAmplificationCount:1);\n auto *p=new NBRenderDescriptor();\n if(!renderDescriptor(d,p,error)) {',
     'kit 29: the pipeline carries its maxVertexAmplificationCount'),
    (' gDevice=nmb_device_open(loader,cache);\n',
     ' nmb_amplification_enable(visionAmpOn());\n gDevice=nmb_device_open(loader,cache);\n',
     'kit 29: the device answers amplification by the switch'),
])
# kit 30: a render encoder the runtime refuses is swallowed (its calls counted) and its pass is described; the command buffer goes on
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('@interface NBEncoder : NBObject\n',
     'static void visionPassRefused(id encoder,NSString *why);\nstatic bool visionPassSwallows(NSString *why);\nstatic void visionSwallowed(const char *what);\n@interface NBEncoder : NBObject\n',
     'kit 30: declarations'),
    ('@property(nonatomic,strong) id cen;',
     '@property(nonatomic,strong) id cen;\n@property(nonatomic) BOOL swallow;   // kit 30: the runtime refused this encoder\'s pass: its calls are counted and dropped\n',
     'kit 30: a swallowing encoder'),
    ('@interface NBRenderEncoder : NBEncoder\n@property(nonatomic,strong) NSMutableDictionary *vbind;',
     '@interface NBRenderEncoder : NBEncoder\n@property(nonatomic,strong) MTLRenderPassDescriptor *passCopy;   // kit 30: the pass as begun, for the description of a refusal\n'
     '@property(nonatomic,strong) NSMutableDictionary *vbind;',
     'kit 30: the pass copy'),
    ('        if(!handle)[self refuse:[NSString stringWithFormat:@"%@: %@",what,lastError()]];',
     '        if(!handle) {\n         NSString *why=lastError();\n'
     '         if([encoder isKindOfClass:[NBRenderEncoder class]]) {\n          visionPassRefused(encoder,[NSString stringWithFormat:@"%@: %@",what,why]);\n'
     '          if(visionPassSwallows(why))encoder.swallow=YES;\n         }\n'
     '         if(!encoder.swallow)[self refuse:[NSString stringWithFormat:@"%@: %@",what,why]];\n        }',
     'kit 30: a refused pass is described, and swallowed unless the device failed'),
    (' if(!ok)[_commandBuffer refuse:[NSString stringWithFormat:@"%s: %@",what,lastError()]];\n return ok;',
     ' if(!ok && _swallow){visionSwallowed(what);return true;}\n if(!ok)[_commandBuffer refuse:[NSString stringWithFormat:@"%s: %@",what,lastError()]];\n return ok;',
     'kit 30: the calls of a refused pass are counted'),
    ('        if(!handle){[self->_commandBuffer refuse:@"endEncoding twice"];return;}',
     '        if(!handle)return;   // not made: a swallowed pass, or a creation that has refused the buffer already',
     'kit 30 and 68: an encoder that was not made ends quietly'),
])
# kit 31: what CoreRE asks and is told: every missing selector with its count, the families each caller asks (and asfam: switch asoft-fam=N
# claims Apple4..N, Common3 and Metal3 to CoreRE alone), the first material pipelines' reflection, the indirect command buffer asks
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    (' static std::mutex lock;static std::unordered_set<std::string> seen;\n std::string key=std::string(class_getName(object_getClass(self)))+" "+sel_getName(selector);',
     ' visionMissingCall(class_getName(object_getClass(self)),sel_getName(selector));\n static std::mutex lock;static std::unordered_set<std::string> seen;\n std::string key=std::string(class_getName(object_getClass(self)))+" "+sel_getName(selector);',
     'kit 31: every call of a missing selector is counted'),
    ('static NSMethodSignature *missingSignature(id self,SEL selector) {',
     'static void visionMissingCall(const char *cls,const char *sel);   // SharedTexture.inc\nstatic NSMethodSignature *missingSignature(id self,SEL selector) {',
     'kit 31: declaration'),
    (' delete p;\n std::string cost=gJournalPath.empty()?std::string():NBCost::now().since(costBegan);',
     ' delete p;\n visionPipeReflection(d,options,reflection,handle!=nullptr);\n std::string cost=gJournalPath.empty()?std::string():NBCost::now().since(costBegan);',
     'kit 31: the reflection a pipeline creation answers'),
    ('extern "C" id native_bridge_metal_open(const char *loader',
     'static void visionIcbWrap(Class base,Class cls);   // SharedTexture.inc\nextern "C" id native_bridge_metal_open(const char *loader',
     'kit 31: declaration'),
    (' objc_registerClassPair(cls);\n gDeviceObject=[cls new];',
     ' visionIcbWrap(base,cls);\n objc_registerClassPair(cls);\n gDeviceObject=[cls new];',
     'kit 31: the indirect command buffer asks are counted'),
])
# kit 31 (family asks): the plug-in's build script holds the per-caller family answers; the asks are counted per image (fam rows) and, with
# asoft-fam=N (or /private/var/ngpu/debug/fam-N), CoreRE alone is told Apple4..AppleN, Common3 and Metal3 (SharedTexture.inc)
edit('scripts/build-adreno-metal-plugin.py', [
    (r"""     'enum FamilyCaller {FamilyCallerOther,FamilyCallerRenderBox,FamilyCallerWebGPU,FamilyCallerANGLE,FamilyCallerFusedDepth};\n'""",
     r"""     'enum FamilyCaller {FamilyCallerOther,FamilyCallerRenderBox,FamilyCallerWebGPU,FamilyCallerANGLE,FamilyCallerFusedDepth};\n'""" + '\n'
     r"""     'static void visionFamilyNote(void *address,long family);\nstatic bool visionFamClaim(void *address,long family);   // SharedTexture.inc\n'""",
     'kit 31: family asks are counted'),
    (r"""     ' if(family==2001 && familyCaller(__builtin_return_address(0))==FamilyCallerFusedDepth)return YES;   // MTLGPUFamilyMac1\n'""",
     r"""     ' visionFamilyNote(__builtin_return_address(0),(long)family);\n if(visionFamClaim(__builtin_return_address(0),(long)family))return YES;\n'""" + '\n'
     r"""     ' if(family==2001 && familyCaller(__builtin_return_address(0))==FamilyCallerFusedDepth)return YES;   // MTLGPUFamilyMac1\n'""",
     'kit 31: CoreRE is told the families asoft-fam claims'),
])

# kit 32: the queue's manual completion mode (dispatchAvailableCompletionNotifications), -[MTLFunction reflectionWithOptions:], the layered-rendering and
# architecture answers, the census encoder's viewport/scissor/cull/depth state (dv rows). Off switches: asoft-cq=0, asoft-fr=0, asoft-lay=0,
# asoft-arch=0 (boot args) or /private/var/ngpu/debug/<cq|fr|lay|arch>-off.
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('@interface NBQueue : NBObject\n@property(nonatomic) NmbQueue *handle;\n',
     'static std::atomic<uint64_t> gCqMode{0},gCqDisp{0},gCqRan{0},gCqPend{0};\n'
     'static bool visionOff(const char *name);   // SharedTexture.inc\nstatic id visionArchitecture(void);\nstatic id visionFunctionReflection(id fn,NSUInteger options);\n'
     'static void visionCenState(id encoder,int kind,NSString *text);\nstatic void visionCenViewport(id encoder,double x,double y,double w,double h);\n'
     '@interface NBQueue : NBObject\n@property(nonatomic) NmbQueue *handle;\n@property(atomic) BOOL manualCompletion;\n@property(atomic,strong) NSMutableArray *pendingCompletions;\n- (void)drainCompletions;\n',
     'kit 32: the queue has a manual completion mode'),
    (' dispatch_queue_t queue=_queue.completionQueue;\n if(queue)dispatch_async(queue,run);else run();\n',
     ' NBQueue *manualQueue=_queue;\n'
     ' if(manualQueue.manualCompletion && !visionOff("cq")) {   // the client pumps: handlers wait for dispatchAvailableCompletionNotifications (50 ms at most)\n'
     '  @synchronized(manualQueue){if(!manualQueue.pendingCompletions)manualQueue.pendingCompletions=[NSMutableArray array];[manualQueue.pendingCompletions addObject:[run copy]];}\n'
     '  gCqPend++;\n'
     '  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,50*NSEC_PER_MSEC),dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^{[manualQueue drainCompletions];});\n'
     '  return;\n }\n'
     ' dispatch_queue_t queue=_queue.completionQueue;\n if(queue)dispatch_async(queue,run);else run();\n',
     'kit 32: a manual-mode queue holds the handlers until they are pumped'),
    ("- (void)setSubmissionQueue:(dispatch_queue_t)queue {(void)queue;}   // submission happens on the caller's thread here\n",
     "- (void)setSubmissionQueue:(dispatch_queue_t)queue {(void)queue;}   // submission happens on the caller's thread here\n"
     '// Manual completion (the SPI selector names are from memory of Apple\'s _MTLCommandQueue, none of them was seen asked as missing but the pump): a queue set to it\n'
     '// holds its command buffers\' completed handlers until the client calls dispatchAvailableCompletionNotifications, which runs them on the caller\'s thread.\n'
     '- (void)setDisableAsyncCompletionDispatch:(BOOL)on {if(on && !self.manualCompletion)gCqMode++;self.manualCompletion=on;if(!on)[self drainCompletions];}\n'
     '- (BOOL)disableAsyncCompletionDispatch {return self.manualCompletion;}\n'
     '- (void)drainCompletions {\n NSArray *list;\n @synchronized(self){list=self.pendingCompletions;self.pendingCompletions=nil;}\n'
     ' for(id block in list){((void (^)(void))block)();gCqRan++;}\n}\n'
     '- (void)dispatchAvailableCompletionNotifications {gCqDisp++;[self drainCompletions];}\n',
     'kit 32: dispatchAvailableCompletionNotifications and the manual completion mode'),
    ('@implementation NBFunction\n- (void)dealloc {if(_handle)nmb_function_release(_handle);}',
     'static id visionFunctionReflection(id fn,NSUInteger options);\n@implementation NBFunction\n- (id)reflectionWithOptions:(NSUInteger)options {return visionFunctionReflection(self,options);}\n- (void)dealloc {if(_handle)nmb_function_release(_handle);}',
     'kit 32: -[MTLFunction reflectionWithOptions:]'),
    ('- (BOOL)hasUnifiedMemory {return YES;}\n',
     '- (BOOL)hasUnifiedMemory {return YES;}\n- (BOOL)supportsLayeredRendering {return visionOff("lay")?NO:YES;}\n- (id)architecture {return visionArchitecture();}\n',
     'kit 32: layered rendering is supported, the architecture has a name'),
    ('- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {\n if(self.rpNote)visionPassRecord(self,@"ds",state);\n',
     '- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {\n if(self.rpNote)visionPassRecord(self,@"ds",state);\n'
     ' if(self.cen)visionCenState(self,2,state?(objc_getAssociatedObject(state,"vdn")?:@"?"):@"nil");\n',
     'kit 32: the census encoder keeps its depth state'),
    ('- (void)setViewport:(MTLViewport)v {\n if(self.rpNote)visionPassRecord(self,@"vp",',
     '- (void)setViewport:(MTLViewport)v {\n if(self.cen)visionCenViewport(self,v.originX,v.originY,v.width,v.height);\n if(self.rpNote)visionPassRecord(self,@"vp",',
     'kit 32: the census encoder keeps its viewport'),
    ('- (void)setScissorRect:(MTLScissorRect)r {\n if(self.rpNote)visionPassRecord(self,@"sc",',
     '- (void)setScissorRect:(MTLScissorRect)r {\n if(self.cen)visionCenState(self,1,[NSString stringWithFormat:@"%lu,%lu,%lux%lu",(unsigned long)r.x,(unsigned long)r.y,(unsigned long)r.width,(unsigned long)r.height]);\n if(self.rpNote)visionPassRecord(self,@"sc",',
     'kit 32: the census encoder keeps its scissor'),
    ('- (void)setCullMode:(MTLCullMode)m {if(self.rpNote)m=visionPassCull(self,m);',
     '- (void)setCullMode:(MTLCullMode)m {if(self.cen)visionCenState(self,3,[NSString stringWithFormat:@"%lu",(unsigned long)m]);if(self.rpNote)m=visionPassCull(self,m);',
     'kit 32: the census encoder keeps its cull mode'),
])
# kit 33: CoreRE's collectArguments sent -isVertexDescriptorBuffer to a function-reflection binding (NBArgument is an MTLArgument subclass, not an NBObject,
# so the unknown selector raised and backboardd aborted). The binding objects answer it, and every reflection object answers a selector it lacks with
# zero and logs it (sel! rows) instead of raising; an uncaught Objective-C exception is logged (exc rows) before the process dies.
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static bool visionOff(const char *name);   // SharedTexture.inc\n',
     'static bool visionOff(const char *name);   // SharedTexture.inc\nstatic bool visionOn(const char *name);\n'
     'static NSMethodSignature *visionLenientSignature(id self,SEL sel);\nstatic void visionLenientForward(id self,NSInvocation *invocation);\n'
     '#define NB_LENIENT \\\n'
     '- (NSMethodSignature *)methodSignatureForSelector:(SEL)s {NSMethodSignature *m=[super methodSignatureForSelector:s];return m?:visionLenientSignature(self,s);} \\\n'
     '- (void)forwardInvocation:(NSInvocation *)i {visionLenientForward(self,i);}\n',
     'kit 33: the lenient reflection classes'),
    ('@implementation NBPointerType\n','@implementation NBPointerType\nNB_LENIENT\n','kit 33: NBPointerType answers a selector it lacks with zero, and says which'),
    ('@implementation NBArrayType\n','@implementation NBArrayType\nNB_LENIENT\n','kit 33: NBArrayType answers a selector it lacks with zero, and says which'),
    ('@implementation NBStructMember\n','@implementation NBStructMember\nNB_LENIENT\n','kit 33: NBStructMember answers a selector it lacks with zero, and says which'),
    ('@implementation NBStructType\n','@implementation NBStructType\nNB_LENIENT\n','kit 33: NBStructType answers a selector it lacks with zero, and says which'),
    ('@implementation NBArgument\n','@implementation NBArgument\nNB_LENIENT\n','kit 33: NBArgument answers a selector it lacks with zero, and says which'),
    ('@implementation NBRenderPipelineReflection\n','@implementation NBRenderPipelineReflection\nNB_LENIENT\n','kit 33: NBRenderPipelineReflection answers a selector it lacks with zero, and says which'),
    ('@implementation NBComputePipelineReflection\n','@implementation NBComputePipelineReflection\nNB_LENIENT\n','kit 33: NBComputePipelineReflection answers a selector it lacks with zero, and says which'),
    ('@implementation NBTextureReferenceType\n','@implementation NBTextureReferenceType\nNB_LENIENT\n','kit 33: NBTextureReferenceType answers a selector it lacks with zero, and says which'),
    ('- (BOOL)isArgument {return [_json[@"argument"] boolValue];}\n',
     '- (BOOL)isArgument {return [_json[@"argument"] boolValue];}\n'
     '- (BOOL)isVertexDescriptorBuffer {return NO;}   // CoreRE asks it of every binding (re::collectArguments); a function has no vertex descriptor\n'
     '- (NSUInteger)objectPayloadAlignment {return 0;}\n- (NSUInteger)objectPayloadDataSize {return 0;}\n',
     'kit 33: a binding answers isVertexDescriptorBuffer'),
    ('static void visionIcbWrap(Class base,Class cls);   // SharedTexture.inc\n',
     'static void visionIcbWrap(Class base,Class cls);   // SharedTexture.inc\nstatic void visionInstallExceptionRows(void);\n',
     'kit 33: declaration'),
    (' nmb_amplification_enable(visionAmpOn());\n',
     ' nmb_amplification_enable(visionAmpOn());\n visionInstallExceptionRows();\n',
     'kit 33: an uncaught exception is logged'),
])
# kit 34: tile pipelines are refused at their creation (nil and an error: the client falls back), tile calls are counted and dropped instead of
# failing the command buffer, and a render pipeline the encoder does not know is described (fp rows)
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static bool visionOn(const char *name);\n',
     'static bool visionOn(const char *name);\nstatic void visionForeignPipeline(id encoder,id state);\nstatic void visionTileCall(id encoder);\nstatic id visionTilePipelineRefuse(id descriptor,NSError **error,const char *how);\n',
     'kit 34: declarations'),
    ('- (BOOL)supportsLayeredRendering {return visionOff("lay")?NO:YES;}\n',
     '- (BOOL)supportsLayeredRendering {return visionOff("lay")?NO:YES;}\n'
     '- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)options reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {\n'
     ' if(reflection)*reflection=nil;\n return visionTilePipelineRefuse(d,error,"sync");\n}\n'
     '- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)options completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {\n'
     ' NSError *error=nil;visionTilePipelineRefuse(d,&error,"async");\n if(handler)handler(nil,nil,error);\n}\n',
     'kit 34: a tile render pipeline is refused with an error'),
    (' if(![(id)state isKindOfClass:[NBRenderPipeline class]]){[self.commandBuffer refuse:@"foreign render pipeline"];return;}\n',
     ' if(![(id)state isKindOfClass:[NBRenderPipeline class]]){visionForeignPipeline(self,state);[self.commandBuffer refuse:@"foreign render pipeline"];return;}\n',
     'kit 34: a foreign render pipeline is described'),
    ('- (void)setTileTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {(void)t;(void)i;[self.commandBuffer refuse:@"tile shaders are not supported"];}\n'
     '- (void)setTileBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {(void)p;(void)n;(void)i;[self.commandBuffer refuse:@"tile shaders are not supported"];}\n'
     '- (void)dispatchThreadsPerTile:(MTLSize)size {(void)size;[self.commandBuffer refuse:@"tile shaders are not supported"];}\n'
     '- (void)dispatchThreadsPerTile:(MTLSize)size inRegion:(MTLRegion)region {(void)size;(void)region;[self.commandBuffer refuse:@"tile shaders are not supported"];}\n',
     '- (void)setTileTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {(void)t;(void)i;visionTileCall(self);}\n'
     '- (void)setTileBytes:(const void *)p length:(NSUInteger)n atIndex:(NSUInteger)i {(void)p;(void)n;(void)i;visionTileCall(self);}\n'
     '- (void)dispatchThreadsPerTile:(MTLSize)size {(void)size;visionTileCall(self);}\n'
     '- (void)dispatchThreadsPerTile:(MTLSize)size inRegion:(MTLRegion)region {(void)size;(void)region;visionTileCall(self);}\n'
     '- (void)dispatchThreadsPerTile:(MTLSize)size inRegion:(MTLRegion)region withRenderTargetArrayIndex:(NSUInteger)index {(void)size;(void)region;(void)index;visionTileCall(self);}\n',
     'kit 34: tile calls are counted and dropped, the command buffer goes on'),
])
# kit 35: setViewports:count: and setScissorRects:count: reach the runtime (they were not implemented), the census encoder keeps where its viewport came from,
# the fragment textures a compose draw samples are read back (cmp rows), the 224x192 target is copied in the command buffer right after its pass (st D..p rows)
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static void visionTileCall(id encoder);\n',
     'static void visionTileCall(id encoder);\nstatic void visionCenFragTex(id encoder,id texture,NSUInteger index);\nstatic void visionAfterPass(id encoder);\n'
     'static void visionCenViewports(id encoder,double x,double y,double w,double h,NSUInteger n);\n'
     'extern "C" bool nmb_render_set_viewports(NmbEncoder *encoder,const double *viewports,size_t count);\n'
     'extern "C" bool nmb_render_set_scissors(NmbEncoder *encoder,const uint64_t *rects,size_t count);\n',
     'kit 35: declarations'),
    ('- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassBind(self,texture,index,stage);\n',
     '- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassBind(self,texture,index,stage);\n if(self.cen && stage==2)visionCenFragTex(self,texture,index);\n',
     'kit 35: the census encoder keeps the fragment textures bound'),
    (' encodeFlush();\n}\n- (void)insertDebugSignpost:(NSString *)s {(void)s;}',
     ' encodeFlush();\n visionAfterPass(self);\n}\n- (void)insertDebugSignpost:(NSString *)s {(void)s;}',
     'kit 35: a pass is read back inside its command buffer, after it'),
    ('- (void)setViewport:(MTLViewport)v {\n if(self.cen)visionCenViewport(',
     '- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)n {\n'
     ' if(!v || n==0)return;\n if(self.cen)visionCenViewports(self,v[0].originX,v[0].originY,v[0].width,v[0].height,n);\n'
     ' std::vector<double> d(6*n);\n'
     ' for(NSUInteger i=0;i<n;i++){d[6*i]=v[i].originX;d[6*i+1]=v[i].originY;d[6*i+2]=v[i].width;d[6*i+3]=v[i].height;d[6*i+4]=v[i].znear;d[6*i+5]=v[i].zfar;}\n'
     ' ENCODE([self check:nmb_render_set_viewports(self.handle,d.data(),n) what:"setViewports"]);\n}\n'
     '- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)n {\n'
     ' if(!r || n==0)return;\n if(self.cen)visionCenState(self,1,[NSString stringWithFormat:@"%lu,%lu,%lux%lu n%lu",(unsigned long)r[0].x,(unsigned long)r[0].y,(unsigned long)r[0].width,(unsigned long)r[0].height,(unsigned long)n]);\n'
     ' std::vector<uint64_t> d(4*n);\n'
     ' for(NSUInteger i=0;i<n;i++){d[4*i]=r[i].x;d[4*i+1]=r[i].y;d[4*i+2]=r[i].width;d[4*i+3]=r[i].height;}\n'
     ' ENCODE([self check:nmb_render_set_scissors(self.handle,d.data(),n) what:"setScissorRects"]);\n}\n'
     '- (void)setViewport:(MTLViewport)v {\n if(self.cen)visionCenViewport(',
     'kit 35: setViewports:count: and setScissorRects:count: reach the runtime'),
])
# kit 36: the amplification count and mappings a census encoder is given are kept (amp rows)
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static void visionAfterPass(id encoder);\n',
     'static void visionAfterPass(id encoder);\nstatic void visionCenAmp(id encoder,NSUInteger count,const uint32_t *maps);\n',
     'kit 36: declaration'),
    (' ENCODE([self check:nmb_render_set_vertex_amplification(self.handle,(uint64_t)count,mapped?maps:NULL) what:"setVertexAmplificationCount"]);',
     ' if(self.cen)visionCenAmp(self,count,mapped?maps:NULL);\n ENCODE([self check:nmb_render_set_vertex_amplification(self.handle,(uint64_t)count,mapped?maps:NULL) what:"setVertexAmplificationCount"]);',
     'kit 36: the amplification setting of a census pass'),
])

# kit 37: DontCare loads keep the texels, resources made resident and fragment buffers/samplers are noted, surface writes counted, process counters
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static std::atomic<uint64_t> gCommits,gCommitFailures,gPipelines,gProblems,gCompleted,gWaitTimeouts;\n',
     'static std::atomic<uint64_t> gCommits,gCommitFailures,gPipelines,gProblems,gCompleted,gWaitTimeouts;\nstatic std::atomic<uint64_t> gPsQ,gPsTx,gPsPres;\n',
     'kit 37: process counters'),
    ('static void visionCenAmp(id encoder,NSUInteger count,const uint32_t *maps);\n',
     'static void visionCenAmp(id encoder,NSUInteger count,const uint32_t *maps);\nstatic void visionCenUse(id encoder,id resource);\n'
     'static void visionCenFragBuf(id encoder,id buffer,NSUInteger offset,NSUInteger index);\nstatic void visionCenFragSampler(id encoder,NSUInteger index);\n'
     'static bool visionDcLoad(void);\nstatic void visionDcLoadNote(id texture,int kind);\nstatic void visionSurfWrite(id texture);\n',
     'kit 37: declarations'),
    ('- (void)use:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(uint64_t)stages {\n if(!resource)return;\n',
     '- (void)use:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(uint64_t)stages {\n if(!resource)return;\n if(self.cen)visionCenUse(self,resource);\n',
     'kit 37: textures made resident are listed'),
    ('- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassBuffer(self,buffer,offset,index,stage);\n',
     '- (void)buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassBuffer(self,buffer,offset,index,stage);\n if(self.cen && stage==2)visionCenFragBuf(self,buffer,offset,index);\n',
     'kit 37: fragment buffers'),
    ('- (void)sampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassSampler(self,sampler,index,stage);\n',
     '- (void)sampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage {\n if(self.rpNote)visionPassSampler(self,sampler,index,stage);\n if(self.cen && stage==2)visionCenFragSampler(self,index);\n',
     'kit 37: fragment samplers'),
    ('out.texture=texture.handle;out.level=a.level;out.slice=a.slice;out.depth_plane=a.depthPlane;out.load=a.loadAction;out.store=a.storeAction;',
     'out.texture=texture.handle;out.level=a.level;out.slice=a.slice;out.depth_plane=a.depthPlane;out.load=a.loadAction;out.store=a.storeAction;\n'
     '  if(a.loadAction==MTLLoadActionDontCare && visionDcLoad() && ((texture.descriptor.options>>4)&15)!=3){out.load=MTLLoadActionLoad;visionDcLoadNote(texture,a==d.depthAttachment?1:a==d.stencilAttachment?2:0);}\n'
     '  visionSurfWrite(texture);',
     'kit 37: a DontCare load keeps the attachment'),
    ('- (id<MTLCommandQueue>)newCommandQueue {\n NmbQueue *handle=nmb_queue_new(gDevice);',
     '- (id<MTLCommandQueue>)newCommandQueue {\n gPsQ++;\n NmbQueue *handle=nmb_queue_new(gDevice);',
     'kit 37: queues'),
    ('- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {return [self textureWithDescriptor:d offset:UINT64_MAX];}',
     '- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {gPsTx++;id<MTLTexture> made=[self textureWithDescriptor:d offset:UINT64_MAX];visionCtexNote(d,made!=nil);return made;}',
     'kit 49: textures (compressed formats noted)'),
    ('- (void)presentDrawable:(id<MTLDrawable>)drawable {[self addCompletedHandler:',
     '- (void)presentDrawable:(id<MTLDrawable>)drawable {gPsPres++;[self addCompletedHandler:',
     'kit 37: presents'),
])

# kit 38: the stencil reference values the census encoder holds, and the name of the pipeline whose set was refused
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('- (void)setStencilReferenceValue:(uint32_t)v {if(gDrawStats)',
     '- (void)setStencilReferenceValue:(uint32_t)v {if(self.cen)visionCenState(self,4,[NSString stringWithFormat:@"%u/%u",v,v]);if(gDrawStats)',
     'kit 38: stencil reference'),
    ('- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {\n',
     '- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {\n if(self.cen)visionCenState(self,4,[NSString stringWithFormat:@"%u/%u",f,b]);\n',
     'kit 38: stencil references'),
    (' ENCODE([self check:nmb_render_set_pipeline(self.handle,[(NBRenderPipeline *)state handle]) what:"setRenderPipelineState"]);',
     ' visionSetPipeName(state);\n ENCODE([self check:nmb_render_set_pipeline(self.handle,[(NBRenderPipeline *)state handle]) what:"setRenderPipelineState"]);',
     'kit 38: the pipeline being set, named in a refusal'),
])

# kit 40: draws left out of the presented layer target's passes while a probe is found (visionPbSkip), told apart by their first L draws
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static void visionCenAmp(id encoder,NSUInteger count,const uint32_t *maps);\n',
     'static void visionCenAmp(id encoder,NSUInteger count,const uint32_t *maps);\nstatic BOOL visionPbSkip(id encoder);\n',
     'kit 40: the draw hook is declared'),
    (' struct Skip {unsigned pass,first,last;};\n',
     ' if(visionPbSkip(self))return YES;\n struct Skip {unsigned pass,first,last;};\n',
     'kit 40: a pass of the presented target runs its first L draws'),
])

# kit 41: generateMipmaps that succeed are counted and the first few said (mipok), refusals stay mipsoft
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static BOOL visionPbSkip(id encoder);\n',
     'static BOOL visionPbSkip(id encoder);\nstatic void visionMipmapOk(unsigned format,unsigned type,unsigned levels,unsigned w,unsigned h,unsigned ms);\n',
     'kit 41: mipmap successes are declared'),
    (' ENCODE(if(!nmb_blit_generate_mipmaps(self.handle,[(NBTexture *)t handle]))visionMipmapSoft(what.c_str(),nmb_last_error()));\n',
     ' {const unsigned pf=(unsigned)t.pixelFormat,ty=(unsigned)t.textureType,lv=(unsigned)t.mipmapLevelCount,tw=(unsigned)t.width,th=(unsigned)t.height,ms=(unsigned)t.sampleCount;\n'
     '  ENCODE(if(nmb_blit_generate_mipmaps(self.handle,[(NBTexture *)t handle]))visionMipmapOk(pf,ty,lv,tw,th,ms);else visionMipmapSoft(what.c_str(),nmb_last_error()));}\n',
     'kit 41: a mipmap chain made is counted'),
])

# kit 42: an _sRGB extended-range texture's mips are made on the CPU in linear light from the level 0 the app uploaded
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static bool visionVirtualReplace(id texture,MTLRegion r,uint64_t slice,const void *bytes,NSUInteger row);   // SharedTexture.inc\n',
     'static bool visionVirtualReplace(id texture,MTLRegion r,uint64_t slice,const void *bytes,NSUInteger row);   // SharedTexture.inc\n'
     'static void visionXrSrgbKeep(id texture,MTLRegion r,NSUInteger level,NSUInteger slice,const void *bytes,NSUInteger row);\nstatic bool visionXrSrgbMips(id texture);\n',
     'kit 42: the xr sRGB hooks are declared'),
    (' if(_virtualWidth && level==0 && visionVirtualReplace(self,r,slice,bytes,row))return;\n',
     ' visionXrSrgbKeep(self,r,level,slice,bytes,row);\n if(_virtualWidth && level==0 && visionVirtualReplace(self,r,slice,bytes,row))return;\n',
     'kit 42: level 0 of an xr sRGB texture is kept'),
    (' {const unsigned pf=(unsigned)t.pixelFormat,',
     ' if(visionXrSrgbMips(t))return;\n {const unsigned pf=(unsigned)t.pixelFormat,',
     'kit 42: an xr sRGB chain is made on the CPU where level 0 was kept'),
])

# kit 43: the ledger of writes to mipmapped textures and the repair of a stale chain
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static void visionXrSrgbKeep(id texture,MTLRegion r,NSUInteger level,NSUInteger slice,const void *bytes,NSUInteger row);\n',
     'static void visionXrSrgbKeep(id texture,MTLRegion r,NSUInteger level,NSUInteger slice,const void *bytes,NSUInteger row);\n'
     'static void visionMipWrite(id texture,char kind,NSUInteger level);\nstatic void visionMipSeen(id encoder,id texture);\n',
     'kit 43: the ledger is declared'),
    (' visionXrSrgbKeep(self,r,level,slice,bytes,row);\n',
     ' visionXrSrgbKeep(self,r,level,slice,bytes,row);\n visionMipWrite(self,level==0?\'R\':\'r\',level);\n',
     'kit 43: replaceRegion'),
    ('  visionSurfWrite(texture);',
     '  visionSurfWrite(texture);visionMipWrite(texture,\'P\',a.level);',
     'kit 43: a pass renders to a level'),
    (' if(![self textures:NB_OBJECTS(s,d) count:2])return;\n visionCensusBlit(d);\n',
     ' if(![self textures:NB_OBJECTS(s,d) count:2])return;\n visionCensusBlit(d);\n visionMipWrite(d,dl==0?\'T\':\'t\',dl);\n',
     'kit 43: texture to texture'),
    (' if(![self buffers:NB_OBJECTS(s) count:1] || ![self textures:NB_OBJECTS(d) count:1])return;\n if(gLogTextures && textureLogTurn()) {\n  const NmbTextureDescriptor t=[(NBTexture *)d descriptor];\n  GLOG(@"native-metal: texture-log %llu bufferToTexture',
     ' if(![self buffers:NB_OBJECTS(s) count:1] || ![self textures:NB_OBJECTS(d) count:1])return;\n visionMipWrite(d,level==0?\'B\':\'b\',level);\n if(gLogTextures && textureLogTurn()) {\n  const NmbTextureDescriptor t=[(NBTexture *)d descriptor];\n  GLOG(@"native-metal: texture-log %llu bufferToTexture',
     'kit 43: buffer to texture'),
    (' if(visionXrSrgbMips(t))return;\n',
     ' visionMipWrite(t,\'G\',0);\n if(visionXrSrgbMips(t))return;\n',
     'kit 43: a chain is made'),
    (' if(self.cen && stage==2)visionCenFragTex(self,texture,index);\n',
     ' if(self.cen && stage==2)visionCenFragTex(self,texture,index);\n if(texture && stage==2)visionMipSeen(self,texture);\n',
     'kit 43: a fragment texture is bound'),
])

# kit 46: a compute dispatch the runtime refuses is dropped (cskip), a render pipeline it makes none of is answered by one that draws nothing (pnull, pskip), and the
# refusal rows name the kernel
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static bool visionDrawFail(NSDictionary *bound,id state,const char *what,const char *error,NSString *params);\n',
     'static bool visionDrawFail(NSDictionary *bound,id state,const char *what,const char *error,NSString *params);\n'
     'static bool visionComputeFail(id encoder,const char *what,const char *error);\nstatic bool visionPipeNull(MTLRenderPipelineDescriptor *d,NSString *why);\nstatic void visionNullSkip(void);\n',
     'kit 46: the hooks are declared'),
    ('@property(nonatomic) uint32_t stateFormat;   // its colour 0 pixel format (the DF rows)\n@end\n',
     '@property(nonatomic) uint32_t stateFormat;   // its colour 0 pixel format (the DF rows)\n@property(nonatomic) BOOL nullPipe;   // kit 46: made in place of a refused pipeline: it has no runtime handle and draws nothing\n@end\n',
     'kit 46: a null pipeline is told apart'),
    ('@property(nonatomic,strong) id curState;\n',
     '@property(nonatomic,strong) id curState;\n@property(nonatomic) BOOL nullDraw;   // kit 46: the pipeline set is a null one: the draws are skipped\n',
     'kit 46: the encoder knows its pipeline is a null one'),
    (' visionSetPipeName(state);\n ENCODE([self check:nmb_render_set_pipeline(self.handle,[(NBRenderPipeline *)state handle]) what:"setRenderPipelineState"]);\n',
     ' visionSetPipeName(state);\n self.nullDraw=((NBRenderPipeline *)state).nullPipe;\n if(self.nullDraw)return;\n ENCODE([self check:nmb_render_set_pipeline(self.handle,[(NBRenderPipeline *)state handle]) what:"setRenderPipelineState"]);\n',
     'kit 46: a null pipeline is not set in the runtime'),
    (' if(visionPbSkip(self))return YES;\n',
     ' if(self.nullDraw){visionNullSkip();return YES;}\n if(visionPbSkip(self))return YES;\n',
     'kit 46: a draw with a null pipeline is skipped'),
    ('  visionPipelineFailDiag(d,why);\n  if(error)*error=nbError([@"render pipeline: " stringByAppendingString:why]);\n  return nil;\n }\n',
     '  visionPipelineFailDiag(d,why);\n  if(visionPipeNull(d,why)) {\n   NBRenderPipeline *none=[NBRenderPipeline new];none.handle=nullptr;none.nullPipe=YES;none.stateFormat=(uint32_t)d.colorAttachments[0].pixelFormat;\n'
     '   visionPipelineNote(d,none);if(error)*error=nil;return (id<MTLRenderPipelineState>)none;\n  }\n  if(error)*error=nbError([@"render pipeline: " stringByAppendingString:why]);\n  return nil;\n }\n',
     'kit 46: a refused render pipeline is answered by one that draws nothing'),
    (' ENCODE([self check:nmb_compute_dispatch(self.handle,s.data(),g.data(),threads) what:"dispatch"]);\n',
     ' ENCODE(if(!nmb_compute_dispatch(self.handle,s.data(),g.data(),threads)){const char *why=nmb_last_error();if(!visionComputeFail(self,"dispatch",why))[self check:false what:"dispatch"];});\n',
     'kit 46: a refused dispatch is dropped'),
    (' ENCODE([self check:nmb_compute_dispatch_indirect(self.handle,[(NBBuffer *)buffer handle],offset,g.data()) what:"indirect dispatch"]);\n',
     ' ENCODE(if(!nmb_compute_dispatch_indirect(self.handle,[(NBBuffer *)buffer handle],offset,g.data())){const char *why=nmb_last_error();if(!visionComputeFail(self,"indirect dispatch",why))[self check:false what:"indirect dispatch"];});\n',
     'kit 46: a refused indirect dispatch is dropped'),
])


# kit 51: the draws that hit each null pipeline, by kind (pnd rows): direct, indexed, indirect, patch, and how many of them are instanced.
_fe = root / 'drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm'
_ft = _fe.read_text()
_site = 'if([self skipDraw])return;'
if _ft.count(_site) != 4:
    sys.exit(f'vision-metal: {_fe} has {_ft.count(_site)} of {_site!r}, not 4')
for _kind, _inst in ((0, 'i'), (1, 'i'), (2, '0'), (3, '0')):
    _ft = _ft.replace(_site, f'if([self skipDrawKind:{_kind} inst:{_inst}])return;', 1)
_fe.write_text(_ft)
print('vision-metal: staged NativeBridgeMetalFrontend.mm: the four draw sites say what kind of draw they are (skipDrawKind)')
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('- (BOOL)skipDraw {\n if(self.rpNote)visionPassFirstDraw(self);',
     '- (BOOL)skipDrawKind:(int)kind inst:(NSUInteger)inst {\n if(self.nullDraw)visionNullKind(self.curState,kind,inst);\n return [self skipDraw];\n}\n- (BOOL)skipDraw {\n if(self.rpNote)visionPassFirstDraw(self);',
     'kit 51: the draw kinds of a null pipeline are counted'),
    ('static void visionNullSkip(void);',
     'static void visionNullSkip(void);\nstatic void visionNullKind(id state,int kind,NSUInteger inst);\nstatic NSString *visionPnullKey(MTLRenderPipelineDescriptor *d);',
     'kit 51: the draw-kind hooks are declared'),
    ('none.nullPipe=YES;',
     'none.nullPipe=YES;objc_setAssociatedObject(none,"pnk",visionPnullKey(d),OBJC_ASSOCIATION_RETAIN_NONATOMIC);',
     'kit 51: a null pipeline carries its names'),
])


pl = root / 'drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm'
text = pl.read_text()
for old, new in VISION_EDITS:
    if text.count(old) != 1:
        sys.exit(f'vision-metal: NativeAdrenoMetalPlugin.mm has {text.count(old)} of {old!r}, not 1')
    text = text.replace(old, new)
head, sep, rest = text.partition('\n\n')           # the hook defines come first, then the file's own text
text = head + '\n\nstatic const char *visionTurnipNote();   // VisionVirtgpu.inc\nstatic void visionRouteNote(unsigned port);\nstatic bool visionCensusRows();\n\n' + rest
pl.write_text(text)
print("vision-metal: staged NativeAdrenoMetalPlugin.mm: the failure rows carry the Turnip build's last start-up step, and the route note")

# kit 53: the copy of a shared texture follows the write (SharedTexture.inc). A CPU write marks it when replaceRegion returns; every GPU write
# is remembered on its command buffer and marks it again in -finish, which runs when the GPU is done.
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static void visionMipWrite(id texture,char kind,NSUInteger level);\nstatic void visionMipSeen(id encoder,id texture);\n',
     'static void visionMipWrite(id texture,char kind,NSUInteger level);\nstatic void visionMipSeen(id encoder,id texture);\n'
     'static void visionShareDirty(id texture);\nstatic void visionShareGpu(id buffer,id texture);\nstatic void visionShareDone(id buffer);\n'
     'struct VisionShareAfter {__unsafe_unretained id texture;~VisionShareAfter() {visionShareDirty(texture);}};\n',
     'kit 53: the share marks are declared'),
    ('@property(nonatomic,strong) NSMutableSet *writtenSurfaces;\n',
     '@property(nonatomic,strong) NSMutableSet *writtenSurfaces;\n'
     '@property(nonatomic,strong) NSMutableArray *sharesWritten;   // shared textures this buffer writes (SharedTexture.inc)\n',
     'kit 53: a command buffer carries the shared textures it writes'),
    (" visionMipWrite(self,level==0?'R':'r',level);\n",
     " visionMipWrite(self,level==0?'R':'r',level);\n const VisionShareAfter shareAfter={self};\n",
     'kit 53: a CPU write marks its share once the texels are in'),
    ("  visionSurfWrite(texture);visionMipWrite(texture,'P',a.level);",
     "  visionSurfWrite(texture);visionMipWrite(texture,'P',a.level);visionShareGpu(self,texture);",
     'kit 53: an attachment is a GPU write'),
    ('   [_resourceOwners addObject:resolve];if(resolve.surface){[_surfaces addObject:resolve];[_writtenSurfaces addObject:resolve];}\n',
     '   [_resourceOwners addObject:resolve];if(resolve.surface){[_surfaces addObject:resolve];[_writtenSurfaces addObject:resolve];}\n'
     '   visionShareGpu(self,resolve);\n',
     'kit 53: a resolve target is a GPU write'),
    (" visionMipWrite(d,dl==0?'T':'t',dl);\n", " visionMipWrite(d,dl==0?'T':'t',dl);\n visionShareGpu(self.commandBuffer,d);\n",
     'kit 53: texture to texture is a GPU write'),
    (" visionMipWrite(d,level==0?'B':'b',level);\n", " visionMipWrite(d,level==0?'B':'b',level);\n visionShareGpu(self.commandBuffer,d);\n",
     'kit 53: buffer to texture is a GPU write'),
    (" visionMipWrite(t,'G',0);\n if(visionXrSrgbMips(t))return;\n",
     " visionMipWrite(t,'G',0);\n if(visionXrSrgbMips(t))return;\n visionShareGpu(self.commandBuffer,t);\n",
     'kit 53: a mipmap chain is a GPU write'),
    (' if(texture)[_commandBuffer.resourceOwners addObject:texture];\n [self dumpBind:texture index:index stage:stage+4];\n',
     ' if(texture)[_commandBuffer.resourceOwners addObject:texture];\n'
     ' if(texture && stage==0 && (texture.usage&MTLTextureUsageShaderWrite))visionShareGpu(_commandBuffer,texture);\n'
     ' [self dumpBind:texture index:index stage:stage+4];\n',
     'kit 53: a writable texture of a compute encoder is a GPU write'),
    (' [_commandBuffer.resourceOwners addObject:resource];\n const uint64_t u=(uint64_t)usage;\n',
     ' [_commandBuffer.resourceOwners addObject:resource];\n'
     ' if(texture && (usage&MTLResourceUsageWrite))visionShareGpu(_commandBuffer,resource);\n'
     ' const uint64_t u=(uint64_t)usage;\n',
     'kit 53: useResource for writing is a GPU write'),
    (' surfacesync::end(surfaceTicket);   // its GPU work is done: a lock of its surfaces waits for it no more\n',
     ' surfacesync::end(surfaceTicket);   // its GPU work is done: a lock of its surfaces waits for it no more\n visionShareDone(self);\n',
     'kit 53: the shared textures written are marked when the GPU is done'),
])

# kit 55: the marks of the pipelines, what a marked draw needs from its encoder (fragment textures, resources made resident, fragment
# buffer 0) and the two places a sampled command buffer comes back to (SharedTexture.inc; backboardd only).
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static void visionNullSkip(void);\n',
     'static void visionNullSkip(void);\nstatic void visionK55Draw(id encoder,NSUInteger instances);\nstatic void visionK55AfterPass(id encoder);\nstatic void visionK55Done(id buffer);\n',
     'kit 55: declarations'),
    ('@property(nonatomic) NSUInteger virtualWidth,virtualHeight;',
     '@property(nonatomic) char k55w,k55g;@property(nonatomic) uint32_t k55win;   // kit 55: how level 0 was last written, a chain made since, the ico window it was taken in\n'
     '@property(nonatomic) NSUInteger virtualWidth,virtualHeight;',
     'kit 55: a texture keeps how it was written'),
    ('@property(nonatomic) BOOL nullPipe;   // kit 46',
     '@property(nonatomic) uint32_t k55;   // kit 55: what the measuring rows watch it for (0: nothing)\n@property(nonatomic) BOOL nullPipe;   // kit 46',
     'kit 55: a pipeline carries its mark'),
    ('@property(nonatomic) BOOL nullDraw;   // kit 46',
     '@property(nonatomic) uint32_t k55;   // kit 55: the mark of the pipeline set\n@property(nonatomic) BOOL nullDraw;   // kit 46',
     'kit 55: the encoder knows the mark'),
    ('@property(nonatomic,strong) NSMutableArray *sharesWritten;',
     '@property(nonatomic,strong) id k55occ;   // kit 55: the query result bytes sampled\n@property(nonatomic,strong) NSMutableArray *sharesWritten;',
     'kit 55: a command buffer carries its query sample'),
    ('@interface NBEncoder : NBObject\n@property(nonatomic) NmbEncoder *handle;\n',
     '@interface NBEncoder : NBObject {\n@public   // kit 55 (bound objects are kept alive by the command buffer): fragment textures 0..7, the last resources made resident, fragment buffer 0\n'
     ' __unsafe_unretained id k55tex[8],k55use[6],k55fb;NSUInteger k55fo;unsigned k55un;\n}\n@property(nonatomic) NmbEncoder *handle;\n',
     'kit 55: what an encoder keeps for a marked draw'),
    (' self.nullDraw=((NBRenderPipeline *)state).nullPipe;\n',
     ' self.nullDraw=((NBRenderPipeline *)state).nullPipe;\n self.k55=((NBRenderPipeline *)state).k55;\n',
     'kit 55: the mark of the pipeline set'),
    ('- (BOOL)skipDrawKind:(int)kind inst:(NSUInteger)inst {\n',
     '- (BOOL)skipDrawKind:(int)kind inst:(NSUInteger)inst {\n if(self.k55)visionK55Draw(self,inst);\n',
     'kit 55: a marked draw is counted'),
    (' if(buffer)[_commandBuffer.resourceOwners addObject:buffer];\n if(gDrawStats)[self noteState:kDSBuffer',
     ' if(buffer)[_commandBuffer.resourceOwners addObject:buffer];\n if(index==0 && stage==2){k55fb=buffer;k55fo=offset;}\n if(gDrawStats)[self noteState:kDSBuffer',
     'kit 55: fragment buffer 0'),
    (' if(gDrawStats)[self noteState:kDSOffset key:',
     ' if(index==0 && stage==2)k55fo=offset;\n if(gDrawStats)[self noteState:kDSOffset key:',
     'kit 55: its offset'),
    (' if(gDrawStats)[self noteState:kDSBytes key:',
     ' if(index==0 && stage==2)k55fb=nil;\n if(gDrawStats)[self noteState:kDSBytes key:',
     'kit 55: bytes in its place'),
    (' if(texture && gWatchSources)[_commandBuffer watchTexture:(NBTexture *)texture];\n',
     ' if(stage==2 && index<8)k55tex[index]=texture;\n if(texture && gWatchSources)[_commandBuffer watchTexture:(NBTexture *)texture];\n',
     'kit 55: the fragment textures bound'),
    (' if(texture && stage==0 && (texture.usage&MTLTextureUsageShaderWrite))visionShareGpu(_commandBuffer,texture);\n',
     ' if(texture && stage==0 && (texture.usage&MTLTextureUsageShaderWrite)){visionShareGpu(_commandBuffer,texture);((NBTexture *)texture).k55w=\'C\';}\n',
     'kit 55: a compute write is noted'),
    (' if(texture && (usage&MTLResourceUsageWrite))visionShareGpu(_commandBuffer,resource);\n',
     ' if(texture && (usage&MTLResourceUsageWrite))visionShareGpu(_commandBuffer,resource);\n'
     ' if(texture){k55use[k55un++%6]=resource;if(usage&MTLResourceUsageWrite)((NBTexture *)resource).k55w=\'C\';}\n',
     'kit 55: textures made resident'),
    (' visionAfterPass(self);\n',
     ' visionAfterPass(self);\n visionK55AfterPass(self);\n',
     'kit 55: the query results are copied after their pass'),
    (' visionShareDone(self);\n',
     ' visionShareDone(self);\n visionK55Done(self);\n',
     'kit 55: the sample is read when the GPU is done'),
])

# The camera in place of the synthetic room (Passthrough.inc; nothing without asoft-cam=1): a pipeline's kind, the encoder's copy of it, the
# mark on the room's texture, the draws left out in backboardd and the alpha row of wakeboardd.
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static void visionK55Draw(id encoder,NSUInteger instances);\n',
     'static void visionK55Draw(id encoder,NSUInteger instances);\nstatic void visionCamPipe(MTLRenderPipelineDescriptor *d,id state);\nstatic void visionCamPass(id encoder,MTLRenderPassDescriptor *d);\nstatic bool visionCamDraw(id encoder);\nstatic void visionCamAfterPass(id encoder);\n',
     'camera: declarations'),
    ('@property(nonatomic) char k55w,k55g;',
     '@property(nonatomic) BOOL camRoom;   // camera: the synthetic room is drawn into it (an fsCompose draw sampled it)\n@property(nonatomic) char k55w,k55g;',
     'camera: the mark of the room\'s texture'),
    ('@property(nonatomic) uint32_t k55;   // kit 55: what the measuring rows watch it for (0: nothing)\n',
     '@property(nonatomic) uint32_t k55;   // kit 55: what the measuring rows watch it for (0: nothing)\n@property(nonatomic) uint32_t cam;   // camera: kCamCompose, kCamRoom or 0\n',
     'camera: a pipeline\'s kind'),
    ('@property(nonatomic) uint32_t k55;   // kit 55: the mark of the pipeline set\n',
     '@property(nonatomic) uint32_t k55;   // kit 55: the mark of the pipeline set\n@property(nonatomic) uint32_t cam,camPass;   // camera: the kind of the pipeline set; the pass is the room\'s: 0 not looked, 1 no, 2 yes\n@property(nonatomic,strong) id camTarget;   // camera: colour 0 of the pass\n',
     'camera: the encoder knows the kind'),
    (' if(made)visionPassBegin(made,d);\n',
     ' if(made){visionPassBegin(made,d);visionCamPass(made,d);}\n',
     'camera: the encoder keeps its pass\'s colour 0'),
    (' self.k55=((NBRenderPipeline *)state).k55;\n',
     ' self.k55=((NBRenderPipeline *)state).k55;\n self.cam=((NBRenderPipeline *)state).cam;\n',
     'camera: the kind of the pipeline set'),
    (' visionK55Pipe(d,state);\n',
     ' visionK55Pipe(d,state);\n visionCamPipe(d,state);\n',
     'camera: a new pipeline is classified'),
    (' if(self.k55)visionK55Draw(self,inst);\n',
     ' if(self.k55)visionK55Draw(self,inst);\n if(self.cam && visionCamDraw(self))return YES;\n',
     'camera: the room\'s draws are left out'),
    (' visionAfterPass(self);\n visionK55AfterPass(self);\n',
     ' visionAfterPass(self);\n visionK55AfterPass(self);\n visionCamAfterPass(self);\n',
     'camera: the alpha of the display\'s surface'),
])

# kit 59: fragment explicit imageblocks (SharedTexture.inc): a pass that sets imageblockSampleLength gets the two word attachments, and a
# pipeline that needs them draws only in such a pass.
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static void visionNullSkip(void);',
     'static void visionNullSkip(void);\nextern "C" bool nmb_render_pipeline_imageblock(const NmbRenderPipeline *pipeline);\n'
     'static void visionImageblockSaid(int which,NSString *text);\nstatic bool visionImageblockWords(MTLRenderPassDescriptor *d);\n'
     'static MTLRenderPassDescriptor *visionImageblockPass(MTLRenderPassDescriptor *d,id<MTLDevice> device);\n'
     'static void visionRefusedWhy(MTLRenderPipelineDescriptor *d,NSString *why);\nstatic void visionBtOk(MTLRenderPipelineDescriptor *d);\n'
     'static bool visionImageblockBroken(uint64_t key);static void visionBtUse(uint64_t key);static uint64_t visionBtKey(MTLRenderPipelineDescriptor *d);\n'
     'static bool visionPipelineSkipped(NSString *why,NSString *names,NSString *label);',
     'kit 59: declarations'),
    ('  visionPipelineFailDiag(d,why);\n',
     '  visionPipelineFailDiag(d,why);\n  visionRefusedWhy(d,why);\n',
     'kit 60: a refused render pipeline says why'),
    (' if(!renderDescriptor(d,p,error)) {\n',
     ' if(!renderDescriptor(d,p,error)) {\n  visionRefusedWhy(d,error?(*error).localizedDescription:@"descriptor");\n',
     'kit 60: and so does a descriptor the bridge takes none of'),
    ('@property(nonatomic) BOOL nullPipe;   // kit 46',
     '@property(nonatomic) BOOL btPipe;   // kit 59: its attachments hold an imageblock\'s words\n@property(nonatomic) uint64_t btKey;   // kit 64: its samples and color 0 format\n@property(nonatomic,copy) NSString *names;   // kit 65: its functions, for the rows of a skip\n@property(nonatomic) BOOL nullPipe;   // kit 46',
     'kit 59: a pipeline of an imageblock is told apart'),
    ('@property(nonatomic) BOOL nullDraw;   // kit 46',
     '@property(nonatomic) BOOL btPass;   // kit 59: the pass has the imageblock\'s words\n@property(nonatomic) BOOL nullDraw;   // kit 46',
     'kit 59: the encoder knows its pass'),
    ('- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {\n NmbRenderPassDescriptor pass={};\n',
     '- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {\n d=visionImageblockPass(d,self.device);\n NmbRenderPassDescriptor pass={};\n',
     'kit 59: the pass of an imageblock takes the word attachments'),
    (' if(made){visionPassBegin(made,d);visionCamPass(made,d);}\n',
     ' if(made){((NBRenderEncoder *)made).btPass=visionImageblockWords(d);visionPassBegin(made,d);visionCamPass(made,d);}\n',
     'kit 59: the encoder keeps whether its pass has them'),
    (' self.nullDraw=((NBRenderPipeline *)state).nullPipe;\n',
     ' self.nullDraw=((NBRenderPipeline *)state).nullPipe;\n if(((NBRenderPipeline *)state).btPipe && !self.btPass){self.nullDraw=YES;visionImageblockSaid(4,@"bt no pass: draw skipped");}\n'
     ' if(((NBRenderPipeline *)state).btPipe && visionImageblockBroken(((NBRenderPipeline *)state).btKey))self.nullDraw=YES;\n'
     ' else if(((NBRenderPipeline *)state).btPipe && !self.nullDraw)visionBtUse(((NBRenderPipeline *)state).btKey);\n',
     'kit 59: a pipeline of an imageblock draws only where its words are'),
    ('NBRenderPipeline *state=[NBRenderPipeline new];state.handle=handle;',
     'NBRenderPipeline *state=[NBRenderPipeline new];state.handle=handle;state.names=[NSString stringWithFormat:@"v=%@ f=%@ s%lu c%lu",d.vertexFunction.name,d.fragmentFunction.name,(unsigned long)d.rasterSampleCount,(unsigned long)d.colorAttachments[0].pixelFormat];state.btPipe=nmb_render_pipeline_imageblock(handle);state.btKey=visionBtKey(d);if(state.btPipe)visionImageblockSaid(0,@"bt pipe ok");visionBtOk(d);',
     'kit 59: a new pipeline says whether it holds one'),
])

# The frame trace and the empty-present fill (FrameTrace.inc; nothing without asoft-frametrace=1 or asoft-framefill=1): the passes,
# draws, constants and sampled layers of the full-screen targets, the shared events and the commits.
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('static void visionCamAfterPass(id encoder);\n',
     'static void visionCamAfterPass(id encoder);\nstatic void ftPassBegin(id encoder,MTLRenderPassDescriptor *d);\nstatic void ftPassEnd(id encoder);\n'
     'static void ftBuffer(id encoder,id buffer,NSUInteger offset);\nstatic void ftBytes(id encoder,const void *bytes,NSUInteger length);\n'
     'static void ftTexture(id encoder,id texture,uint32_t stage);\nstatic void ftEvent(id buffer,id event,uint64_t value,bool signal);\nstatic void ftCommit(id buffer);\nstatic void ftWrite(id buffer,id texture,bool compute);\nstatic void ftSharedSeen(IOSurfaceRef surface);\nstatic id<MTLTexture> ftStale(id encoder,id<MTLTexture> texture,uint32_t stage);\n'
     'static bool ftSlots();\nstatic void ftBind(id encoder,id buffer,NSUInteger offset,NSUInteger index,uint32_t stage);\n'
     'static void ftOffset(id encoder,NSUInteger offset,NSUInteger index,uint32_t stage);\nstatic void ftBindBytes(id encoder,const void *bytes,NSUInteger length,NSUInteger index,uint32_t stage);\n'
     'static void ftDrawn(id encoder);\nstatic void ftTexBind(id encoder,id texture,NSUInteger index,uint32_t stage);\nstatic void ftTexUse(id encoder,id resource,NSUInteger usage);\n',
     'frame trace: declarations'),
    ('@property(nonatomic,strong) id camTarget;   // camera: colour 0 of the pass\n',
     '@property(nonatomic,strong) id camTarget;   // camera: colour 0 of the pass\n@property(nonatomic) uint32_t ftSid,ftDraws,ftLoad,ftConst,ftBinds,ftOwn,ftLayer;   // frame trace: a full-screen target\'s pass\n',
     'frame trace: what a pass keeps'),
    ('@property(nonatomic,strong) NSMutableSet *writtenSurfaces;\n',
     '@property(nonatomic,strong) NSMutableSet *writtenSurfaces;\n@property(nonatomic,strong) id ft;   // frame trace: its record (FrameTrace.inc)\n',
     'frame trace: what a command buffer keeps'),
    ('visionCamPass(made,d);}\n', 'visionCamPass(made,d);ftPassBegin(made,d);}\n', 'frame trace: a pass begins'),
    (' if(self.nullDraw)visionNullKind(self.curState,kind,inst);\n return [self skipDraw];\n',
     ' if(self.nullDraw)visionNullKind(self.curState,kind,inst);\n const BOOL skip=[self skipDraw];\n if(self.ftSid && !skip)self.ftDraws++;\n if(!skip && ftSlots())ftDrawn(self);\n return skip;\n',
     'frame trace: the draws that are encoded'),
    (' if(self.rpNote)visionPassBuffer(self,buffer,offset,index,stage);\n',
     ' if(self.rpNote)visionPassBuffer(self,buffer,offset,index,stage);\n if(_commandBuffer.ft)ftBuffer(self,buffer,offset);\n if(ftSlots())ftBind(self,buffer,offset,index,stage);\n',
     'frame trace: the first constants of a pass'),
    (' if(self.rpNote)visionPassBytes(self,bytes,length,index,stage);\n',
     ' if(self.rpNote)visionPassBytes(self,bytes,length,index,stage);\n if(_commandBuffer.ft)ftBytes(self,bytes,length);\n if(ftSlots())ftBindBytes(self,bytes,length,index,stage);\n',
     'frame trace: and its bytes'),
    (' if(self.rpNote)visionPassBind(self,texture,index,stage);\n',
     ' if(self.rpNote)visionPassBind(self,texture,index,stage);\n if(_commandBuffer.ft)ftTexture(self,texture,stage);\n',
     'frame trace: the sampled layer'),
    ('- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage {\n',
     '- (void)texture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage {\n texture=ftStale(self,texture,stage);\n if(ftSlots())ftTexBind(self,texture,index,stage);\n',
     'old pictures: wakeboardd composites the last new one (asoft-stale=0: as asked)'),
    (' visionCamAfterPass(self);\n', ' visionCamAfterPass(self);\n ftPassEnd(self);\n', 'frame trace: a pass ends'),
    ('- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {\n',
     '- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {\n if(ftSlots())ftOffset(self,offset,index,stage);\n',
     'frame trace: an offset alone'),
    ('- (void)dispatch:(MTLSize)size group:(MTLSize)group threads:(bool)threads {\n',
     '- (void)dispatch:(MTLSize)size group:(MTLSize)group threads:(bool)threads {\n if(ftSlots())ftDrawn(self);\n',
     'frame trace: a dispatch'),
    ('- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset threadsPerThreadgroup:(MTLSize)group {\n',
     '- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset threadsPerThreadgroup:(MTLSize)group {\n if(ftSlots())ftDrawn(self);\n',
     'frame trace: an indirect dispatch'),
    (' if([(id)event isKindOfClass:[NBSharedEvent class]]) {if(signal)', ' ftEvent(self,event,value,signal);\n if([(id)event isKindOfClass:[NBSharedEvent class]]) {if(signal)',
     'frame trace: events, and the fill of an empty present'),
    # the writes of a link outside a render pass: the blits' destinations and what a compute encoder may write
    (" visionMipWrite(d,dl==0?'T':'t',dl);\n", " visionMipWrite(d,dl==0?'T':'t',dl);\n ftWrite(self.commandBuffer,d,false);\n",
     'frame trace: a texture to texture copy'),
    (" visionMipWrite(d,level==0?'B':'b',level);\n", " visionMipWrite(d,level==0?'B':'b',level);\n ftWrite(self.commandBuffer,d,false);\n",
     'frame trace: a buffer to texture copy'),
    ('{visionShareGpu(_commandBuffer,texture);((NBTexture *)texture).k55w=\'C\';}',
     '{visionShareGpu(_commandBuffer,texture);ftWrite(_commandBuffer,texture,true);((NBTexture *)texture).k55w=\'C\';}',
     'frame trace: a texture a kernel may write'),
    (' if(texture && (usage&MTLResourceUsageWrite))visionShareGpu(_commandBuffer,resource);\n',
     ' if(texture && (usage&MTLResourceUsageWrite))visionShareGpu(_commandBuffer,resource);\n if(texture && (usage&MTLResourceUsageWrite))ftWrite(_commandBuffer,resource,true);\n if(ftSlots())ftTexUse(self,resource,usage);\n',
     'frame trace: a texture used for writing'),
    (' visionProbeCommit(self,_writtenSurfaces);\n', ' visionProbeCommit(self,_writtenSurfaces);\n ftCommit(self);\n', 'frame trace: a commit'),
])

# Refused command buffers say why, in every process (Refusal.inc); asoft-refuse-keep=1 drops the refused call alone.
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('- (void)refuse:(NSString *)what {\n',
     'static bool visionRefusal(NSString *what,NSString *label);static void visionRefusalEnded(NmbCommandBuffer *handle);   // Refusal.inc\n'
     '- (void)refuse:(NSString *)what {\n if(visionRefusal(what,self.label))return;\n',
     'a refusal says why'),
    ('[self.commandBuffer refuse:@"foreign render pipeline"];return;}\n',
     '[self.commandBuffer refuse:@"foreign render pipeline"];self.nullDraw=YES;return;}\n',
     'a kept refusal of a pipeline skips its draws'),
    (' const bool lost=!self.failedLocally && nmb_command_buffer_metal_error_code(_handle)==11;\n',
     ' const bool lost=!self.failedLocally && nmb_command_buffer_metal_error_code(_handle)==11;\n if(!self.failedLocally)visionRefusalEnded(_handle);\n',
     'a command buffer the runtime ended says why'),
    (' ENCODE([self check:nmb_render_set_pipeline(self.handle,[(NBRenderPipeline *)state handle]) what:"setRenderPipelineState"]);\n',
     ' NSString *const who=((NBRenderPipeline *)state).names;\n ENCODE(const bool set=nmb_render_set_pipeline(self.handle,[(NBRenderPipeline *)state handle]);\n'
     '  if(set || !visionPipelineSkipped(lastError(),who,self.commandBuffer.label))[self check:set what:"setRenderPipelineState"]);\n',
     'kit 65: a pipeline not made at its set costs its draws, not the command buffer'),
])

# kit 68: backboardd's SIGSEGV in render_command_encoder (kit 66) after "endEncoding twice". The work of one command buffer keeps its
# order across calling threads (EncodeOrder.inc), an encoder's creation reads the command buffer's runtime handle when it runs (never
# one freed by a refusal), and a second endEncoding does nothing but leave a row, as Metal's without validation.
encode_order = (repo / 'userland/metal/vision/EncodeOrder.inc').read_text()
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ('@interface NBCommandBuffer : NBObject {\n@public\n',
     'class EncodeBatch;\n' + encode_order +
     'static void visionEndedAgain(NSString *label);   // Refusal.inc\n'
     '@interface NBCommandBuffer : NBObject {\n@public\n std::atomic<asoft_eo::Stream<EncodeBatch> *> encodeLast;   // who queued its last work\n',
     'kit 68: a command buffer knows which thread queued its last work'),
    (' __unsafe_unretained id k55tex[8],k55use[6],k55fb;NSUInteger k55fo;unsigned k55un;\n',
     ' __unsafe_unretained id k55tex[8],k55use[6],k55fb;NSUInteger k55fo;unsigned k55un;\n BOOL ended;   // endEncoding was called\n',
     'kit 68: an encoder knows it has ended'),
    ('static thread_local EncodeBatch *tBatch;\n', 'typedef asoft_eo::Stream<EncodeBatch> EncodeStream;\n', 'kit 68: a batch is a thread\'s stream\'s'),
    ('static void encodeFlush() {\n'
     ' if(!tBatch || !tBatch->count)return;\n'
     ' EncodeThread &t=encodeThread();\n'
     ' {std::lock_guard<std::mutex> lock(t.lock);t.batches.push_back(tBatch);t.queued++;tBatch=nullptr;}\n'
     ' t.work.notify_one();\n'
     '}\n',
     'static void encodeHand(EncodeBatch *&batch) {   // the caller holds the batch\'s stream\'s lock\n'
     ' if(!batch || !batch->count)return;\n'
     ' EncodeThread &t=encodeThread();\n'
     ' {std::lock_guard<std::mutex> lock(t.lock);t.batches.push_back(batch);t.queued++;batch=nullptr;}\n'
     ' t.work.notify_one();\n'
     '}\n'
     'static EncodeStream *encodeStream() {return asoft_eo::mine<EncodeBatch,encodeHand>();}\n'
     'static void encodeFlush() {\n'
     ' if(!encodeThreadOn())return;\n'
     ' EncodeStream *s=encodeStream();\n'
     ' std::lock_guard<std::mutex> own(s->lock);encodeHand(s->batch);\n'
     '}\n',
     'kit 68: any thread can hand a batch over'),
    (' if(!tBatch) {\n'
     '  EncodeThread &t=encodeThread();\n'
     '  {std::lock_guard<std::mutex> lock(t.lock);if(!t.spare.empty()){tBatch=t.spare.back();t.spare.pop_back();}}\n'
     '  if(!tBatch)tBatch=new EncodeBatch;\n'
     ' }\n'
     ' tBatch->add(std::forward<F>(work));\n'
     ' if(tBatch->count>=64)encodeFlush();\n',
     ' EncodeStream *s=encodeStream();\n'
     ' std::lock_guard<std::mutex> own(s->lock);\n'
     ' EncodeBatch *&batch=s->batch;\n'
     ' if(!batch) {\n'
     '  EncodeThread &t=encodeThread();\n'
     '  {std::lock_guard<std::mutex> lock(t.lock);if(!t.spare.empty()){batch=t.spare.back();t.spare.pop_back();}}\n'
     '  if(!batch)batch=new EncodeBatch;\n'
     ' }\n'
     ' batch->add(std::forward<F>(work));\n'
     ' if(batch->count>=64)encodeHand(batch);\n',
     'kit 68: a call goes into the thread\'s stream under its lock'),
    ('#define ENCODE(...) encodeLater([=]{__VA_ARGS__;})\n',
     'static void encodeClaim(NBCommandBuffer *cb) {\n'
     ' if(cb && encodeThreadOn() && !onEncodeQueue())asoft_eo::claim<EncodeBatch,encodeHand>(cb->encodeLast,encodeStream());\n'
     '}\n'
     'static void encodeClaim(NBEncoder *encoder) {encodeClaim(encoder.commandBuffer);}\n'
     '#define ENCODE(...) (encodeClaim(self),encodeLater([=]{__VA_ARGS__;}))\n',
     'kit 68: what another thread queued for this command buffer goes first'),
    (' ENCODE(NmbEncoder *handle=make();\n',
     ' ENCODE(NmbEncoder *handle;{std::lock_guard<std::mutex> g(gRuntimeHandleLock);handle=make();}\n',
     'kit 68: an encoder is made while its command buffer\'s runtime handle cannot be freed'),
    (' NmbCommandBuffer *handle=_handle;\n return [self encoder:[NBComputeEncoder new] make:^{return nmb_compute_encoder_new(handle);}',
     ' return [self encoder:[NBComputeEncoder new] make:^{return nmb_compute_encoder_new(self->_handle);}',
     'kit 68: a compute encoder reads the handle when it is made'),
    (' NmbCommandBuffer *handle=_handle;\n return [self encoder:[NBBlitEncoder new] make:^{return nmb_blit_encoder_new(handle);}',
     ' return [self encoder:[NBBlitEncoder new] make:^{return nmb_blit_encoder_new(self->_handle);}',
     'kit 68: a blit encoder reads the handle when it is made'),
    (' NmbCommandBuffer *handle=_handle;\n id<MTLRenderCommandEncoder> made=[self encoder:[NBRenderEncoder new] make:^{return nmb_render_encoder_new(handle,&pass);}',
     ' id<MTLRenderCommandEncoder> made=[self encoder:[NBRenderEncoder new] make:^{return nmb_render_encoder_new(self->_handle,&pass);}',
     'kit 68: a render encoder reads the handle when it is made'),
    ('- (void)endEncoding {\n',
     '- (void)endEncoding {\n if(ended){visionEndedAgain(self.commandBuffer.label);return;}\n ended=YES;\n',
     'kit 68: a second endEncoding does nothing'),
])
