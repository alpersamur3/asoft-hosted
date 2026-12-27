// SPDX-License-Identifier: MIT
//
// ASoftware: what the Camera app believes this device can do. Appended to the Metal plug-in's NativeAdrenoMetalPlugin.mm
// by `oneios-tool build guest metal` (stage), as KeepRoom.inc is.
//
// Why: the plain photograph (userland/camera/OneiOSCamera.c) makes cameracaptured say what this camera does: JPEG, no
// Live Photo, no photonic engine. Apps ask AVFoundation and get that. The Camera app asks a table of its own beside it:
// CAMCaptureCapabilities reads AVGestalt, which is one fixed row for each iPhone inside AVFCapture. So on iPhone Duo 27.3
// (24C69) it asked for a HEIC file and was ended by AVCapturePhotoOutput ("settings.processedFileType must be present in
// self.availablePhotoFileTypes", at the shutter), and prepared the deferred photo engine for 38 s, whose hardware is not
// here (S25, 2026-12-24). The table is in the shared cache, read-only; this plug-in is already in the app's process.
//
// So in the app that has the class, the answers this device cannot keep are NO: HEIC (no HEVC encoder), Live Photo and
// the film a held shutter starts (no video encoder), deferred processing and its preparation, the responsive shutter
// (compressed raw frames), the lens correction by content, and the HEIC-only crop. An app without the class is left alone.
// Depth too: with a face in the picture Photo mode asks for it with every photograph, and Portrait mode always does
// (_shouldRequestDepthDeliveryForBurst:). The request does not look at whether the output has it, and the output ends the
// app when it does not (_po_photoSettingsAreValid, as with HEIC). The depth networks are not in this iOS, so there is no
// portrait suggestion, no aperture and no Portrait mode.
//
// Switch: the boot argument oneios-camera-photonic=1, the same that leaves cameracaptured's lists alone.
//
// What it logs (iOS's log, the Camera app): "ASOFT camera: N of 17 of the app's abilities answered NO".
#include <objc/runtime.h>
#include <os/log.h>
#include <string.h>
#include <sys/sysctl.h>

namespace {

// Every one of them returns BOOL and takes integers or nothing: one answer fits all.
BOOL cameraCannot(id, SEL) { return NO; }

struct CameraAbility { const char *type, *selector; };
const CameraAbility cameraAbilities[] = {
    {"CAMCaptureCapabilities", "isHEVCEncodingSupported"},
    {"CAMCaptureCapabilities", "isBackLivePhotoSupported"},
    {"CAMCaptureCapabilities", "isFrontLivePhotoSupported"},
    {"CAMCaptureCapabilities", "isLivePhotoAutoModeSupported"},
    {"CAMCaptureCapabilities", "isCTMVideoCaptureSupportedForMode:"},
    {"CAMCaptureCapabilities", "isDeferredProcessingSupported"},
    {"CAMCaptureCapabilities", "isDeferredProcessingSupportedForMode:devicePosition:"},
    {"CAMCaptureCapabilities", "isDeferredProcessingPrewarmingSupportedForMode:devicePosition:"},
    {"CAMCaptureCapabilities", "isResponsiveShutterSupportedForMode:personalPhotographerEnabled:"},
    {"CAMCaptureCapabilities", "isContentAwareDistortionCorrectionSupportedForMode:"},
    {"CAMCaptureCapabilities", "processZoomWithoutUpscaleForDevicePosition:"},
    {"CAMCaptureCapabilities", "_rearPhotoModeDepthSuggestionSupported"},
    {"CAMCaptureCapabilities", "_frontPhotoModeDepthSuggestionSupported"},
    {"CAMCaptureCapabilities", "isDepthEffectApertureSupported"},
    {"CAMCaptureCapabilities", "isBackPortraitModeSupported"},
    {"CAMCaptureCapabilities", "isFrontPortraitModeSupported"},
    {"AVCapturePhotoOutput", "isProcessedPhotoZoomWithoutUpscalingSupported"},
};

}  // namespace

__attribute__((constructor)) static void asoftCameraAbilities() {
    if (!objc_getClass("CAMCaptureCapabilities")) return;
    char args[1024] = {};
    size_t size = sizeof(args) - 1;
    if (!sysctlbyname("kern.bootargs", args, &size, nullptr, 0) && strstr(args, "oneios-camera-photonic=1")) return;
    unsigned done = 0;
    for (const CameraAbility &ability : cameraAbilities) {
        const Class type = objc_getClass(ability.type);
        const Method m = type ? class_getInstanceMethod(type, sel_registerName(ability.selector)) : nullptr;
        if (m && method_setImplementation(m, (IMP)cameraCannot)) ++done;
    }
    os_log(OS_LOG_DEFAULT, "ASOFT camera: %{public}u of %{public}zu of the app's abilities answered NO", done,
           sizeof cameraAbilities / sizeof *cameraAbilities);
}
