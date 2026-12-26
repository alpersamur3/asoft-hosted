/*
 * SPDX-License-Identifier: MIT
 *
 * OneiOSCaptureDevice: the FigCaptureDevice of the phone's cameras for iOS 27's capture server.
 *
 * Ported from iOSPlus10 userland/camera/camera_device.c, which is ported from HakiOS userland/src/camera_device.c
 * (MIT License, Copyright (c) 2025-2026 the HakiOS authors). What is ours: the iOS 27 entry point, the cameras the
 * kernel lists, the formats read from the device's own AVCaptureSession.plist, finished NV12 frames in place of
 * the raw sensor and its software ISP, the user client in place of a /dev node.
 *
 * How it is reached. CMCapture 27 probes for a camera driver; for AppleH9CamIn (drivers/camera/OneiOSCameraService.cpp)
 * it dlopen()s /System/Library/MediaCapture/H9ISP.mediacapture (this dylib, shown there by hosted patch 0056) and
 * hands H9ISPCaptureDeviceCreate to BWFigCaptureDeviceVendor, which calls it for every device it makes
 * (-[BWFigCaptureDeviceVendor _createDevice:reason:clientPID:figCaptureDevice:]: x0 the allocator, x1 the options,
 * x2 where the device goes; read in the 24A446 cache). No method of CMCapture is replaced.
 *
 * The objects are CoreMedia derived objects. Their layout, read in H16ISP.mediacapture of the 24A446 cache
 * (kH16ISPCaptureDeviceBaseClass, kH16ISPCaptureDeviceClass, kH16ISPCaptureStreamBaseClass, kH16ISPCaptureStreamClass),
 * is the one HakiOS used on iOS 16.5:
 *   base    version 1, storage size, equal, invalidate, finalize, copyDebugDescription, copyProperty, setProperty, ...
 *   device  version 3: ProcessingSessionCreate, RequestStreams, RelinquishStreams, PerformPearlCalibration
 *   stream  version 2: Start, Stop, AddAttachmentsToSampleBuffer
 * The property names are HakiOS's (iOS 16); which of them iOS 27 asks and which it asks that are not answered is
 * written to the log once per name ("ONEIOS CAMERA: ios: ... no answer for ..."): that list is the next step.
 *
 * A frame: the kernel's newest (NV12, at most 1920x1080, BT.601 full range) is scaled into a buffer of the pool
 * the graph gave each output (VideoOutputConfigurations' BufferPool) and handed to that output's
 * PixelBufferHandler with the host time of its arrival. 420f, 420v, x420, x422 and BGRA buffers are filled
 * (oneios_camera_scale.c); others are said once and skipped. The camera is opened by the graph's Start only. The
 * stream posts StreamStarting, StreamStarted, StreamStopping and StreamStopped as H10ISP's does (from Jesvi-iOS).
 *
 * The stream formats are the plist's named formats and their companions with the keys CMCapture's resolver compares
 * (oneios_camera_formats.c), and each stream answers ModuleInfo with its sensor ID (CameraSetup.plist DefaultSensorIDs).
 * Run in iOS on the phone since 2026-11-22 (userland/camera/README.md has what each boot showed); the Mac test
 * (tests/host-mac.sh) runs it against macOS 27's own CMCapture.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "OneiOSCamera.h"
#include "oneios_camera_formats.h"
#include "oneios_camera_pool.h"
#include "oneios_camera_proto.h"
#include "oneios_camera_reader.h"

/* ---- CoreMedia's derived objects, as CMCapture 27 lays them out (see the top) ---- */
typedef struct OpaqueCMBaseObject *CMBaseObjRef;
typedef const void *CMBaseClassIDRef;

struct base_class {
	uint64_t version;
	uint64_t storage_size;
	Boolean (*equal)(CMBaseObjRef, CMBaseObjRef);
	OSStatus (*invalidate)(CMBaseObjRef);
	void (*finalize)(CMBaseObjRef);
	CFStringRef (*copy_debug_description)(CMBaseObjRef);
	OSStatus (*copy_property)(CMBaseObjRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*set_property)(CMBaseObjRef, CFStringRef, CFTypeRef);
	OSStatus (*notification_barrier)(CMBaseObjRef);
	const void *reserved[3];
};
struct device_class {
	uint64_t version;               /* 3 */
	void *processing_session_create;
	OSStatus (*request_streams)(CMBaseObjRef, CFArrayRef, CFDictionaryRef);
	OSStatus (*relinquish_streams)(CMBaseObjRef, CFArrayRef, CFDictionaryRef);
	void *pearl_calibration;
	void *reserved[3];
};
struct stream_class {
	uint64_t version;               /* 2 */
	OSStatus (*start)(CMBaseObjRef);
	OSStatus (*stop)(CMBaseObjRef);
	OSStatus (*add_attachments)(CMBaseObjRef, CMSampleBufferRef, CFDictionaryRef);
	void *reserved[2];
};
struct vtable {
	const void *reserved;
	const struct base_class *base;
	const void *derived;
};

#define ERR_PARAM               (-12780)
#define ERR_UNSUPPORTED         (-12782)
#define ERR_NOT_AVAILABLE       (-12783)

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, CMBaseClassIDRef, CMBaseObjRef *);
static void *(*derived_storage)(CMBaseObjRef);
static CMBaseClassIDRef (*device_class_id)(void);
static CMBaseClassIDRef (*stream_class_id)(void);
static CFStringRef port_back, port_front;
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */
static CFStringRef md_port;             /* kFigCaptureStreamMetadata_PortType */
static CFStringRef md_sensor_id;        /* kFigCapturePropertyValue_SensorID ("sensorID"): ModuleInfo's key */
static CFStringRef md_module_keys[5];   /* ModuleLensID, ModuleActuatorID, ModuleIntegratorID, ModuleFocusID, ModuleIRFilterID */
static CFStringRef wb_keys[3];          /* kFigCaptureStreamWhiteBalanceGainKey_Red, _Green, _Blue (CMCaptureCore) */

static CFStringRef
symbol_string(const char *name)
{
	CFStringRef *p = dlsym(RTLD_DEFAULT, name);

	return p != NULL ? *p : NULL;
}

static bool
find_functions(void)
{
	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	device_class_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
	stream_class_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
	port_back = symbol_string("kFigCapturePortType_BackFacingCamera");
	/* The iPhone 17 Pro's front camera is a super-wide one: V54's AVCaptureSession.plist builds "Front Camera" and "Front Ultra
	 * Wide Camera" from a PortTypeFrontSuperWide stream (iOS's log, 2026-11-23: "unable to find a stream with port type
	 * PortTypeFrontSuperWide" with our PortTypeFront stream there). */
	port_front = symbol_string("kFigCapturePortType_FrontFacingSuperWideCamera");
	md_attachment = symbol_string("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_port = symbol_string("kFigCaptureStreamMetadata_PortType");
	md_sensor_id = symbol_string("kFigCapturePropertyValue_SensorID");
	md_module_keys[0] = symbol_string("kFigCapturePropertyValue_ModuleLensID");
	md_module_keys[1] = symbol_string("kFigCapturePropertyValue_ModuleActuatorID");
	md_module_keys[2] = symbol_string("kFigCapturePropertyValue_ModuleIntegratorID");
	md_module_keys[3] = symbol_string("kFigCapturePropertyValue_ModuleFocusID");
	md_module_keys[4] = symbol_string("kFigCapturePropertyValue_ModuleIRFilterID");
	wb_keys[0] = symbol_string("kFigCaptureStreamWhiteBalanceGainKey_Red");
	wb_keys[1] = symbol_string("kFigCaptureStreamWhiteBalanceGainKey_Green");
	wb_keys[2] = symbol_string("kFigCaptureStreamWhiteBalanceGainKey_Blue");
	if (port_back == NULL) {
		port_back = CFSTR("PortTypeBack");
	}
	if (port_front == NULL) {
		port_front = CFSTR("PortTypeFrontSuperWide");
	}
	oneios_camera_say("CoreMedia: CMDerivedObjectCreate %s, FigCaptureDeviceGetClassID %s, FigCaptureStreamGetClassID %s, "
	    "metadata key %s", derived_create ? "found" : "MISSING", device_class_id ? "found" : "MISSING",
	    stream_class_id ? "found" : "MISSING", md_attachment ? "found" : "missing");
	return derived_create && derived_storage && device_class_id && stream_class_id;
}

/* ---- small helpers ---- */
static CFNumberRef
number_i(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

static CFNumberRef
number_f(double v)
{
	return CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

static CFMutableDictionaryRef
new_dict(void)
{
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

/* Puts `value` under `key` and releases it. */
static void
put(CFMutableDictionaryRef d, const char *key, CFTypeRef value)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);

	if (value != NULL) {
		CFDictionarySetValue(d, k, value);
		CFRelease(value);
	}
	CFRelease(k);
}

static bool
key_is(CFStringRef key, const char *name)
{
	char buffer[160];

	return key != NULL && CFGetTypeID(key) == CFStringGetTypeID() &&
	    CFStringGetCString(key, buffer, sizeof(buffer), kCFStringEncodingUTF8) && strcmp(buffer, name) == 0;
}

static double
number_of(CFTypeRef v, double otherwise)
{
	double n = otherwise;

	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberDoubleType, &n);
	} else if (v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID()) {
		n = CFBooleanGetValue(v);
	}
	return n;
}

static CFMutableSetRef said_names;
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;

/* Says `what key = value` the first time this pair of what and key comes. */
static void
say_once(const char *what, CFStringRef key, CFTypeRef value)
{
	CFStringRef tag = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %@"), what, key);
	char name[160] = "?", text[240] = "";
	bool first;

	pthread_mutex_lock(&said_lock);
	if (said_names == NULL) {
		said_names = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	first = !CFSetContainsValue(said_names, tag);
	CFSetAddValue(said_names, tag);
	pthread_mutex_unlock(&said_lock);
	CFRelease(tag);
	if (!first) {
		return;
	}
	if (key != NULL) {
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	}
	if (value != NULL) {
		CFStringRef d = CFCopyDescription(value);

		if (d != NULL) {
			CFIndex used = 0;

			CFStringGetBytes(d, CFRangeMake(0, CFStringGetLength(d)), kCFStringEncodingUTF8, '?', false,
			    (UInt8 *)text, (CFIndex)(sizeof(text) - 1), &used);
			text[used] = '\0';
			CFRelease(d);
		}
		for (char *c = text; *c; c++) {
			*c = *c == '\n' ? ' ' : *c;
		}
	}
	oneios_camera_say("%s %s%s%s", what, name, value ? " = " : "", text);
}

/* ---- the properties each object lists (SupportedPropertiesDictionary: { name: { PropertyType, ReadWriteStatus } }) ---- */
struct prop {
	const char *name, *type, *access;
};

static const struct prop stream_props[] = {
	/* ModuleInfo must be listed: BWFigCaptureStream asks it with requireSupported, and answers -12787 itself for a name
	 * that is not here (phone 2026-11-23: "failed to copy ModuleInfo (err=-12787)") */
	{ "PortType", "String", "ReadOnly" }, { "ModuleInfo", "Collection", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" },
	{ "ModelID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" }, { "LocalizedName", "String", "ReadOnly" },
	{ "Manufacturer", "String", "ReadOnly" },
	/* asked with requireSupported too, when CMCapture makes the source (its DefaultWhiteBalanceGains): phone 2026-11-23, "failed to
	 * copy WhiteBalanceGain (err=-12787)" for both streams */
	{ "WhiteBalanceGain", "Collection", "ReadOnly" },
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" }, { "TorchLevel", "Number", "ReadWrite" },
	{ "TorchActive", "Boolean", "ReadOnly" }, { "TorchOverheated", "Boolean", "ReadOnly" },
	{ "TorchBeamWidth", "Number", "ReadWrite" },
	{ "LowCurrentTorchEnabled", "Boolean", "ReadWrite" }, { "HighCurrentTorchEnabled", "Boolean", "ReadWrite" },
	{ "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "Number", "ReadWrite" },
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "UnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" },
	{ "FaceDetectionConfiguration", "Collection", "ReadWrite" }, { "LTMThumbnailMetadataEnabled", "Boolean", "ReadWrite" },
	{ "DeliverLTMThumbnailMetadataOnStreamingOutputs", "Boolean", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "LockAFNow", "Boolean", "WriteOnly" }, { "AFWindowParams", "Collection", "ReadWrite" },
	{ "AutoFocusMode", "Number", "ReadWrite" },
	/* BWMultiStreamCameraSourceNode + BWFigVideoCaptureDevice (iOS 27.2.1 24B156) query
	 * SensorRawOutputBufferPoolRequirements and
	 * ActiveNondisruptiveSwitchingFormatsSensorRawOutputBufferPoolRequirements during
	 * _updateOutputRequirements -> _supportedPixelFormatsForOutputID ("StillImageRaw"/"Raw") and
	 * sensorRawPixelFormat, and configure the shared raw pool via SensorRawOutputBufferPool(s) and
	 * SensorRawOutputRetainedBufferCount(s). */
	{ "SensorRawOutputBufferPoolRequirements", "Collection", "ReadOnly" },
	{ "ActiveNondisruptiveSwitchingFormatsSensorRawOutputBufferPoolRequirements", "Collection", "ReadOnly" },
	{ "SensorRawOutputBufferPool", "Collection", "ReadWrite" },
	{ "SensorRawOutputBufferPools", "Collection", "ReadWrite" },
	{ "SensorRawOutputRetainedBufferCount", "Number", "ReadWrite" },
	{ "SensorRawOutputRetainedBufferCounts", "Collection", "ReadWrite" },
	{ "MaximumFrameRateForSensorRawOutputBufferPoolRequirements", "Number", "ReadWrite" },
	/* The still-image graph sets it with requireSupported once the source is up; BWFigCaptureStream answers -12787
	 * itself for a name not listed here, and BWGraph's build then fails (BWGraph.m:1395, FigCaptureSession -16401,
	 * AVFoundation -11800, the viewfinder closed with RuntimeError). Boot 15 (2026-12-06, the first boot past the
	 * Boot 14 SIGABRT): "failed to set SceneClassifierVersion (err=-12787) to 1282" before each of its 71 graph
	 * failures, never in a boot without them. Kept and read back as given; there is no scene classifier here. */
	{ "SceneClassifierVersion", "Number", "ReadWrite" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "SupportedISPProcessionSessionTypes", "Collection", "ReadOnly" },
	/* BWMultiStreamCameraSourceNode's intrinsic-matrix delivery asks the characterization through the source
	 * attributes CMCapture derives from the device (kFigCaptureSourceAttributeKey_FocalLengthCharacterization, read
	 * in CMCapture's csu_createSourceInfoDictionaries...); answering it keeps FigMotionGetCameraCharacterizationData
	 * (FigMotionProcessingUtilities.c:1756) out of its -12783 bail (see device_copy_property). */
	{ "FocalLengthCharacterization", "Collection", "ReadOnly" },
};

static CFDictionaryRef
supported(const struct prop *p, size_t n)
{
	CFMutableDictionaryRef all = new_dict();

	for (size_t i = 0; i < n; i++) {
		CFMutableDictionaryRef one = new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL, p[i].type, kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, p[i].access, kCFStringEncodingUTF8));
		put(all, p[i].name, one);
	}
	return all;
}

/* ---- the cameras ---- */
#define PF_420F 0x34323066u     /* '420f' */
#define PF_420V 0x34323076u     /* '420v' */
#define PF_X420 0x78343230u     /* 'x420': 10-bit 4:2:0 video range (V54's -10Bit device formats) */
#define PF_X422 0x78343232u     /* 'x422': 10-bit 4:2:2 video range (V54's -422-10Bit device formats) */
#define PF_XF20 0x78663230u     /* 'xf20': 10-bit 4:2:0 full range */
#define PF_XF22 0x78663232u     /* 'xf22': 10-bit 4:2:2 full range */
#define PF_BGRA 0x42475241u     /* 'BGRA' */
#define PF_L008 0x4c303038u     /* 'L008': 8-bit single-channel semantic mask */
#define PF_BGG4 0x62676734u     /* 'bgg4': kCVPixelFormatType_14Bayer_BGGR (StillImageRaw / Raw) */
#define PF_RGG4 0x72676734u     /* 'rgg4': kCVPixelFormatType_14Bayer_RGGB */
#define PF_GBR4 0x67627234u     /* 'gbr4': kCVPixelFormatType_14Bayer_GBRG */
#define PF_GRB4 0x67726234u     /* 'grb4': kCVPixelFormatType_14Bayer_GRBG */
#define PF_BGP2 0x62677032u     /* 'bgp2': packed Bayer raw */
#define PF_BP16 0x62703136u     /* 'bp16': 16-bit packed Bayer raw (H16ISP::getCVPixelFormat) */
#define PF_BVC8 0x62766338u     /* 'bvc8': regrouped (versatile) Bayer raw, H16ISP::getCVPixelFormat's sensor raw */
#define PF_BXC8 0x62786338u     /* 'bxc8': its sibling layout (FigCapturePixelFormatEquivalentRegroupedLayoutPixelFormat) */
/* The sensor-raw format a stream reports (SensorRawPixelFormat, SensorRawOutputBufferPoolRequirements, the raw outputs'
 * configurations). Boot 15f/15g (2026-12-06): with bgg4 every Photo-mode graph failed -16401, the source's raw output
 * (bgg4) meeting the still pipeline's raw consumer behind the Still Image Coordinator, which takes only [bxc8, bvc8]
 * with WidthAlignment 16. A real iPhone18,2 ISP hands out bvc8 (H16ISP::getCVPixelFormat; CoreVideo registers it), so
 * the stream reports bvc8 too. The raw outputs stay passive: the software ISP never writes them. */
#define PF_SENSOR_RAW PF_BVC8
#define MAX_STREAMS 2
#define OUTPUTS 4
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage", "IntermediateTap" };

struct camera {
	uint32_t role;                  /* ONEIOS_CAMERA_WIDE, ONEIOS_CAMERA_FRONT */
	const char *name;               /* the device's uniqueName in AVCaptureSession.plist */
	const char *unique_id;
	bool front;
	double focal_length, f_number, pixel_size;
	int sensor_id;                  /* when CameraSetup.plist's DefaultSensorIDs has none for the port */
	const char *devices[4];         /* the plist's devices on this stream's port, whose named formats it must have */
};

/*
 * The back wide camera and the front camera, named as V54's plist names the devices whose stream formats they take.
 * The sensor IDs are V54's own (CameraSetup.plist DefaultSensorIDs: PortTypeBack 0x0903, PortTypeFrontSuperWide 0x0914):
 * CMCapture keys every camera table by port type and "0x%04x" of the stream's ModuleInfo sensorID.
 *
 * Each device of the plist on a stream's port resolves its own named formats against that one stream's formats (phone
 * 2026-11-23: "Resolving formats for Front Ultra Wide Camera, using 8 stream formats", then the same 8 for "Front Camera",
 * which is the plist's "Front Virtual Camera", and for "Front Ultra Wide Metadata Camera"). So the front stream has the
 * formats of all three; the Camera app's front camera is "Front Camera", which had none ("does not support
 * AVCaptureSessionPresetHigh", no input, no picture).
 *
 * No telephoto and no ultra-wide stream (yet: README "Not done" 5): CMCapture disables each device of the plist whose port
 * has no stream ("Failed to open streams for device Back Telephoto Camera, this device will be disabled"; the same for the
 * ultra-wide and the dual and triple cameras made of them), and goes on with the others: that is V54's device list without
 * them, no plist of ours needed. A telephoto stream fed by the wide camera would publish a 4x lens that is not there; the
 * phone's own 5x needs a second camera open at once in drivers/camera (one client, one camera now), and the dual and triple
 * cameras need synchronized stream groups (SupportedSynchronizedStreamsGroups is empty here).
 */
static const struct camera known[MAX_STREAMS] = {
	{ ONEIOS_CAMERA_WIDE, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 6.3, 1.7, 1.0, 0x0903,
	  { "Back Camera" } },
	{ ONEIOS_CAMERA_FRONT, "Front Ultra Wide Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", true, 3.3, 2.2, 1.0, 0x0914,
	  { "Front Ultra Wide Camera", "Front Virtual Camera", "Front Ultra Wide Metadata Camera" } },
};

#ifndef ONEIOS_CAMERA_SESSION_PLIST
#define ONEIOS_CAMERA_SESSION_PLIST "/System/Library/PrivateFrameworks/CMCapture.framework/V54/AVCaptureSession.plist"
#endif
#ifndef ONEIOS_CAMERA_SETUP_PLIST
#define ONEIOS_CAMERA_SETUP_PLIST "/System/Library/PrivateFrameworks/CMCapture.framework/V54/CameraSetup.plist"
#endif

static CFPropertyListRef session_plist, setup_plist;

static CFPropertyListRef
read_plist(const char *path)
{
	CFStringRef s = CFStringCreateWithCString(NULL, path, kCFStringEncodingUTF8);
	CFURLRef url = CFURLCreateWithFileSystemPath(NULL, s, kCFURLPOSIXPathStyle, false);
	CFReadStreamRef in = url ? CFReadStreamCreateWithFile(NULL, url) : NULL;
	CFPropertyListRef p = NULL;

	if (in != NULL && CFReadStreamOpen(in)) {
		p = CFPropertyListCreateWithStream(NULL, in, 0, kCFPropertyListImmutable, NULL, NULL);
		CFReadStreamClose(in);
	}
	if (in) {
		CFRelease(in);
	}
	if (url) {
		CFRelease(url);
	}
	CFRelease(s);
	return p;
}

/* The sensor ID of a port: CameraSetup.plist's DefaultSensorIDs ("0x0903"), else the camera's own. */
static int
sensor_id_for(CFStringRef port, const struct camera *c)
{
	CFDictionaryRef ids = setup_plist != NULL && CFGetTypeID(setup_plist) == CFDictionaryGetTypeID() ?
	    CFDictionaryGetValue(setup_plist, CFSTR("DefaultSensorIDs")) : NULL;
	CFStringRef text = ids != NULL && CFGetTypeID(ids) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(ids, port) : NULL;
	char buffer[24];

	if (text != NULL && CFGetTypeID(text) == CFStringGetTypeID() && CFStringGetCString(text, buffer, sizeof(buffer), kCFStringEncodingUTF8)) {
		long id = strtol(buffer, NULL, 16);

		if (id > 0 && id < 0x10000) {
			return (int)id;
		}
	}
	return c->sensor_id;
}

static void
copy_entry(const void *key, const void *value, void *context)
{
	CFDictionarySetValue(context, key, value);
}

/* A device's (or a device info base's) MultiStream FigCaptureStreamFormats, or NULL. */
static CFDictionaryRef
stream_formats_in(CFTypeRef d)
{
	CFDictionaryRef ms = d != NULL && CFGetTypeID(d) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(d, CFSTR("MultiStream")) : NULL;
	CFDictionaryRef f = ms != NULL && CFGetTypeID(ms) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(ms, CFSTR("FigCaptureStreamFormats")) : NULL;

	return f != NULL && CFGetTypeID(f) == CFDictionaryGetTypeID() ? f : NULL;
}

static CFMutableDictionaryRef base_plists;     /* the device info bases read so far: file name -> plist (kCFNull: none) */
static pthread_mutex_t base_lock = PTHREAD_MUTEX_INITIALIZER;

/* A device's deviceInfoBase file of the session plist's folder ("FrontUltraWideCamera-DeviceInfoBase.plist"), read once. */
static CFTypeRef
device_info_base(CFStringRef file)
{
	const char *session = ONEIOS_CAMERA_SESSION_PLIST;
	char name[128], path[600];
	const char *slash = session != NULL ? strrchr(session, '/') : NULL;
	CFTypeRef p;

	if (slash == NULL || file == NULL || CFGetTypeID(file) != CFStringGetTypeID() ||
	    !CFStringGetCString(file, name, sizeof(name), kCFStringEncodingUTF8) || strchr(name, '/') != NULL ||
	    (size_t)(slash - session) + 2 + strlen(name) > sizeof(path)) {
		return NULL;
	}
	pthread_mutex_lock(&base_lock);
	if (base_plists == NULL) {
		base_plists = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	p = CFDictionaryGetValue(base_plists, file);
	if (p == NULL) {
		snprintf(path, sizeof(path), "%.*s/%s", (int)(slash - session), session, name);
		p = read_plist(path);
		oneios_camera_say("%s: %s", path, p != NULL ? "read" : "not read");
		CFDictionarySetValue(base_plists, file, p != NULL ? p : kCFNull);
		if (p != NULL) {
			CFRelease(p);
		}
		p = CFDictionaryGetValue(base_plists, file);
	}
	pthread_mutex_unlock(&base_lock);
	return p != kCFNull ? p : NULL;
}

/*
 * The FigCaptureStreamFormats of the plist's device with this uniqueName, with those of its deviceInfoBase: V54's front
 * devices keep theirs there (FrontUltraWideCamera-DeviceInfoBase.plist has 22 named formats, the session plist's entry 8 more;
 * CMCapture asks both, phone 2026-11-23). The device's own entry wins a name both have. A new dictionary, or NULL.
 */
static CFDictionaryRef
device_stream_formats(const char *unique_name)
{
	CFArrayRef devices = session_plist != NULL && CFGetTypeID(session_plist) == CFDictionaryGetTypeID() ?
	    CFDictionaryGetValue(session_plist, CFSTR("AVCaptureDevices")) : NULL;

	for (CFIndex i = 0; devices != NULL && CFGetTypeID(devices) == CFArrayGetTypeID() && i < CFArrayGetCount(devices); i++) {
		CFDictionaryRef d = CFArrayGetValueAtIndex(devices, i), own, base;
		CFStringRef name = CFGetTypeID(d) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(d, CFSTR("uniqueName")) : NULL;
		CFMutableDictionaryRef all;
		char text[80] = "";

		if (name == NULL || CFGetTypeID(name) != CFStringGetTypeID() || !CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8) ||
		    strcmp(text, unique_name) != 0) {
			continue;
		}
		own = stream_formats_in(d);
		base = stream_formats_in(device_info_base(CFDictionaryGetValue(d, CFSTR("deviceInfoBase"))));
		if ((own == NULL || CFDictionaryGetCount(own) == 0) && (base == NULL || CFDictionaryGetCount(base) == 0)) {
			return NULL;
		}
		all = base != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, base) :
		    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		if (own != NULL) {
			CFDictionaryApplyFunction(own, copy_entry, all);
		}
		return all;
	}
	return NULL;
}

/* Without the camera's devices in the plist (another model): the first back or front device's formats. */
static CFDictionaryRef
first_stream_formats(const struct camera *c, char *name, size_t room)
{
	CFArrayRef devices = session_plist != NULL && CFGetTypeID(session_plist) == CFDictionaryGetTypeID() ?
	    CFDictionaryGetValue(session_plist, CFSTR("AVCaptureDevices")) : NULL;

	for (CFIndex i = 0; devices != NULL && CFGetTypeID(devices) == CFArrayGetTypeID() && i < CFArrayGetCount(devices); i++) {
		CFDictionaryRef d = CFArrayGetValueAtIndex(devices, i);
		CFStringRef n = CFGetTypeID(d) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(d, CFSTR("uniqueName")) : NULL;
		CFDictionaryRef f;

		if (n != NULL && CFGetTypeID(n) == CFStringGetTypeID() && CFStringGetCString(n, name, (CFIndex)room, kCFStringEncodingUTF8) &&
		    strncmp(name, c->front ? "Front" : "Back", c->front ? 5 : 4) == 0 && (f = device_stream_formats(name)) != NULL) {
			return f;
		}
	}
	return NULL;
}

static CFDictionaryRef
output_info_for_formats(int width, int height, const uint32_t *formats, size_t n_formats)
{
	CFMutableDictionaryRef o = new_dict();
	CFNumberRef pf[16];
	size_t count = n_formats < 16 ? n_formats : 16;

	for (size_t i = 0; i < count; i++) {
		pf[i] = number_i((int64_t)formats[i]);
	}
	put(o, "SupportedPixelFormats", CFArrayCreate(NULL, (const void **)pf, (CFIndex)count, &kCFTypeArrayCallBacks));
	for (size_t i = 0; i < count; i++) {
		CFRelease(pf[i]);
	}
	put(o, "NativeWidth", number_i(width));
	put(o, "NativeHeight", number_i(height));
	put(o, "MaxDownscaleFactor", number_f(32));
	put(o, "MaxScaleFactor", number_f(1));
	put(o, "MinScaleFactor", number_f(1.0 / 32));
	put(o, "OutputWidthAlignmentRequirement", number_i(16));
	return o;
}

static CFDictionaryRef
output_info(int width, int height)
{
	static const uint32_t video_pf[] = {
		PF_420F, PF_420V, PF_X420, PF_X422, PF_XF20, PF_XF22, PF_BGRA
	};

	return output_info_for_formats(width, height, video_pf, sizeof(video_pf) / sizeof(video_pf[0]));
}

/* Bayer raw output capabilities for StillImageRaw / Raw / StillImageQuadra (deliberately excludes 'btp2' ProRes RAW). */
static CFDictionaryRef
raw_output_info(int width, int height)
{
	static const uint32_t raw_pf[] = {
		PF_BVC8, PF_BXC8, PF_BGG4, PF_RGG4, PF_GBR4, PF_GRB4, PF_BGP2, PF_BP16, PF_420F, PF_420V
	};

	return output_info_for_formats(width, height, raw_pf, sizeof(raw_pf) / sizeof(raw_pf[0]));
}

static CFDictionaryRef
huemap_output_info(int width, int height)
{
	static const uint32_t huemap_pf[] = {
		PF_L008, PF_420F, PF_420V, PF_BGRA
	};

	return output_info_for_formats(width, height, huemap_pf, sizeof(huemap_pf) / sizeof(huemap_pf[0]));
}

static CFDictionaryRef
metadata_feature_cap(int max_w, int max_h, uint32_t pf, bool post_ltm)
{
	CFMutableDictionaryRef cap = new_dict(), dims = new_dict();
	CFNumberRef pfn = number_i((int)pf);

	put(dims, "width", number_i(max_w));
	put(dims, "height", number_i(max_h));
	put(cap, "MaxOutputDimensions", dims);
	put(cap, "SupportedPixelFormats", CFArrayCreate(NULL, (const void **)&pfn, 1, &kCFTypeArrayCallBacks));
	CFRelease(pfn);
	if (post_ltm) {
		put(cap, "PostLTMThumbnailSupported", CFRetain(kCFBooleanTrue));
	}
	return cap;
}

/*
 * SupportedOutputs["Metadata"] capabilities checked by BWMultiStreamCameraSourceNode (iOS 27.2.1 24B156):
 * - BWMultiStreamCameraSourceNode.m:5351 asserts metadataOutputCapabilities[semanticMaskType]
 * - BWMultiStreamCameraSourceNode.m:8677 reads LTMThumbnail.{PostLTMThumbnailSupported,MaxOutputDimensions}
 *   before setting and reading back VideoOutputConfigurations["Metadata"]["LTMThumbnailConfiguration"].
 */
static CFDictionaryRef
metadata_output_info(void)
{
	static const char *const mask_keys[] = {
		"HumanFullBodiesMask", "HumanHairMask", "HumanSkinsMask", "SkyMask",
		"FocusSegmentationMask", "LightSourceMask", "WeightSegmentMap",
	};
	CFMutableDictionaryRef m = new_dict();

	put(m, "LTMThumbnail", metadata_feature_cap(512, 512, PF_420F, true));
	put(m, "PreLTMThumbnail", metadata_feature_cap(512, 512, PF_420F, false));
	put(m, "PostColorProcessingThumbnail", metadata_feature_cap(512, 512, PF_420F, false));
	for (size_t i = 0; i < sizeof(mask_keys) / sizeof(mask_keys[0]); i++) {
		put(m, mask_keys[i], metadata_feature_cap(512, 384, PF_L008, false));
	}
	put(m, "DetectedObjectsInfo", new_dict());
	return m;
}

static int
int_at(CFDictionaryRef d, const char *key)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	double v = number_of(d != NULL ? CFDictionaryGetValue(d, k) : NULL, 0);

	CFRelease(k);
	return (int)v;
}

/* Which of the keys the resolver reads the entry has (ocf_params.has). */
static void
mark_key(const void *key, const void *value, void *context)
{
	char name[64];

	(void)value;
	if (CFGetTypeID(key) == CFStringGetTypeID() && CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8)) {
		*(unsigned *)context |= ocf_key_bit(name);
	}
}

/* A named stream format of the plist as CMCapture's resolver reads it (oneios_camera_formats.h). */
static void
params_of(CFDictionaryRef e, struct ocf_params *p)
{
	*p = (struct ocf_params){
		.sensor_w = int_at(e, "SensorWidth"), .sensor_h = int_at(e, "SensorHeight"), .fes = int_at(e, "FES") != 0,
		.fes_w = int_at(e, "FESWidth"), .fes_h = int_at(e, "FESHeight"), .binned = int_at(e, "Binned") != 0,
		.hdr = int_at(e, "HDR") != 0, .max_fps = int_at(e, "MaxFrameRate"), .sifr = int_at(e, "SIFREnabled") != 0,
		.sifr_bf = int_at(e, "SIFRBinningFactor"), .qbf = int_at(e, "QuadraBinningFactor"),
		.mid_sync = int_at(e, "OptimizedForMidFrameSynchronization") != 0,
		.signing = int_at(e, "SecureSigningFaceIDSupported") != 0, .unsupported = int_at(e, "Unsupported") != 0,
	};
	if (e != NULL) {
		CFDictionaryApplyFunction(e, mark_key, &p->has);
	}
}

/* The plist entry's own scalar keys (numbers, booleans, strings): a companion's and a stream format's start. */
static void
copy_scalar(const void *key, const void *value, void *context)
{
	CFTypeID t = CFGetTypeID(value);

	if (t == CFNumberGetTypeID() || t == CFBooleanGetTypeID() || t == CFStringGetTypeID()) {
		CFDictionarySetValue(context, key, value);
	}
}

/*
 * One stream format for a named format of the plist: the entry's scalar keys, then the keys CMCapture's resolver
 * compares (ocf_format_for: without FrontEndScalerOutputWidth/Height and SIFRBinningFactor no V54 format resolved,
 * phone 2026-11-23), and the keys a stream's own format carries.
 */
static CFDictionaryRef
format(CFStringRef name, CFDictionaryRef entry, struct ocf_format *k)
{
	CFMutableDictionaryRef f = new_dict(), outputs = new_dict();
	struct ocf_params p = { 0 };
	CMVideoFormatDescriptionRef fd = NULL;
	int w, h, native_w, native_h, crop_w, crop_h;

	if (entry != NULL) {
		params_of(entry, &p);
		CFDictionaryApplyFunction(entry, copy_scalar, f);
	}
	ocf_format_for(&p, k);
	w = k->sensor_w;
	h = k->sensor_h;
	native_w = k->fes_out_w > 0 ? k->fes_out_w : w;
	native_h = k->fes_out_h > 0 ? k->fes_out_h : h;
	crop_w = int_at(entry, "SensorCropWidth") > 0 ? int_at(entry, "SensorCropWidth") : w;
	crop_h = int_at(entry, "SensorCropHeight") > 0 ? int_at(entry, "SensorCropHeight") : h;
	if (name != NULL) {
		CFDictionarySetValue(f, CFSTR("FormatName"), name);
	}
	if (CMVideoFormatDescriptionCreate(NULL, PF_420F, w, h, NULL, &fd) == 0 && fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	/* what the resolver compares (kFigCaptureStreamVideoFormatKey_*, kFigSupportedFormat_*: their CMCaptureCore names) */
	put(f, "SensorWidth", number_i(w));
	put(f, "SensorHeight", number_i(h));
	if (k->fes_out_w > 0) {
		put(f, "FrontEndScalerOutputWidth", number_i(k->fes_out_w));
		put(f, "FrontEndScalerOutputHeight", number_i(k->fes_out_h));
	}
	put(f, "VideoIsBinned", CFRetain(k->binned ? kCFBooleanTrue : kCFBooleanFalse));
	if (k->hdr_mode > 0) {
		put(f, "SensorHDRMode", number_i(k->hdr_mode));
	}
	put(f, "VideoMaxFrameRate", number_i(k->max_fps));
	put(f, "SIFREnabled", CFRetain(k->sifr ? kCFBooleanTrue : kCFBooleanFalse));
	if (k->sifr_bf > 0) {
		put(f, "SIFRBinningFactor", number_i(k->sifr_bf));
	}
	if (k->qbf > 0) {
		put(f, "QuadraBinningFactor", number_i(k->qbf));
	}
	put(f, "OptimizedForMidFrameSynchronization", CFRetain(k->mid_sync ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "SensorSigningEnabled", CFRetain(k->signing ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	/* the rest of a stream format */
	put(f, "VideoMinFrameRate", number_f(2));
	put(f, "VideoBinningFactorHorizontal", number_i(k->binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(k->binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(78));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "SensorRawPixelFormat", number_i((int64_t)PF_SENSOR_RAW));
	put(f, "VideoMaxWidth", number_i(native_w));
	put(f, "VideoMaxHeight", number_i(native_h));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));
	put(f, "SensorCropWidth", number_i(crop_w));
	put(f, "SensorCropHeight", number_i(crop_h));
	put(f, "PreGDCSensorCropWidth", number_i(crop_w));
	put(f, "PreGDCSensorCropHeight", number_i(crop_h));
	put(f, "PostGDCCropWidth", number_i(native_w));
	put(f, "PostGDCCropHeight", number_i(native_h));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(native_w));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(native_h));
	put(outputs, "PrimaryScaler", output_info(native_w, native_h));
	put(outputs, "SecondaryScaler", output_info(native_w, native_h));
	put(outputs, "StillImage", output_info(w, h));
	/* IntermediateTap must be listed: BWMultiStreamCameraSourceNode._preferIntermediateTapOverSecondaryScalerForPreviewOutputBasedOnBandwidth
	 * queries _supportedPixelFormatsForOutputID("IntermediateTap") -> _FigCapturePixelFormatWithLeastAverageBandwidth;
	 * an absent entry returns 0 and throws NSInternalInconsistencyException "Unknown pixel format ()" (Batch 12 crash). */
	put(outputs, "IntermediateTap", output_info(native_w, native_h));
	put(outputs, "StillImageIntermediateTap", output_info(w, h));
	/* StillImageRaw must be listed: in iOS 27.2.1 (24B156), Camera.app Photo mode enables
	 * sensorRawStillImageOutputEnabled on both Back and Front streams, _updateOutputIDMappingsForOnDemandStills
	 * assigns kFigCaptureStreamVideoOutputID_StillImageRaw ("StillImageRaw"), and _updateOutputRequirements
	 * checks [[format["SupportedOutputs"] allKeys] containsObject:@"StillImageRaw"]. Without it the node
	 * returns -12780 directly to configure: (BWMultiStreamCameraSourceNode.m:1781), tearing down the graph
	 * and looping forever before stream_start() is ever called (boot12 black viewfinder, 160% CPU spin).
	 * Raw/HueMap/StillImageQuadra/FrontEndPyramidScale0/1/SecureSurfaces cover the remaining stream outputs
	 * checked in _updateOutputRequirements and _updateOutputIDMappingsForStreamingOutputs. */
	put(outputs, "StillImageRaw", raw_output_info(w, h));
	put(outputs, "Raw", raw_output_info(w, h));
	put(outputs, "StillImageQuadra", raw_output_info(w, h));
	put(outputs, "HueMap", huemap_output_info(native_w, native_h));
	put(outputs, "FrontEndPyramidScale0", output_info(native_w, native_h));
	put(outputs, "FrontEndPyramidScale1", output_info(native_w, native_h));
	put(outputs, "SecureSurfaces", output_info(native_w, native_h));
	/* Depth must be listed too: the FrontVirtualWide multi-stream node wires a Depth output through
	 * VideoOutputHandlers -> VideoOutputConfigurations. */
	put(outputs, "Depth", output_info(native_w, native_h));
	put(outputs, "Metadata", metadata_output_info());
	put(f, "SupportedOutputs", outputs);
	return f;
}

static CFComparisonResult
compare_names(const void *a, const void *b, void *context)
{
	(void)context;
	return CFStringCompare(a, b, 0);
}

/* What formats_for builds: the stream formats with their compared keys, and every name of the plist with its params. */
struct format_list {
	CFMutableArrayRef out;
	struct ocf_format *keys;
	int n, room;
	struct ocf_params *asked;
	CFMutableArrayRef asked_names;
	int n_asked, room_asked, companions;
};

static void
list_ask(struct format_list *l, CFStringRef name, CFDictionaryRef entry)
{
	struct ocf_format k;
	CFDictionaryRef f = format(name, entry, &k);
	bool known = false;

	if (l->n_asked == l->room_asked) {
		l->room_asked = l->room_asked ? 2 * l->room_asked : 64;
		l->asked = realloc(l->asked, (size_t)l->room_asked * sizeof(*l->asked));
	}
	params_of(entry, &l->asked[l->n_asked++]);
	CFArrayAppendValue(l->asked_names, name);
	/* one stream format for each distinct set of compared keys: the resolver takes the first match anyway */
	for (int i = 0; i < l->n && !known; i++) {
		known = ocf_same(&l->keys[i], &k);
	}
	if (!known && !l->asked[l->n_asked - 1].unsupported) {
		if (l->n == l->room) {
			l->room = l->room ? 2 * l->room : 64;
			l->keys = realloc(l->keys, (size_t)l->room * sizeof(*l->keys));
		}
		l->keys[l->n++] = k;
		CFArrayAppendValue(l->out, f);
	}
	CFRelease(f);
}

struct companion_context {
	struct format_list *list;
	CFStringRef parent_name;
	CFDictionaryRef parent;
};

/* CMCapture's steps of a companion (ocf_companion_rule) on the parent's mutable copy, with the companion's entry. */
static void
apply_steps(const struct ocf_companion *rule, CFMutableDictionaryRef merged, CFDictionaryRef value)
{
	for (unsigned i = 0; i < sizeof(rule->steps) / sizeof(rule->steps[0]) && rule->steps[i].key != NULL; i++) {
		CFStringRef k = CFStringCreateWithCString(NULL, rule->steps[i].key, kCFStringEncodingUTF8);
		CFTypeRef v = value != NULL ? CFDictionaryGetValue(value, k) : NULL;
		CFNumberRef two;

		switch (rule->steps[i].op) {
		case OCF_TAKE_IF_THERE:
			if (v != NULL) {
				CFDictionarySetValue(merged, k, v);
			}
			break;
		case OCF_TAKE:
			if (v != NULL) {
				CFDictionarySetValue(merged, k, v);
			} else {
				CFDictionaryRemoveValue(merged, k);
			}
			break;
		case OCF_SET_TRUE:
		case OCF_SET_FALSE:
			CFDictionarySetValue(merged, k, rule->steps[i].op == OCF_SET_TRUE ? kCFBooleanTrue : kCFBooleanFalse);
			break;
		case OCF_REMOVE:
			CFDictionaryRemoveValue(merged, k);
			break;
		case OCF_SET_TWO:
			two = number_i(2);
			CFDictionarySetValue(merged, k, two);
			CFRelease(two);
			break;
		}
		CFRelease(k);
	}
}

/*
 * A companion's named format, made as CMCapture 24A446 makes it (ocf_companion_rule: phone 2026-11-23, "failed to resolve
 * format 'Photo[FESCompanionFormat]'" and the two MidFrameSynchronization ones, when the plug-in only laid the companion's
 * keys over its parent's: an FES companion names no FES and a mid-frame one no OptimizedForMidFrameSynchronization, CMCapture
 * sets both). A companion CMCapture does not resolve (UltraHighResCompanionFormat) keeps the old way: its keys over the
 * parent's, named without the "s".
 */
static void
companion(CFStringRef key, CFDictionaryRef value, struct companion_context *c)
{
	CFMutableDictionaryRef merged;
	CFStringRef name;
	const struct ocf_companion *rule;
	char text[96] = "";

	CFStringGetCString(key, text, sizeof(text), kCFStringEncodingUTF8);
	rule = ocf_companion_rule(text);
	if (rule != NULL && rule->skip_unsupported && value != NULL && number_of(CFDictionaryGetValue(value, CFSTR("Unsupported")), 0) != 0) {
		return;
	}
	merged = new_dict();
	CFDictionaryApplyFunction(c->parent, copy_scalar, merged);
	CFDictionaryRemoveValue(merged, CFSTR("Unsupported"));
	if (rule != NULL) {
		apply_steps(rule, merged, value);
		name = CFStringCreateWithFormat(NULL, NULL, CFSTR("%@%s"), c->parent_name, rule->suffix);
	} else {
		if (text[0] != '\0' && text[strlen(text) - 1] == 's') {
			text[strlen(text) - 1] = '\0';
		}
		if (value != NULL) {
			CFDictionaryApplyFunction(value, copy_scalar, merged);
		}
		name = CFStringCreateWithFormat(NULL, NULL, CFSTR("%@[%s]"), c->parent_name, text);
	}
	list_ask(c->list, name, merged);
	c->list->companions++;
	CFRelease(name);
	CFRelease(merged);
}

static void
companions_of(const void *key, const void *value, void *context)
{
	struct companion_context *c = context;
	const struct ocf_companion *rule;
	char text[96] = "";

	if (CFGetTypeID(key) != CFStringGetTypeID() || CFStringFind(key, CFSTR("CompanionFormat"), 0).location == kCFNotFound) {
		return;
	}
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		/* HasSensorHDRCompanionFormat: a flag of the parent, the companion is the parent with HDR */
		CFStringGetCString(key, text, sizeof(text), kCFStringEncodingUTF8);
		rule = ocf_companion_rule(text);
		if (rule != NULL && rule->flag && CFBooleanGetValue(value)) {
			companion(key, NULL, c);
		}
	} else if (CFGetTypeID(value) == CFDictionaryGetTypeID()) {
		companion(key, value, c);
	} else if (CFGetTypeID(value) == CFArrayGetTypeID()) {
		for (CFIndex i = 0; i < CFArrayGetCount(value); i++) {
			CFDictionaryRef one = CFArrayGetValueAtIndex(value, i);

			if (CFGetTypeID(one) == CFDictionaryGetTypeID()) {
				companion(key, one, c);
			}
		}
	}
}

/*
 * The stream's formats: one for each distinct named format of the plist's stream formats of the devices on this camera's
 * port (camera.devices, with their device info bases) and of their companions (so that every AVCaptureDevice format of the
 * plist resolves to one), the named ones in name order first; without the plist, 1920x1080 at 30. Then CMCapture's own
 * rule is run over them for every name (a lasting check, one line per camera): "all resolve", or the names that do not.
 */
static CFArrayRef
sorted_names(CFDictionaryRef list)
{
	CFIndex n = CFDictionaryGetCount(list);
	const void **keys = calloc((size_t)n + 1, sizeof(void *));
	CFMutableArrayRef names = CFArrayCreateMutable(NULL, n, &kCFTypeArrayCallBacks);

	CFDictionaryGetKeysAndValues(list, keys, NULL);
	for (CFIndex i = 0; i < n; i++) {
		CFArrayAppendValue(names, keys[i]);
	}
	CFArraySortValues(names, CFRangeMake(0, n), compare_names, NULL);
	free(keys);
	return names;
}

static CFArrayRef
formats_for(const struct camera *c)
{
	struct format_list l = { .out = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks),
		.asked_names = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks) };
	CFDictionaryRef lists[4] = { NULL };
	int named = 0, resolved = 0, n_lists = 0;
	char missing[200] = "", from[200] = "";

	/* every device of the plist on this stream's port, each with its device info base's formats */
	for (unsigned k = 0; k < sizeof(c->devices) / sizeof(c->devices[0]) && c->devices[k] != NULL; k++) {
		if ((lists[n_lists] = device_stream_formats(c->devices[k])) != NULL) {
			n_lists++;
			strlcat(from, from[0] ? ", " : "", sizeof(from));
			strlcat(from, c->devices[k], sizeof(from));
		}
	}
	if (n_lists == 0) {
		char name[80] = "";

		if ((lists[0] = first_stream_formats(c, name, sizeof(name))) != NULL) {
			n_lists = 1;
			strlcpy(from, name, sizeof(from));
		}
	}
	/* the named formats first (each device's in name order), then the companions */
	for (int pass = 0; pass < 2; pass++) {
		for (int k = 0; k < n_lists; k++) {
			CFArrayRef names = sorted_names(lists[k]);

			for (CFIndex i = 0; i < CFArrayGetCount(names); i++) {
				CFStringRef name = CFArrayGetValueAtIndex(names, i);
				CFDictionaryRef entry = CFDictionaryGetValue(lists[k], name);
				struct companion_context cc = { &l, name, entry };

				if (CFGetTypeID(entry) != CFDictionaryGetTypeID()) {
					continue;
				}
				if (pass == 0) {
					list_ask(&l, name, entry);
					named++;
				} else {
					CFDictionaryApplyFunction(entry, companions_of, &cc);
				}
			}
			CFRelease(names);
		}
	}
	for (int k = 0; k < n_lists; k++) {
		CFRelease(lists[k]);
	}
	if (CFArrayGetCount(l.out) == 0) {
		struct ocf_format k;
		CFDictionaryRef f = format(NULL, NULL, &k);

		CFArrayAppendValue(l.out, f);
		CFRelease(f);
	}
	for (int i = 0; i < l.n_asked; i++) {
		if (l.asked[i].unsupported || ocf_resolve(&l.asked[i], l.keys, l.n) >= 0) {
			resolved++;
		} else if (strlen(missing) < sizeof(missing) - 40) {
			char text[80] = "";

			CFStringGetCString(CFArrayGetValueAtIndex(l.asked_names, i), text, sizeof(text), kCFStringEncodingUTF8);
			strlcat(missing, missing[0] ? ", " : ": ", sizeof(missing));
			strlcat(missing, text, sizeof(missing));
		}
	}
	oneios_camera_say("stream %s: %d stream formats for %d named formats and %d companions of the plist's %s; %d of %d resolve by "
	    "CMCapture's rule%s%s", c->name, (int)CFArrayGetCount(l.out), named, l.companions, from[0] ? from : "(no device)", resolved,
	    l.n_asked, resolved == l.n_asked ? " (all)" : ", these do not", missing);
	free(l.keys);
	free(l.asked);
	CFRelease(l.asked_names);
	return l.out;
}

/* ---- the stream ---- */
typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

struct output {
	const char *name;
	CFDictionaryRef config;         /* from VideoOutputConfigurations */
	bool enabled;
	void *handler;                  /* a block ^(CVPixelBufferRef, CMTime) */
	uint64_t delivered, refused, busy_skipped;
	bool said_pool, said_format;
	struct ocp_held held;
};

struct stream {
	const struct camera *camera;
	CFStringRef port;
	CFArrayRef formats;
	CFDictionaryRef supported, colour_info;
	CFMutableDictionaryRef extra_configs;   /* VideoOutputConfigurations for non-video outputs (e.g. Metadata) */
	CFMutableDictionaryRef extra_enabled;   /* VideoOutputsEnabled for non-video outputs */
	CFMutableDictionaryRef extra_handlers;  /* Handler dicts of passive outputs (StillImageRaw, Raw, Depth, Metadata, ...) */
	CFTypeRef raw_pool;                     /* SensorRawOutputBufferPool */
	CFTypeRef raw_pools;                    /* SensorRawOutputBufferPools (array or dict) */
	CFTypeRef raw_retained_counts;          /* SensorRawOutputRetainedBufferCounts (array or dict) */
	int raw_retained_count;                 /* SensorRawOutputRetainedBufferCount */
	double raw_pool_max_fps;                /* MaximumFrameRateForSensorRawOutputBufferPoolRequirements */
	int64_t scene_classifier_version;       /* SceneClassifierVersion as CMCapture set it (0: not set) */
	int sensor_id;                  /* ModuleInfo sensorID (CameraSetup.plist DefaultSensorIDs) */
	int format_index;
	double min_fps, max_fps, zoom;
	double torch_level, torch_beam_width;
	bool low_current_torch, high_current_torch;
	int flash_mode;
	unsigned stills_wanted;
	struct output out[OUTPUTS];
	pthread_mutex_t lock;
	pthread_t worker;
	_Atomic bool running, graph_running;
	bool worker_started;
	uint64_t frames;
	uint64_t last_pts_units;
};

/* Serializes stream start/stop across all FigCaptureDevice instances (the kernel allows one open client at a time). */
static pthread_mutex_t lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static CMBaseObjRef active_stream;
/* Cross-stream rear torch state and fallback queue when an active worker owns a non-IOKit/legacy kernel client. */
static _Atomic uint32_t global_torch_milli;
static _Atomic uint32_t pending_torch_role;
static _Atomic uint32_t pending_torch_milli;
static _Atomic bool pending_torch_dirty;

static struct stream *
stream_of(CMBaseObjRef o)
{
	return derived_storage(o);
}

/* The supported-but-passive outputs: advertised in SupportedOutputs and configured/enabled/handled by the graph,
 * but no frames of ours are delivered on them (nothing reads their pools). Depth is what the FrontVirtualWide node's
 * graph build needs to see configured; a depth map synthesized from one stream's picture would be wrong for the fused
 * output, so the handler is kept and called when (if) real disparity arrives — today it never does, mirroring how
 * Metadata outputs behave. */
static bool
passive_output(CFTypeRef name)
{
	return key_is(name, "Metadata") || key_is(name, "Depth") || key_is(name, "StillImageIntermediateTap") ||
	    key_is(name, "StillImageRaw") || key_is(name, "Raw") || key_is(name, "StillImageQuadra") ||
	    key_is(name, "HueMap") || key_is(name, "FrontEndPyramidScale0") ||
	    key_is(name, "FrontEndPyramidScale1") || key_is(name, "SecureSurfaces");
}

static void
active_format_dims(const struct stream *s, int *out_w, int *out_h)
{
	int w = 0, h = 0;

	if (s->formats != NULL && CFArrayGetCount(s->formats) > 0) {
		CFIndex idx = (s->format_index >= 0 && s->format_index < CFArrayGetCount(s->formats)) ? s->format_index : 0;
		const void *v = CFArrayGetValueAtIndex(s->formats, idx);

		if (v != NULL && CFGetTypeID(v) == CFDictionaryGetTypeID()) {
			w = int_at((CFDictionaryRef)v, "SensorWidth");
			h = int_at((CFDictionaryRef)v, "SensorHeight");
		}
	}
	if (w <= 0 || h <= 0 || w > 16384 || h > 16384) {
		w = 1920;
		h = 1080;
	}
	*out_w = w;
	*out_h = h;
}

/*
 * SensorRawOutputBufferPoolRequirements dictionary validated by -[BWFigVideoCaptureDevice sensorRawPixelFormat]
 * (iOS 27.2.1 24B156 CMCapture 0x1b0651ba4..0x1b0651ce4): requires all 6 CoreVideo keys
 * (MinimumBufferCount, Width, Height, BytesPerRowAlignment, PlaneAlignment, PixelFormatType).
 */
static CFDictionaryRef
raw_pool_requirements(const struct stream *s)
{
	CFMutableDictionaryRef d = new_dict();
	CFMutableDictionaryRef io = new_dict();
	CFNumberRef n;
	int w, h;

	active_format_dims(s, &w, &h);
	n = number_i(3);
	CFDictionarySetValue(d, kCVPixelBufferPoolMinimumBufferCountKey, n);
	CFRelease(n);
	n = number_i(w);
	CFDictionarySetValue(d, kCVPixelBufferWidthKey, n);
	CFRelease(n);
	n = number_i(h);
	CFDictionarySetValue(d, kCVPixelBufferHeightKey, n);
	CFRelease(n);
	n = number_i(64);
	CFDictionarySetValue(d, kCVPixelBufferBytesPerRowAlignmentKey, n);
	CFRelease(n);
	n = number_i(64);
	CFDictionarySetValue(d, kCVPixelBufferPlaneAlignmentKey, n);
	CFRelease(n);
	n = number_i((int64_t)PF_SENSOR_RAW);
	CFDictionarySetValue(d, kCVPixelBufferPixelFormatTypeKey, n);
	CFRelease(n);
	CFDictionarySetValue(d, kCVPixelBufferIOSurfacePropertiesKey, io);
	CFRelease(io);
	return d;
}

static int
output_index(CFTypeRef name)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (key_is(name, output_names[i])) {
			return i;
		}
	}
	return -1;
}

static void *
pb_pool_create(void *ctx)
{
	CVPixelBufferRef pb = NULL;

	return ctx != NULL && CVPixelBufferPoolCreatePixelBuffer(NULL, (CVPixelBufferPoolRef)ctx, &pb) == kCVReturnSuccess ? pb : NULL;
}

static bool
pb_is_in_use(void *ctx, void *buf)
{
	IOSurfaceRef surf;

	(void)ctx;
	if (buf == NULL) {
		return false;
	}
	surf = CVPixelBufferGetIOSurface((CVPixelBufferRef)buf);
	/* The pool slot's own CVPixelBufferRef holds IOSurface use count 1; only > 1 means another consumer holds it. */
	return surf != NULL && IOSurfaceGetUseCount(surf) > 1;
}

static void
pb_release(void *ctx, void *buf)
{
	(void)ctx;
	if (buf != NULL) {
		CVPixelBufferRelease((CVPixelBufferRef)buf);
	}
}

static const struct ocp_ops pb_ops = {
	.create = pb_pool_create,
	.is_in_use = pb_is_in_use,
	.release = pb_release,
};

static void
let_go(struct output *out)
{
	ocp_release_all(&out->held, &pb_ops, NULL);
}

static bool
is_mask_config_key(CFStringRef key)
{
	return key_is(key, "HumanFullBodiesMaskConfiguration") || key_is(key, "HumanHairMaskConfiguration") ||
	    key_is(key, "HumanSkinsMaskConfiguration") || key_is(key, "SkyMaskConfiguration") ||
	    key_is(key, "FocusSegmentationMaskConfiguration") || key_is(key, "LightSourceMaskConfiguration") ||
	    key_is(key, "WeightSegmentMapConfiguration");
}

static bool
is_thumbnail_config_key(CFStringRef key)
{
	return key_is(key, "LTMThumbnailConfiguration") || key_is(key, "PreLTMThumbnailConfiguration") ||
	    key_is(key, "PostColorProcessingThumbnailConfiguration");
}

/*
 * The colour each output was told to carry (Boot 15h, 2026-12-06). An ISP tags every output's buffers with the colour
 * the source node asked for and reports those tags in VideoOutputsColorInfo; -[BWMultiStreamCameraSourceNode
 * _verifyColorSpacePropertiesForAllOutputs] compares them with +[BWVideoFormat pixelBufferAttachmentsForColorSpace
 * Properties:] for each output and fails the graph -12780 (BWMultiStreamCameraSourceNode.m:15630) on any mismatch.
 * CMCapture never sets the property here, so the plug-in's check wrapper (OneiOSCamera.c) hands each output's
 * expected attachments to oneios_camera_learn_output_colour(); the stream then reports them and tags that output's
 * frames with them. Process-wide: every stream reports the one sRGB ColorSpace.
 */
static pthread_mutex_t colour_lock = PTHREAD_MUTEX_INITIALIZER;
static CFMutableDictionaryRef learned_colour;

void
oneios_camera_learn_output_colour(const void *output, const void *attachments)
{
	if (output == NULL || attachments == NULL || CFGetTypeID(output) != CFStringGetTypeID() ||
	    CFGetTypeID(attachments) != CFDictionaryGetTypeID()) {
		return;
	}
	pthread_mutex_lock(&colour_lock);
	if (learned_colour == NULL) {
		learned_colour = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	CFDictionarySetValue(learned_colour, output, attachments);
	pthread_mutex_unlock(&colour_lock);
}

/* A copy of the learned colours (an empty dictionary when none), for VideoOutputsColorInfo. */
static CFDictionaryRef
learned_colour_copy(void)
{
	CFDictionaryRef d;

	pthread_mutex_lock(&colour_lock);
	d = learned_colour != NULL ? CFDictionaryCreateCopy(NULL, learned_colour) : NULL;
	pthread_mutex_unlock(&colour_lock);
	return d != NULL ? d : new_dict();
}

/* VideoOutputsColorInfo when CMCapture never set one: the source node's expected attachments of each of the stream's
 * outputs (the rendered ones and the passive ones it configured), asked while the node allocates its pools
 * (oneios_camera_node_colour_info); outside that, the colours learned before. With s->lock held. */
static CFDictionaryRef
node_colour_info(const struct stream *s)
{
	const char *names[OUTPUTS + 24];
	char extra[24][64];
	size_t n = 0;
	const void *d;

	for (int i = 0; i < OUTPUTS; i++) {
		names[n++] = output_names[i];
	}
	if (s->extra_configs != NULL) {
		CFIndex count = CFDictionaryGetCount(s->extra_configs);
		const void **keys = calloc((size_t)count + 1, sizeof(void *));

		if (keys != NULL) {
			CFDictionaryGetKeysAndValues(s->extra_configs, keys, NULL);
			for (CFIndex i = 0; i < count && n < OUTPUTS + 24; i++) {
				if (CFGetTypeID(keys[i]) == CFStringGetTypeID() &&
				    CFStringGetCString(keys[i], extra[n - OUTPUTS], sizeof(extra[0]), kCFStringEncodingUTF8)) {
					names[n] = extra[n - OUTPUTS];
					n++;
				}
			}
			free(keys);
		}
	}
	d = oneios_camera_node_colour_info(names, n);
	return d != NULL ? d : learned_colour_copy();
}

/* Tags pb with the colour learned for output (true), or leaves it (false: the caller's defaults apply). */
static bool
tag_learned_colour(CVPixelBufferRef pb, const char *output)
{
	CFStringRef name = CFStringCreateWithCString(NULL, output, kCFStringEncodingUTF8);
	CFDictionaryRef a = NULL;

	pthread_mutex_lock(&colour_lock);
	if (learned_colour != NULL && name != NULL) {
		a = CFDictionaryGetValue(learned_colour, name);
		if (a != NULL) {
			CFRetain(a);
		}
	}
	pthread_mutex_unlock(&colour_lock);
	if (name != NULL) {
		CFRelease(name);
	}
	if (a == NULL) {
		return false;
	}
	CVBufferSetAttachments(pb, a, kCVAttachmentMode_ShouldPropagate);
	CFRelease(a);
	return true;
}

static CFMutableDictionaryRef
make_metadata_feature_cfg(int width, int height, uint32_t pf)
{
	CFMutableDictionaryRef d = new_dict();

	put(d, "Width", number_i(width));
	put(d, "Height", number_i(height));
	put(d, "PixelFormat", number_i((int)pf));
	put(d, "BufferPoolBytesPerRowAlignmentRequirement", number_i(64));
	put(d, "BufferPoolPlaneAlignmentRequirement", number_i(64));
	return d;
}

/* Default VideoOutputConfigurations["Metadata"] dictionary matching H16ISP CopyMetadataOutputFeatureConfiguration. */
static CFMutableDictionaryRef
default_metadata_config(void)
{
	static const char *const thumb_keys[] = {
		"LTMThumbnailConfiguration", "PreLTMThumbnailConfiguration", "PostColorProcessingThumbnailConfiguration",
	};
	static const char *const mask_keys[] = {
		"HumanFullBodiesMaskConfiguration", "HumanHairMaskConfiguration", "HumanSkinsMaskConfiguration",
		"SkyMaskConfiguration", "FocusSegmentationMaskConfiguration", "LightSourceMaskConfiguration",
		"WeightSegmentMapConfiguration",
	};
	CFMutableDictionaryRef m = new_dict();

	for (size_t i = 0; i < sizeof(thumb_keys) / sizeof(thumb_keys[0]); i++) {
		put(m, thumb_keys[i], make_metadata_feature_cfg(512, 384, PF_420F));
	}
	for (size_t i = 0; i < sizeof(mask_keys) / sizeof(mask_keys[0]); i++) {
		put(m, mask_keys[i], make_metadata_feature_cfg(512, 384, PF_L008));
	}
	return m;
}

static void
copy_dict_entry(const void *key, const void *value, void *context)
{
	CFDictionarySetValue((CFMutableDictionaryRef)context, key, value);
}

/*
 * Merges a caller-supplied VideoOutputConfigurations["Metadata"] update into `dst`, keeping prior feature
 * configurations and filling in default Width/Height/PixelFormat/alignment keys when the caller omits them
 * (BWMultiStreamCameraSourceNode reads back LTMThumbnailConfiguration and *MaskConfiguration immediately after set).
 */
static void
merge_metadata_config(CFMutableDictionaryRef dst, CFDictionaryRef src)
{
	CFIndex n = CFDictionaryGetCount(src);
	const void **keys = calloc((size_t)n + 1, sizeof(void *));
	const void **values = calloc((size_t)n + 1, sizeof(void *));

	if (keys == NULL || values == NULL) {
		free(keys);
		free(values);
		return;
	}
	CFDictionaryGetKeysAndValues(src, keys, values);
	for (CFIndex i = 0; i < n; i++) {
		CFStringRef k = keys[i];
		CFTypeRef v = values[i];

		if (CFGetTypeID(k) == CFStringGetTypeID() && v != NULL && CFGetTypeID(v) == CFDictionaryGetTypeID() &&
		    (is_thumbnail_config_key(k) || is_mask_config_key(k))) {
			CFTypeRef prev = CFDictionaryGetValue(dst, k);
			CFMutableDictionaryRef merged = prev != NULL && CFGetTypeID(prev) == CFDictionaryGetTypeID() ?
			    CFDictionaryCreateMutableCopy(NULL, 0, prev) :
			    make_metadata_feature_cfg(512, 384, is_mask_config_key(k) ? PF_L008 : PF_420F);

			CFDictionaryApplyFunction(v, copy_dict_entry, merged);
			if (!CFDictionaryContainsKey(merged, CFSTR("Width"))) {
				put(merged, "Width", number_i(512));
			}
			if (!CFDictionaryContainsKey(merged, CFSTR("Height"))) {
				put(merged, "Height", number_i(384));
			}
			if (!CFDictionaryContainsKey(merged, CFSTR("PixelFormat"))) {
				put(merged, "PixelFormat", number_i((int)(is_mask_config_key(k) ? PF_L008 : PF_420F)));
			}
			if (!CFDictionaryContainsKey(merged, CFSTR("BufferPoolBytesPerRowAlignmentRequirement"))) {
				put(merged, "BufferPoolBytesPerRowAlignmentRequirement", number_i(64));
			}
			if (!CFDictionaryContainsKey(merged, CFSTR("BufferPoolPlaneAlignmentRequirement"))) {
				put(merged, "BufferPoolPlaneAlignmentRequirement", number_i(64));
			}
			CFDictionarySetValue(dst, k, merged);
			CFRelease(merged);
		} else if (v != NULL) {
			CFDictionarySetValue(dst, k, v);
		}
	}
	free(keys);
	free(values);
}

/*
 * Opens a transient camera reader to send ONEIOS_CAMERA_TORCH.
 * When `iokit_only` is true, succeeds only over AppleH9CamInUserClient (where the kernel handles torch
 * lock-free without acquiring d.open) and returns -EBUSY on non-IOKit /dev or host stand-in paths so the
 * caller serializes through lifecycle_lock instead.
 */
static int
send_torch_transient(uint32_t role, uint32_t level_milli, bool iokit_only)
{
#ifndef ONEIOS_CAMERA_IOKIT
	if (iokit_only) {
		return -EBUSY;
	}
#endif
	oneios_camera_reader tmp;
	int e = oneios_camera_reader_open(&tmp, NULL);

	if (e != 0) {
		return e;
	}
	if (iokit_only && tmp.connect == 0) {
		oneios_camera_reader_close(&tmp);
		return -EBUSY;
	}
	e = oneios_camera_reader_set_torch(&tmp, role, level_milli);
	oneios_camera_reader_close(&tmp);
	return e;
}

/*
 * Applies a torch brightness request (0 = off, 1..=1000 = on) to the host bridge via the kernel camera driver.
 * First attempts a lock-free IOKit torch call WITHOUT taking lifecycle_lock: AppleH9CamInUserClient handles
 * ONEIOS_CAMERA_TORCH via oneios_camera_session_torch() without d.open, preventing a cameracaptured /
 * Control Center deadlock when another stream is open or stuck stopping in stream_stop_locked -> pthread_join.
 * Only falls back to lifecycle_lock (queuing onto active_stream or using a non-IOKit transient reader) on -EBUSY.
 */
static void
stream_apply_torch(struct stream *s, uint32_t level_milli)
{
	static bool said_unsupported;
	uint32_t role = s->camera->role;
	int e;

	if (level_milli > 1000u) {
		level_milli = 1000u;
	}
	e = send_torch_transient(role, level_milli, true);
	if (e == -EBUSY) {
		pthread_mutex_lock(&lifecycle_lock);
		if (active_stream != NULL && atomic_load(&stream_of(active_stream)->running)) {
			atomic_store(&pending_torch_role, role);
			atomic_store(&pending_torch_milli, level_milli);
			atomic_store(&pending_torch_dirty, true);
			pthread_mutex_unlock(&lifecycle_lock);
			return;
		}
		e = send_torch_transient(role, level_milli, false);
		pthread_mutex_unlock(&lifecycle_lock);
	}
	if (e == 0) {
		oneios_camera_say("stream %s: torch %u/1000", s->camera->name, level_milli);
	} else if (e == -EINVAL) {
		if (!said_unsupported) {
			said_unsupported = true;
			oneios_camera_say("stream %s: torch command not supported by running kernel (EINVAL)", s->camera->name);
		}
	} else {
		oneios_camera_say("stream %s: torch %u/1000 failed: %s", s->camera->name, level_milli, strerror(-e));
	}
}

static OSStatus
stream_copy_property(CMBaseObjRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "ModuleInfo")) {
		/* CMCapture reads sensorID (+[FigCaptureCameraParameters sensorIDStringFromModuleInfo:]: "0x%04x" of
		 * kFigCapturePropertyValue_SensorID) to locate tuning tables, and FigMotionProcessingUtilities.c:1893
		 * (GetFocalLengthParametersFromArrayUsingModuleInfo, called from BWFigVideoCaptureStream init ->
		 * FigMotionGetGravityFactor) asserts lensIDcf && actuatorIDcf && integratorIDcf (else err=-12783, aborting
		 * graph build and spinning Camera.app in session recovery). Passing 0 for the module IDs satisfied the assert
		 * and lets FigMotionGetGravityFactor fall back to the default FocalLengthCharacterization entry.
		 *
		 * Phone 2026-12-03/04 (out/session-logs/2026-12-04-owner-new): with all-zeros the characterization lookup
		 * walked CMCapture's FocalLengthCharacterization array for LensID 0, found no lens-module entry for it, and
		 * the coefficients walker asserted "value && ( CFNumberGetTypeID() == CFGetTypeID( value ) )" at
		 * FigMotionProcessingUtilities.c:1860 (err=-12783 twice per graph build, once at :1756 in
		 * FigMotionGetCameraCharacterizationData) -> BWMultiStreamCameraSourceNode.m:1777 err=-12780 -> the session
		 * tore the graph down and recovered, forever; the Camera app stayed black. The IDs are the stream's real
		 * sensor ID now (CameraSetup.plist DefaultSensorIDs: PortTypeBack 0x0903, PortTypeFrontSuperWide 0x0914),
		 * equal above the first hex digit as CMCapture's IDsEqualAboveFirstHexDigit compares them, so V54's own
		 * characterization entries match; the same values are answered in FocalLengthCharacterization (below). */
		/* ModuleFocusID must be nonzero alongside ModuleActuatorID: FigMotionGetCameraCharacterizationData
		 * (24B156 CMCapture 0x1b063e0d8..0x1b063e184) branches on ModuleFocusID != 0 && ModuleActuatorID != 0
		 * to select GetFocalLengthParametersFromArrayUsingModuleInfo (which reads V54 CameraSetup.plist's
		 * LensCoefficients/GravityFactor table and falls back cleanly to entry [0]). With ModuleFocusID == 0
		 * it fell through to the legacy fixed-focus GetFocalLengthParametersFromArrayUsingModuleLensID and
		 * asserted "value && ( CFNumberGetTypeID() == CFGetTypeID( value ) )" at FigMotionProcessingUtilities.c:1860
		 * (err=-12783 on every graph build in boot12). */
		static const char *const module_names[5] = {
			"ModuleLensID", "ModuleActuatorID", "ModuleIntegratorID", "ModuleFocusID", "ModuleIRFilterID"
		};
		CFMutableDictionaryRef m = new_dict();
		CFNumberRef id = number_i(s->sensor_id);
		CFNumberRef focus_id = number_i(1);
		CFNumberRef zero = number_i(0);

		CFDictionarySetValue(m, md_sensor_id != NULL ? md_sensor_id : CFSTR("sensorID"), id);
		for (int i = 0; i < 3; i++) {
			CFStringRef k = md_module_keys[i] != NULL ? CFRetain(md_module_keys[i]) :
			    CFStringCreateWithCString(NULL, module_names[i], kCFStringEncodingUTF8);

			CFDictionarySetValue(m, k, id);
			CFRelease(k);
		}
		{
			CFStringRef k3 = md_module_keys[3] != NULL ? CFRetain(md_module_keys[3]) :
			    CFStringCreateWithCString(NULL, module_names[3], kCFStringEncodingUTF8);
			CFStringRef k4 = md_module_keys[4] != NULL ? CFRetain(md_module_keys[4]) :
			    CFStringCreateWithCString(NULL, module_names[4], kCFStringEncodingUTF8);

			CFDictionarySetValue(m, k3, focus_id);
			CFDictionarySetValue(m, k4, zero);
			CFRelease(k3);
			CFRelease(k4);
		}
		CFRelease(zero);
		CFRelease(focus_id);
		CFRelease(id);
		value = m;
	} else if (key_is(key, "WhiteBalanceGain")) {
		/* { RedGain, GreenGain, BlueGain }, integers with 12 fraction bits (oneios_camera_formats.h): 1 each, the phone's
		 * picture comes white-balanced */
		static const char *const names[3] = { "RedGain", "GreenGain", "BlueGain" };
		CFMutableDictionaryRef g = new_dict();
		CFNumberRef one = number_i(OCF_WB_GAIN_ONE);

		for (int i = 0; i < 3; i++) {
			CFStringRef k = wb_keys[i] != NULL ? CFRetain(wb_keys[i]) : CFStringCreateWithCString(NULL, names[i], kCFStringEncodingUTF8);

			CFDictionarySetValue(g, k, one);
			CFRelease(k);
		}
		CFRelease(one);
		value = g;
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Apple Inc."));
	} else if (key_is(key, "SupportedFormatsArray")) {
		value = CFRetain(s->formats);
	} else if (key_is(key, "FormatIndex")) {
		value = number_i(s->format_index);
	} else if (key_is(key, "MinimumFrameRate")) {
		value = number_f(s->min_fps);
	} else if (key_is(key, "MaximumFrameRate") || key_is(key, "MaximumAllowedFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "TorchLevel")) {
		if (!s->camera->front) {
			value = number_f((double)atomic_load(&global_torch_milli) / 1000.0);
		} else {
			pthread_mutex_lock(&s->lock);
			value = number_f(s->torch_level);
			pthread_mutex_unlock(&s->lock);
		}
	} else if (key_is(key, "TorchActive")) {
		if (!s->camera->front) {
			value = CFRetain(atomic_load(&global_torch_milli) > 0u ? kCFBooleanTrue : kCFBooleanFalse);
		} else {
			pthread_mutex_lock(&s->lock);
			value = CFRetain(s->torch_level > 0.0 ? kCFBooleanTrue : kCFBooleanFalse);
			pthread_mutex_unlock(&s->lock);
		}
	} else if (key_is(key, "TorchOverheated")) {
		value = CFRetain(kCFBooleanFalse);
	} else if (key_is(key, "TorchBeamWidth")) {
		pthread_mutex_lock(&s->lock);
		value = number_f(s->torch_beam_width);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "ExposureBias")) {
		value = number_f(0);
	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/* Read back by the graph while it builds (HakiOS: a failed read tears the graph down). Includes both
		 * rendered video outputs (PrimaryScaler/SecondaryScaler/StillImage/IntermediateTap) and extra outputs
		 * such as Metadata (LTMThumbnailConfiguration, semantic mask configurations). */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = new_dict();

		pthread_mutex_lock(&s->lock);
		if (configs && s->extra_configs != NULL) {
			CFDictionaryApplyFunction(s->extra_configs, copy_dict_entry, d);
		} else if (!configs && s->extra_enabled != NULL) {
			CFDictionaryApplyFunction(s->extra_enabled, copy_dict_entry, d);
		}
		for (int i = 0; i < OUTPUTS; i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, output_names[i], kCFStringEncodingUTF8);

			if (configs && s->out[i].config != NULL) {
				CFDictionarySetValue(d, name, s->out[i].config);
			} else if (!configs) {
				CFDictionarySetValue(d, name, s->out[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
			}
			CFRelease(name);
		}
		pthread_mutex_unlock(&s->lock);
		value = d;
	} else if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		value = s->colour_info != NULL ? CFRetain(s->colour_info) : NULL;
		if (value == NULL) {
			value = node_colour_info(s);
		}
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(s->supported);
	} else if (key_is(key, "FocalLength")) {
		value = number_f(s->camera->focal_length);
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		value = number_f(s->camera->pixel_size);     /* required by the graph (HakiOS) */
	} else if (key_is(key, "MaxZoomFactor")) {
		value = number_f(8);
	} else if (key_is(key, "ZoomFactor")) {
		value = number_f(s->zoom);
	} else if (key_is(key, "SupportedColorSpaces")) {
		CFNumberRef srgb = number_i(0);

		value = CFArrayCreate(NULL, (const void **)&srgb, 1, &kCFTypeArrayCallBacks);
		CFRelease(srgb);
	} else if (key_is(key, "ColorSpace") || key_is(key, "DeviceOrientation")) {
		value = number_i(0);
	} else if (key_is(key, "FlashMode")) {
		pthread_mutex_lock(&s->lock);
		value = number_i(s->flash_mode);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "LowCurrentTorchEnabled")) {
		pthread_mutex_lock(&s->lock);
		value = CFRetain(s->low_current_torch ? kCFBooleanTrue : kCFBooleanFalse);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "HighCurrentTorchEnabled")) {
		pthread_mutex_lock(&s->lock);
		value = CFRetain(s->high_current_torch ? kCFBooleanTrue : kCFBooleanFalse);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "FaceDetectionConfiguration")) {
		value = new_dict();
	} else if (key_is(key, "HasAutoFocusPositionSensor") || key_is(key, "DeferAdditionOfAttachments") ||
	    key_is(key, "LTMThumbnailMetadataEnabled") || key_is(key, "DeliverLTMThumbnailMetadataOnStreamingOutputs")) {
		value = CFRetain(kCFBooleanFalse);
	} else if (key_is(key, "SensorRawOutputBufferPoolRequirements")) {
		pthread_mutex_lock(&s->lock);
		value = raw_pool_requirements(s);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "ActiveNondisruptiveSwitchingFormatsSensorRawOutputBufferPoolRequirements")) {
		/* BWFigVideoCaptureDevice _copyActiveNondisruptiveSwitchingSensorRawBufferPoolRequirements (24B156
		 * CMCapture 0x1b0651e10..0x1b0651fb0) fast-enumerates this property as an NSArray<NSDictionary *> and
		 * subscripts each entry with the 6 CoreVideo keys; returning a bare CFDictionary causes an uncaught
		 * -[__NSCFConstantString objectForKeyedSubscript:] NSInvalidArgumentException -> SIGABRT. */
		CFDictionaryRef req;

		pthread_mutex_lock(&s->lock);
		req = raw_pool_requirements(s);
		pthread_mutex_unlock(&s->lock);
		value = CFArrayCreate(NULL, (const void **)&req, 1, &kCFTypeArrayCallBacks);
		CFRelease(req);
	} else if (key_is(key, "SensorRawOutputBufferPool")) {
		pthread_mutex_lock(&s->lock);
		value = s->raw_pool != NULL ? CFRetain(s->raw_pool) : NULL;
		pthread_mutex_unlock(&s->lock);
		if (value == NULL) {
			return ERR_NOT_AVAILABLE;
		}
	} else if (key_is(key, "SensorRawOutputBufferPools")) {
		pthread_mutex_lock(&s->lock);
		value = s->raw_pools != NULL ? CFRetain(s->raw_pools) : new_dict();
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SensorRawOutputRetainedBufferCount")) {
		pthread_mutex_lock(&s->lock);
		value = number_i(s->raw_retained_count);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SensorRawOutputRetainedBufferCounts")) {
		pthread_mutex_lock(&s->lock);
		value = s->raw_retained_counts != NULL ? CFRetain(s->raw_retained_counts) : new_dict();
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "MaximumFrameRateForSensorRawOutputBufferPoolRequirements")) {
		pthread_mutex_lock(&s->lock);
		value = number_f(s->raw_pool_max_fps > 0 ? s->raw_pool_max_fps : s->max_fps);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SceneClassifierVersion")) {
		pthread_mutex_lock(&s->lock);
		value = number_i(s->scene_classifier_version);
		pthread_mutex_unlock(&s->lock);
	} else {
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
stream_set_property(CMBaseObjRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);

	if (key_is(key, "FormatIndex")) {
		int64_t i = (int64_t)number_of(value, -1);

		if (i < 0 || i >= CFArrayGetCount(s->formats)) {
			return ERR_PARAM;
		}
		s->format_index = (int)i;
		oneios_camera_say("stream %s: format %lld", s->camera->name, (long long)i);
		return 0;
	}
	if (key_is(key, "ZoomFactor")) {
		double zoom = number_of(value, 1);

		s->zoom = zoom < 1 ? 1 : zoom > 8 ? 8 : zoom;
		return 0;
	}
	if (key_is(key, "MinimumFrameRate") || key_is(key, "MaximumFrameRate")) {
		*(key_is(key, "MinimumFrameRate") ? &s->min_fps : &s->max_fps) = number_of(value, 30);
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "TorchLevel")) {
		double level = number_of(value, 0.0);
		uint32_t milli;

		if (level < 0.0) {
			level = 0.0;
		} else if (level > 1.0) {
			level = 1.0;
		}
		milli = level <= 0.0 ? 0u : (uint32_t)(level * 1000.0 + 0.5);
		if (milli > 1000u) {
			milli = 1000u;
		}
		pthread_mutex_lock(&s->lock);
		s->torch_level = (double)milli / 1000.0;
		pthread_mutex_unlock(&s->lock);
		if (!s->camera->front) {
			atomic_store(&global_torch_milli, milli);
			stream_apply_torch(s, milli);
		}
		return 0;
	}
	if (key_is(key, "TorchBeamWidth")) {
		pthread_mutex_lock(&s->lock);
		s->torch_beam_width = number_of(value, 0.5);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "LowCurrentTorchEnabled")) {
		pthread_mutex_lock(&s->lock);
		s->low_current_torch = number_of(value, 0.0) != 0.0;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "HighCurrentTorchEnabled")) {
		pthread_mutex_lock(&s->lock);
		s->high_current_torch = number_of(value, 0.0) != 0.0;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "FlashMode")) {
		pthread_mutex_lock(&s->lock);
		s->flash_mode = (int)number_of(value, 0.0);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled") || key_is(key, "VideoOutputHandlers")) {
		bool configs = key_is(key, "VideoOutputConfigurations"), enabled = key_is(key, "VideoOutputsEnabled");
		CFIndex n;
		const void **keys, **values;

		say_once("stream: set", key, value);
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
			return 0;
		}
		n = CFDictionaryGetCount(value);
		keys = calloc((size_t)n + 1, sizeof(void *));
		values = calloc((size_t)n + 1, sizeof(void *));
		CFDictionaryGetKeysAndValues(value, keys, values);
		pthread_mutex_lock(&s->lock);
		for (CFIndex i = 0; i < n; i++) {
			int k = output_index(keys[i]);
			struct output *out;

			if (k < 0) {
				if (configs && s->extra_configs != NULL && values[i] != NULL &&
				    CFGetTypeID(values[i]) == CFDictionaryGetTypeID()) {
					if (key_is(keys[i], "Metadata")) {
						CFTypeRef prev = CFDictionaryGetValue(s->extra_configs, CFSTR("Metadata"));
						CFMutableDictionaryRef dst = prev != NULL && CFGetTypeID(prev) == CFDictionaryGetTypeID() ?
						    CFDictionaryCreateMutableCopy(NULL, 0, prev) : default_metadata_config();

						merge_metadata_config(dst, values[i]);
						CFDictionarySetValue(s->extra_configs, CFSTR("Metadata"), dst);
						CFRelease(dst);
					} else {
						CFDictionarySetValue(s->extra_configs, keys[i], values[i]);
					}
				} else if (enabled && s->extra_enabled != NULL && values[i] != NULL) {
					CFDictionarySetValue(s->extra_enabled, keys[i], values[i]);
				} else if (!configs && !enabled && s->extra_handlers != NULL) {
					/* Retain the full handler dictionary for passive outputs (StillImageRaw, Raw,
					 * Depth, StillImageIntermediateTap, Metadata, HueMap, ...), removing it on clear. */
					if (values[i] != NULL && CFGetTypeID(values[i]) == CFDictionaryGetTypeID() &&
					    CFDictionaryGetCount(values[i]) > 0) {
						CFDictionarySetValue(s->extra_handlers, keys[i], values[i]);
					} else {
						CFDictionaryRemoveValue(s->extra_handlers, keys[i]);
					}
				}
				if (!passive_output(keys[i])) {
					say_once("stream: an output not here:", keys[i], NULL);
				}
				continue;
			}
			out = &s->out[k];
			if (configs) {
				if (out->config != NULL) {
					CFRelease(out->config);
				}
				let_go(out);
				out->said_pool = false;
				out->said_format = false;
				out->config = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ? CFRetain(values[i]) : NULL;
			} else if (enabled) {
				bool now_enabled = number_of(values[i], 1) != 0;

				if (out->enabled && !now_enabled) {
					let_go(out);
				}
				out->enabled = now_enabled;
			} else {
				CFTypeRef h = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ?
				    CFDictionaryGetValue(values[i], CFSTR("PixelBufferHandler")) : NULL;

				if (out->handler != NULL) {
					CFRelease(out->handler);
				}
				out->handler = h != NULL ? (void *)CFRetain(h) : NULL;
			}
		}
		pthread_mutex_unlock(&s->lock);
		free(keys);
		free(values);
		return 0;
	}
	if (key_is(key, "StillImageCaptureNow")) {
		pthread_mutex_lock(&s->lock);
		s->stills_wanted++;
		pthread_mutex_unlock(&s->lock);
		say_once("stream: a photograph asked for", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			CFRelease(s->colour_info);
		}
		s->colour_info = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "SensorRawOutputBufferPool")) {
		pthread_mutex_lock(&s->lock);
		if (s->raw_pool != NULL) {
			CFRelease(s->raw_pool);
		}
		s->raw_pool = value != NULL ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "SensorRawOutputBufferPools")) {
		pthread_mutex_lock(&s->lock);
		if (s->raw_pools != NULL) {
			CFRelease(s->raw_pools);
		}
		s->raw_pools = value != NULL ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "SensorRawOutputRetainedBufferCount")) {
		pthread_mutex_lock(&s->lock);
		s->raw_retained_count = (int)number_of(value, 0);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "SensorRawOutputRetainedBufferCounts")) {
		pthread_mutex_lock(&s->lock);
		if (s->raw_retained_counts != NULL) {
			CFRelease(s->raw_retained_counts);
		}
		s->raw_retained_counts = value != NULL ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "MaximumFrameRateForSensorRawOutputBufferPoolRequirements")) {
		pthread_mutex_lock(&s->lock);
		s->raw_pool_max_fps = number_of(value, s->max_fps);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "SceneClassifierVersion")) {
		pthread_mutex_lock(&s->lock);
		s->scene_classifier_version = (int64_t)number_of(value, 0);
		pthread_mutex_unlock(&s->lock);
		say_once("stream: set (kept, no scene classifier)", key, value);
		return 0;
	}
	say_once("stream: set (taken, not used)", key, value);
	return 0;
}

/* ---- the frames ---- */
/* Called with s->lock held. Never hands out an IOSurface that a consumer (e.g. backboardd/Camera) is still reading. */
static CVPixelBufferRef
output_buffer(struct output *out)
{
	CFTypeRef value = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;
	unsigned skipped = 0;
	CVPixelBufferRef pb;

	if (value == NULL || CFGetTypeID(value) != CVPixelBufferPoolGetTypeID()) {
		if (!out->said_pool) {
			out->said_pool = true;
			oneios_camera_say("%s: no pool of the graph's in the configuration: no pictures", out->name);
		}
		return NULL;
	}
	pb = ocp_acquire(&out->held, &pb_ops, (void *)value, OCP_MAX_TRIES, &skipped);
	out->busy_skipped += skipped;
	if (pb == NULL && out->refused++ % 300 == 0) {
		oneios_camera_say("%s: the graph's pool has no idle buffer to spare (%llu frames dropped, %llu in-use skips)", out->name,
		    (unsigned long long)out->refused, (unsigned long long)out->busy_skipped);
	}
	return pb;
}

/* Called with s->lock held; releases s->lock across CPU scaling and the PixelBufferHandler callback, then re-acquires it. */
static bool
deliver_locked(struct stream *s, struct output *out, bool still, const struct oneios_camera_frame *f, const uint8_t *picture,
    uint64_t pts_units)
{
	CVPixelBufferRef pb = output_buffer(out);
	void *handler;
	uint32_t pf, width, height;
	CVReturn lock_rc;
	int e = -EINVAL;

	if (pb == NULL) {
		return false;
	}
	handler = (void *)CFRetain(out->handler);
	pthread_mutex_unlock(&s->lock);

	pf = CVPixelBufferGetPixelFormatType(pb);
	width = (uint32_t)CVPixelBufferGetWidth(pb);
	height = (uint32_t)CVPixelBufferGetHeight(pb);
	lock_rc = CVPixelBufferLockBaseAddress(pb, 0);
	if (lock_rc == kCVReturnSuccess) {
		if ((pf == PF_420F || pf == PF_420V) && CVPixelBufferGetPlaneCount(pb) == 2) {
			uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
			uint8_t *cbcr = CVPixelBufferGetBaseAddressOfPlane(pb, 1);

			if (y != NULL && cbcr != NULL) {
				e = oneios_camera_scale_nv12(f, picture, y, CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
				    cbcr, CVPixelBufferGetBytesPerRowOfPlane(pb, 1), width, height, pf == PF_420V);
			}
		} else if ((pf == PF_X420 || pf == PF_X422 || pf == PF_XF20 || pf == PF_XF22) && CVPixelBufferGetPlaneCount(pb) == 2) {
			uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
			uint8_t *cbcr = CVPixelBufferGetBaseAddressOfPlane(pb, 1);

			if (y != NULL && cbcr != NULL) {
				e = oneios_camera_scale_10bit_range(f, picture, y, CVPixelBufferGetBytesPerRowOfPlane(pb, 0),
				    cbcr, CVPixelBufferGetBytesPerRowOfPlane(pb, 1), width, height, pf == PF_X422 || pf == PF_XF22,
				    pf == PF_X420 || pf == PF_X422);
			}
		} else if (pf == PF_BGRA) {
			uint8_t *bgra = CVPixelBufferGetBaseAddress(pb);

			if (bgra != NULL) {
				e = oneios_camera_scale_bgra(f, picture, bgra, CVPixelBufferGetBytesPerRow(pb), width, height);
			}
		}
		CVPixelBufferUnlockBaseAddress(pb, 0);
	}
	if (lock_rc != kCVReturnSuccess || e != 0) {
		CVPixelBufferRelease(pb);
		CFRelease(handler);
		pthread_mutex_lock(&s->lock);
		if (lock_rc == kCVReturnSuccess && !out->said_format) {
			out->said_format = true;
			oneios_camera_say("%s: %ux%u '%c%c%c%c' buffers are not filled here", out->name, width, height, (char)(pf >> 24),
			    (char)(pf >> 16), (char)(pf >> 8), (char)pf);
		}
		return false;
	}
	/* Clear recycled pool buffer attachments so metadata from prior frames cannot leak across frames. */
	CVBufferRemoveAllAttachments(pb);
	if (!tag_learned_colour(pb, out->name)) {
		if (pf != PF_BGRA) {
			CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
		}
		CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
		CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
	}
	if (md_attachment != NULL) {
		CFMutableDictionaryRef m = new_dict();

		if (md_port != NULL) {
			CFDictionarySetValue(m, md_port, s->port);
		}
		CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
		CFRelease(m);
	}
	((pixel_buffer_handler)handler)(pb, CMClockMakeHostTimeFromSystemUnits(pts_units));
	CFRelease(handler);

	pthread_mutex_lock(&s->lock);
	if (!still && atomic_load(&s->graph_running) && out->enabled) {
		ocp_hold(&out->held, &pb_ops, NULL, pb);
	} else {
		CVPixelBufferRelease(pb);
	}
	if (out->delivered++ == 0) {
		oneios_camera_say("%s %s: the first picture given (%ux%u '%c%c%c%c' from %ux%u)", s->camera->name, out->name, width, height,
		    (char)(pf >> 24), (char)(pf >> 16), (char)(pf >> 8), (char)pf, f->width, f->height);
	}
	return true;
}

static void *
worker(void *context)
{
	CMBaseObjRef o = context;
	struct stream *s = stream_of(o);
	oneios_camera_reader reader;
	unsigned quiet = 0;
	int e;

	pthread_setname_np("oneios-camera");
	if ((e = oneios_camera_reader_open(&reader, NULL)) != 0 ||
	    (e = oneios_camera_reader_select(&reader, s->camera->role, 1920, 1080, 30)) != 0) {
		oneios_camera_say("stream %s: the kernel's camera: %s", s->camera->name, strerror(-e));
		if (reader.scratch) {
			oneios_camera_reader_close(&reader);
		}
		atomic_store(&s->running, false);
		return NULL;
	}
	oneios_camera_say("stream %s: reading frames through %s", s->camera->name, reader.connect ? "AppleH9CamIn" : ONEIOS_CAMERA_DEVICE);
	/* Apply any torch level set before stream_start (e.g. Camera.app video torch or Control Center). */
	if (!s->camera->front) {
		uint32_t init_torch = atomic_load(&global_torch_milli);

		if (init_torch > 0u) {
			(void)oneios_camera_reader_set_torch(&reader, s->camera->role, init_torch);
		}
	}
	while (atomic_load(&s->running)) {
		struct oneios_camera_frame header;
		const uint8_t *picture;
		uint64_t pts_units;

		if (atomic_exchange(&pending_torch_dirty, false)) {
			uint32_t role = atomic_load(&pending_torch_role);
			uint32_t lvl = atomic_load(&pending_torch_milli);
			int te = oneios_camera_reader_set_torch(&reader, role, lvl);

			if (te == 0) {
				oneios_camera_say("stream %s: torch %u/1000 (role %u, streaming)", s->camera->name, lvl, role);
			} else {
				oneios_camera_say("stream %s: torch %u/1000 (role %u, streaming) failed: %s", s->camera->name, lvl, role, strerror(-te));
			}
		}
		if ((e = oneios_camera_reader_next(&reader, &header, &picture)) != 0) {
			if (!atomic_load(&s->running)) {
				break;
			}
			if (quiet++ % 30 == 0) {
				oneios_camera_say("stream %s: no frame: %s", s->camera->name, strerror(-e));
			}
			usleep(e == -EAGAIN ? 10000 : 100000);       /* the kernel's EAGAIN comes after a 1 s wait */
			continue;
		}
		quiet = 0;
		if (s->frames++ == 0) {
			oneios_camera_say("stream %s: the first frame: %ux%u, camera %u, turned %u", s->camera->name, header.width, header.height,
			    header.sensor, header.orientation);
		}
		pts_units = ocp_next_pts(header.time, mach_absolute_time(), &s->last_pts_units);
		pthread_mutex_lock(&s->lock);
		for (int i = 0; atomic_load(&s->graph_running) && i < OUTPUTS; i++) {
			struct output *out = &s->out[i];
			bool still = i == 2;

			if (out->handler == NULL || out->config == NULL || !out->enabled || (still && s->stills_wanted == 0)) {
				continue;
			}
			if (deliver_locked(s, out, still, &header, picture, pts_units) && still && s->stills_wanted > 0) {
				s->stills_wanted--;
				oneios_camera_say("stream %s: the photograph is given", s->camera->name);
			}
		}
		pthread_mutex_unlock(&s->lock);
	}
	oneios_camera_reader_close(&reader);
	oneios_camera_say("stream %s: the frames stopped (%llu)", s->camera->name, (unsigned long long)s->frames);
	return NULL;
}

static OSStatus stream_stop(CMBaseObjRef o);

/*
 * The stream's own notifications, as H10ISP's stream posts them (CoreMedia's notification center, the stream as the
 * object): "StreamStarting" and "StreamStarted" around a Start, "StreamStopping" and "StreamStopped" around a Stop.
 * Ported from Jesvi-iOS userland/src/camera_device.c post() (a13e406; MIT, the HakiOS authors): there
 * BWFigVideoCaptureDevice waited for StreamStopped (captureStreamWillStopStreaming:, _deviceDidStopStreaming), and
 * without it every stop ended in "Timed out waiting for the capture graph to stop" and mediaserverd's SIGTRAP. Ours
 * posted none (2026-11-25), and the 2026-11-24 boot's graph never reached a Start. Boot argument
 * oneios-camera-notify=0 posts none (docs/switches.md). Each posted name is said once: "stream: posted StreamStarted".
 */
static bool
notify_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = { 0 };
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || strstr(args, "oneios-camera-notify=0") == NULL;
	}
	return on != 0;
}

static void
post(CMBaseObjRef o, CFStringRef name)
{
	static void *(*center)(void);
	static OSStatus (*post_notification)(void *, CFStringRef, const void *, CFTypeRef, uint32_t);
	static bool looked;
	static unsigned said;

	if (!notify_on()) {
		return;
	}
	if (!looked) {
		looked = true;
		center = dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter");
		post_notification = dlsym(RTLD_DEFAULT, "CMNotificationCenterPostNotification");
		if (center == NULL || post_notification == NULL) {
			oneios_camera_say("stream: no CMNotificationCenter: the stream's notifications are not posted");
		}
	}
	if (center != NULL && post_notification != NULL) {
		(void)post_notification(center(), name, o, NULL, 0);
		if (said++ < 8) {
			char text[32] = "";

			(void)CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8);
			oneios_camera_say("stream: posted %s", text);
		}
	}
}

/* Called with lifecycle_lock held. Stops the worker and releases held buffers; clears active_stream if it was o. */
static void
stream_stop_locked(CMBaseObjRef o)
{
	struct stream *s = stream_of(o);

	pthread_mutex_lock(&s->lock);
	atomic_store(&s->graph_running, false);
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
	}
	pthread_mutex_unlock(&s->lock);
	atomic_store(&s->running, false);
	if (s->worker_started) {
		pthread_join(s->worker, NULL);
		s->worker_started = false;
		oneios_camera_say("stream %s: stopped (%llu pictures given, %llu in-use skips)", s->camera->name,
		    (unsigned long long)s->out[0].delivered, (unsigned long long)s->out[0].busy_skipped);
	}
	if (active_stream == o) {
		active_stream = NULL;
	}
}

/* Frames are read from the graph's Start on and given out while it runs (stream_stop ends both). */
static OSStatus
stream_begin(CMBaseObjRef o, bool graph)
{
	struct stream *s = stream_of(o);

	if (graph) {
		pthread_mutex_lock(&s->lock);
		atomic_store(&s->graph_running, true);
		s->last_pts_units = 0;
		pthread_mutex_unlock(&s->lock);
		oneios_camera_say("stream %s: the graph starts the stream (format %d)", s->camera->name, s->format_index);
	}
	pthread_mutex_lock(&lifecycle_lock);
	if (atomic_load(&s->running)) {
		pthread_mutex_unlock(&lifecycle_lock);
		return 0;
	}
	if (s->worker_started) {
		pthread_join(s->worker, NULL);
		s->worker_started = false;
	}
	/* One camera at a time: the kernel has one client, across all FigCaptureDevice instances. */
	if (active_stream != NULL && active_stream != o) {
		stream_stop_locked(active_stream);
	}
	atomic_store(&s->running, true);
	s->frames = 0;
	if (pthread_create(&s->worker, NULL, worker, o) != 0) {
		atomic_store(&s->running, false);
		pthread_mutex_unlock(&lifecycle_lock);
		return ERR_UNSUPPORTED;
	}
	s->worker_started = true;
	active_stream = o;
	pthread_mutex_unlock(&lifecycle_lock);
	return 0;
}

static OSStatus
stream_start(CMBaseObjRef o)
{
	OSStatus st;

	post(o, CFSTR("StreamStarting"));
	st = stream_begin(o, true);
	if (st == 0) {
		post(o, CFSTR("StreamStarted"));
	}
	return st;
}

static OSStatus
stream_stop_internal(CMBaseObjRef o, bool notify)
{
	if (notify) {
		post(o, CFSTR("StreamStopping"));   /* every Stop, as Jesvi-iOS posts them: the graph waits for StreamStopped */
	}
	pthread_mutex_lock(&lifecycle_lock);
	stream_stop_locked(o);
	pthread_mutex_unlock(&lifecycle_lock);
	if (notify) {
		post(o, CFSTR("StreamStopped"));
	}
	return 0;
}

static OSStatus
stream_stop(CMBaseObjRef o)
{
	return stream_stop_internal(o, true);
}

static OSStatus
stream_add_attachments(CMBaseObjRef o, CMSampleBufferRef sbuf, CFDictionaryRef options)
{
	struct stream *s = stream_of(o);
	CVImageBufferRef image = sbuf != NULL ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
	CFTypeRef ours = image != NULL && md_attachment != NULL ? CVBufferCopyAttachment(image, md_attachment, NULL) : NULL;

	(void)options;
	(void)s;
	if (ours != NULL) {
		if (CMGetAttachment(sbuf, md_attachment, NULL) == NULL) {
			CMSetAttachment(sbuf, md_attachment, ours, kCMAttachmentMode_ShouldPropagate);
		}
		CFRelease(ours);
	}
	return 0;
}

static OSStatus
stream_invalidate(CMBaseObjRef o)
{
	return stream_stop_internal(o, true);
}

static void
stream_finalize(CMBaseObjRef o)
{
	struct stream *s = stream_of(o);

	/* Never post notifications on an object being finalized. */
	(void)stream_stop_internal(o, false);
	if (!s->camera->front && s->torch_level > 0.0) {
		s->torch_level = 0.0;
		atomic_store(&global_torch_milli, 0u);
		stream_apply_torch(s, 0u);
	}
	for (int i = 0; i < OUTPUTS; i++) {
		if (s->out[i].config) {
			CFRelease(s->out[i].config);
		}
		if (s->out[i].handler) {
			CFRelease(s->out[i].handler);
		}
	}
	if (s->extra_configs) {
		CFRelease(s->extra_configs);
	}
	if (s->extra_enabled) {
		CFRelease(s->extra_enabled);
	}
	if (s->extra_handlers) {
		CFRelease(s->extra_handlers);
	}
	if (s->raw_pool) {
		CFRelease(s->raw_pool);
	}
	if (s->raw_pools) {
		CFRelease(s->raw_pools);
	}
	if (s->raw_retained_counts) {
		CFRelease(s->raw_retained_counts);
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
	pthread_mutex_destroy(&s->lock);
}

static CFStringRef
stream_description(CMBaseObjRef o)
{
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("<OneiOSCaptureStream: %s, the phone's camera %u>"), stream_of(o)->camera->name,
	    stream_of(o)->camera->role);
}

static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, stream_description, stream_copy_property, stream_set_property,
	NULL, { NULL, NULL, NULL }
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments, { NULL, NULL } };
static const struct vtable stream_vtable = { NULL, &stream_base, &stream_derived };

static CMBaseObjRef
stream_create(CFAllocatorRef allocator, const struct camera *camera)
{
	CMBaseObjRef o = NULL;
	struct stream *s;

	if (derived_create(allocator, &stream_vtable, stream_class_id(), &o) != 0 || o == NULL) {
		oneios_camera_say("the stream of %s cannot be made", camera->name);
		return NULL;
	}
	s = stream_of(o);
	memset(s, 0, sizeof(*s));
	pthread_mutex_init(&s->lock, NULL);
	s->camera = camera;
	s->port = camera->front ? port_front : port_back;
	s->sensor_id = sensor_id_for(s->port, camera);
	s->min_fps = 2;
	s->max_fps = 30;
	s->zoom = 1;
	s->torch_beam_width = 0.5;
	s->extra_configs = new_dict();
	put(s->extra_configs, "Metadata", default_metadata_config());
	s->extra_enabled = new_dict();
	s->extra_handlers = new_dict();
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
	}
	s->out[0].enabled = true;       /* PrimaryScaler defaults enabled unless VideoOutputsEnabled turns it off */
	s->formats = formats_for(camera);
	/* Seed passive advertised outputs in VideoOutputConfigurations/VideoOutputsEnabled (disabled by default,
	 * sized from the stream's first format) so BWMultiStreamCameraSourceNode never sees an absent read when
	 * walking SupportedOutputs on Back or Front streams. */
	int dw = 0, dh = 0;

	active_format_dims(s, &dw, &dh);
	put(s->extra_configs, "Depth", make_metadata_feature_cfg(dw, dh, PF_420F));
	put(s->extra_configs, "StillImageIntermediateTap", make_metadata_feature_cfg(dw, dh, PF_420F));
	put(s->extra_configs, "StillImageRaw", make_metadata_feature_cfg(dw, dh, PF_SENSOR_RAW));
	put(s->extra_configs, "Raw", make_metadata_feature_cfg(dw, dh, PF_SENSOR_RAW));
	put(s->extra_configs, "StillImageQuadra", make_metadata_feature_cfg(dw, dh, PF_SENSOR_RAW));
	put(s->extra_configs, "HueMap", make_metadata_feature_cfg(dw, dh, PF_L008));
	put(s->extra_configs, "FrontEndPyramidScale0", make_metadata_feature_cfg(dw, dh, PF_420F));
	put(s->extra_configs, "FrontEndPyramidScale1", make_metadata_feature_cfg(dw, dh, PF_420F));
	put(s->extra_configs, "SecureSurfaces", make_metadata_feature_cfg(dw, dh, PF_420F));
	put(s->extra_enabled, "Depth", CFRetain(kCFBooleanFalse));
	put(s->extra_enabled, "StillImageIntermediateTap", CFRetain(kCFBooleanFalse));
	put(s->extra_enabled, "StillImageRaw", CFRetain(kCFBooleanFalse));
	put(s->extra_enabled, "Raw", CFRetain(kCFBooleanFalse));
	put(s->extra_enabled, "StillImageQuadra", CFRetain(kCFBooleanFalse));
	put(s->extra_enabled, "HueMap", CFRetain(kCFBooleanFalse));
	put(s->extra_enabled, "FrontEndPyramidScale0", CFRetain(kCFBooleanFalse));
	put(s->extra_enabled, "FrontEndPyramidScale1", CFRetain(kCFBooleanFalse));
	put(s->extra_enabled, "SecureSurfaces", CFRetain(kCFBooleanFalse));
	s->supported = supported(stream_props, sizeof(stream_props) / sizeof(stream_props[0]));
	return o;
}

/* ---- the device ---- */
struct device {
	CFArrayRef streams;
	CFDictionaryRef supported;
};

static OSStatus
device_copy_property(CMBaseObjRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct device *d = derived_storage(o);
	CFTypeRef value;

	(void)allocator;
	if (key_is(key, "StreamArray")) {
		value = CFRetain(d->streams);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(d->supported);
	} else if (key_is(key, "FocalLengthCharacterization")) {
		/* One entry per lens module, the shape FigMotionProcessingUtilities walks (read in the 24B156 shared cache):
		 * every scalar a CFNumber - ModuleIDSchemeVersion, the module IDs (ours equal the stream's sensor ID, see
		 * stream_copy_property's ModuleInfo), GravityFactor, and LensCoefficients [{LensID, LensCoefficient[2]}].
		 * With it FigMotionGetCameraCharacterizationData (FigMotionProcessingUtilities.c:1756) finds a compliant
		 * entry for the requested LensID instead of asserting "value && ( CFNumberGetTypeID() == CFGetTypeID(
		 * value ) )" (:1860, err=-12783), which made BWMultiStreamCameraSourceNode.m:1777 fail -12780 and spin
		 * Camera.app's session recovery on a black viewfinder (phone 2026-12-03/04, 11 assert pairs per session).
		 * The coefficients are the gravitational default's shape, not calibration: Camera.app's field of view is
		 * driven by the stream's FocalLength and the formats, as before. */
		struct stream *s = d->streams != NULL && CFArrayGetCount(d->streams) > 0 ?
		    stream_of((CMBaseObjRef)(uintptr_t)CFArrayGetValueAtIndex(d->streams, 0)) : NULL;
		CFMutableDictionaryRef coeffs, entry;
		CFMutableArrayRef coeff_list, all;
		CFArrayRef lc;
		CFNumberRef id, grav, num[2];

		id = number_i(s != NULL ? s->sensor_id : 0);
		grav = number_f(1.0);
		num[0] = number_f(s != NULL ? s->camera->focal_length : 3.0);
		num[1] = number_f(0.0);
		coeffs = new_dict();
		CFDictionarySetValue(coeffs, CFSTR("LensID"), id);
		lc = CFArrayCreate(NULL, (const void **)num, 2, &kCFTypeArrayCallBacks);
		CFDictionarySetValue(coeffs, CFSTR("LensCoefficient"), lc);
		CFRelease(lc);
		coeff_list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
		CFArrayAppendValue(coeff_list, coeffs);
		entry = new_dict();
		CFNumberRef ver = number_i(1);
		CFDictionarySetValue(entry, CFSTR("ModuleIDSchemeVersion"), ver);
		CFRelease(ver);
		CFDictionarySetValue(entry, CFSTR("ModuleLensID"), id);
		CFDictionarySetValue(entry, CFSTR("ModuleActuatorID"), id);
		CFDictionarySetValue(entry, CFSTR("ModuleIntegratorID"), id);
		CFDictionarySetValue(entry, CFSTR("GravityFactor"), grav);
		CFDictionarySetValue(entry, CFSTR("LensCoefficients"), coeff_list);
		all = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
		CFArrayAppendValue(all, entry);
		CFRelease(coeffs);
		CFRelease(coeff_list);
		CFRelease(entry);
		CFRelease(grav);
		CFRelease(num[0]);
		CFRelease(num[1]);
		CFRelease(id);
		value = all;
	} else if (key_is(key, "SupportedSynchronizedStreamsGroups") || key_is(key, "SupportedISPProcessionSessionTypes")) {
		value = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	} else if (key_is(key, "ClientIsActive")) {
		value = CFRetain(kCFBooleanTrue);
	} else {
		say_once("device: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
device_set_property(CMBaseObjRef o, CFStringRef key, CFTypeRef value)
{
	(void)o;
	say_once("device: set (taken, not used)", key, value);
	return 0;
}

static OSStatus
device_request_streams(CMBaseObjRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	(void)options;
	oneios_camera_say("device: streams asked for (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	/*
	 * The vendor reserves the streams for each device it publishes too (every start of cameracaptured), not only for a
	 * capture session: HakiOS opened the camera here, so each start of cameracaptured opened the phone's camera for
	 * frames nobody took ("reading frames through AppleH9CamIn", then "no frame", phone 2026-11-23). The camera is
	 * opened by the graph's Start (stream_start) only.
	 */
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjRef o, CFArrayRef streams, CFDictionaryRef options)
{
	static unsigned said;
	struct device *d = derived_storage(o);

	(void)options;
	if (said++ < 5) {
		oneios_camera_say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	}
	/* A stream given back is not read any more: close the phone's camera when this device's stream was active. */
	for (CFIndex i = 0; streams != NULL && d->streams != NULL && i < CFArrayGetCount(streams); i++) {
		CMBaseObjRef stream = (CMBaseObjRef)CFArrayGetValueAtIndex(streams, i);

		if (CFArrayContainsValue(d->streams, CFRangeMake(0, CFArrayGetCount(d->streams)), stream) &&
		    atomic_load(&stream_of(stream)->running)) {
			(void)stream_stop(stream);
		}
	}
	return 0;
}

static OSStatus
device_invalidate(CMBaseObjRef o)
{
	(void)o;
	return 0;
}

static void
device_finalize(CMBaseObjRef o)
{
	struct device *d = derived_storage(o);

	if (d->streams) {
		CFRelease(d->streams);
	}
	if (d->supported) {
		CFRelease(d->supported);
	}
}

static CFStringRef
device_description(CMBaseObjRef o)
{
	(void)o;
	return CFRetain(CFSTR("<OneiOSCaptureDevice: the Galaxy S24 Ultra's cameras through xnuhost>"));
}

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, { NULL, NULL, NULL }
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL, { NULL, NULL, NULL } };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };

/* Which of the known cameras the kernel has: from its list, or cached across -EBUSY, or the back one. */
static unsigned
cameras_there(const struct camera **out)
{
	static uint32_t cached_mask;
	static bool cached_valid;
	oneios_camera_reader r;
	struct oc_camera list[OC_MAX_CAMERAS];
	unsigned n = 0, have = 0;
	uint32_t mask = 0;
	int e = oneios_camera_reader_open(&r, NULL);

	if (e == 0) {
		have = oneios_camera_reader_cameras(&r, list, OC_MAX_CAMERAS);
		oneios_camera_reader_close(&r);
		for (unsigned k = 0; k < MAX_STREAMS; k++) {
			for (unsigned i = 0; i < have; i++) {
				if (list[i].role == known[k].role) {
					mask |= 1u << k;
				}
			}
		}
		if (mask != 0) {
			pthread_mutex_lock(&lifecycle_lock);
			cached_mask = mask;
			cached_valid = true;
			pthread_mutex_unlock(&lifecycle_lock);
		}
	} else if (e == -EBUSY) {
		/* Another stream holds the single kernel client: reuse the previously discovered camera set. */
		pthread_mutex_lock(&lifecycle_lock);
		if (cached_valid) {
			mask = cached_mask;
		}
		pthread_mutex_unlock(&lifecycle_lock);
	} else {
		oneios_camera_say("the kernel's camera: %s", strerror(-e));
		return 0;
	}
	for (unsigned k = 0; k < MAX_STREAMS; k++) {
		bool listed = mask != 0 ? (mask & (1u << k)) != 0 : known[k].role == ONEIOS_CAMERA_WIDE;

		if (listed) {
			out[n++] = &known[k];
		}
	}
	return n;
}

OSStatus H9ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjRef *out);

__attribute__((visibility("default"))) OSStatus
H9ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjRef *out)
{
	static bool usable;
	static unsigned calls;
	const struct camera *cams[MAX_STREAMS];
	CMBaseObjRef device = NULL, streams[MAX_STREAMS];
	struct device *d;
	unsigned n;

	if (out == NULL) {
		return ERR_PARAM;
	}
	*out = NULL;
	if (calls++ < 3) {
		say_once("device create: options", CFSTR("(the vendor's)"), options);
	}
	if (oneios_camera_off()) {
		return ERR_NOT_AVAILABLE;
	}
	oneios_camera_disable_ane_smartstyle();
	if (!usable) {
		static bool tried;

		if (!tried) {
			tried = true;
			usable = find_functions();
			session_plist = read_plist(ONEIOS_CAMERA_SESSION_PLIST);
			setup_plist = read_plist(ONEIOS_CAMERA_SETUP_PLIST);
			oneios_camera_say("%s: %s; %s: %s", ONEIOS_CAMERA_SESSION_PLIST, session_plist ? "read" : "not read: formats of our own",
			    ONEIOS_CAMERA_SETUP_PLIST, setup_plist ? "read" : "not read: V54's sensor IDs");
		}
		if (!usable) {
			return ERR_UNSUPPORTED;
		}
	}
	if ((n = cameras_there(cams)) == 0) {
		oneios_camera_say("no device: the kernel has no camera for iOS");
		return ERR_NOT_AVAILABLE;
	}
	for (unsigned i = 0; i < n; i++) {
		if ((streams[i] = stream_create(allocator, cams[i])) == NULL) {
			for (unsigned k = 0; k < i; k++) {
				CFRelease(streams[k]);
			}
			return ERR_UNSUPPORTED;
		}
	}
	if (derived_create(allocator, &device_vtable, device_class_id(), &device) != 0 || device == NULL) {
		for (unsigned k = 0; k < n; k++) {
			CFRelease(streams[k]);
		}
		oneios_camera_say("the device cannot be made");
		return ERR_UNSUPPORTED;
	}
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)streams, (CFIndex)n, &kCFTypeArrayCallBacks);
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
	for (unsigned i = 0; i < n; i++) {
		oneios_camera_say("the device made: stream %u %s (%ld formats)", i, cams[i]->name, (long)CFArrayGetCount(stream_of(streams[i])->formats));
		CFRelease(streams[i]);
	}
	*out = device;
	return 0;
}
