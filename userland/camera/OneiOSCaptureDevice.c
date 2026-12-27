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
 * x2 where the device goes; read in the 24A446 and 24C69 caches). No method of CMCapture is replaced.
 *
 * The objects are CoreMedia derived objects. Their layout, read in H16ISP.mediacapture of the 24A446 and 24C69 caches
 * (kH16ISPCaptureDeviceBaseClass, kH16ISPCaptureDeviceClass, kH16ISPCaptureStreamBaseClass, kH16ISPCaptureStreamClass),
 * is the one HakiOS used on iOS 16.5:
 *   base    version 1, storage size, equal, invalidate, finalize, copyDebugDescription, copyProperty, setProperty, ...
 *   device  version 3: ProcessingSessionCreate, RequestStreams, RelinquishStreams, PerformPearlCalibration
 *   stream  version 2: Start, Stop, AddAttachmentsToSampleBuffer
 * The property names are HakiOS's (iOS 16); which of them iOS 27 asks and which it asks that are not answered is
 * written to the log once per name ("ONEIOS CAMERA: ios: ... no answer for ..."): that list is the next step.
 *
 * A frame: the kernel's newest (NV12, at most 1920x1080, BT.601 full range) is turned, cropped to the shape of a buffer of
 * the pool the graph gave each output (VideoOutputConfigurations' BufferPool), scaled into it (oneios_camera_picture.c)
 * and handed to that output's PixelBufferHandler with the host time of its arrival. 420f, 420v and BGRA buffers are
 * filled; others are said once and skipped. The camera is open only between a stream's Start and Stop, and a stream
 * without frames gets black ones (oneios_camera_feed.c).
 *
 * The cameras: what a device of AVCaptureSession.plist needs is a stream with the port type its position and type stand
 * for (README.md, "Which camera is which"); see `known` below. Nothing here is written for one build: the plist, its
 * folder (V54, V68 ...) and the sensors' numbers are read on the guest.
 *
 * NOT RUN in iOS. Built for arm64e-apple-ios27.0, and an earlier state (2026-11-12) run on the Mac against macOS 27's own
 * CMCapture (tests/host-mac.sh: BWFigCaptureDeviceVendor makes our device and the streams answer).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include "OneiOSCamera.h"
#include "oneios_camera_proto.h"
#include "oneios_camera_feed.h"
#include "oneios_camera_picture.h"
#include "oneios_camera_reader.h"

/* ---- CoreMedia's derived objects, as CMCapture 27 lays them out (see the top) ---- */
typedef struct OpaqueCMBaseObject *CMBaseObjRef;
typedef const void *CMBaseClassIDRef;

/*
 * On arm64e every pointer of these records is signed with its own address and a number for its field: CoreMedia and
 * CMCapture authenticate each one before they use it, and a plain C pointer kills the process there. The numbers are
 * those of kH16ISPCaptureDeviceVTable, kH16ISPCaptureStreamVTable and the records they name in the 24C69 cache;
 * CMDerivedObjectCreate and the CMBaseObject calls of its CoreMedia use the same.
 */
#if defined(__arm64e__)
#include <ptrauth.h>
#define SIGNED_CODE(n) __ptrauth(ptrauth_key_asia, 1, n)
#define SIGNED_DATA(n) __ptrauth(ptrauth_key_asda, 1, n)
#else
#define SIGNED_CODE(n)
#define SIGNED_DATA(n)
#endif

struct base_class {
	uint64_t version;
	uint64_t storage_size;
	const void *equal;                      /* NULL here and in H16ISP's: the number of its field was not looked up */
	OSStatus (*SIGNED_CODE(0x3af8) invalidate)(CMBaseObjRef);
	void (*SIGNED_CODE(0x5680) finalize)(CMBaseObjRef);
	const void *copy_debug_description;     /* as equal */
	OSStatus (*SIGNED_CODE(0x9725) copy_property)(CMBaseObjRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*SIGNED_CODE(0x2724) set_property)(CMBaseObjRef, CFStringRef, CFTypeRef);
	const void *notification_barrier;       /* as equal */
	const void *reserved[3];
};
struct device_class {
	uint64_t version;               /* 3 */
	const void *processing_session_create;  /* 0x14b9 */
	OSStatus (*SIGNED_CODE(0x0d64) request_streams)(CMBaseObjRef, CFArrayRef, CFDictionaryRef);
	OSStatus (*SIGNED_CODE(0x8abf) relinquish_streams)(CMBaseObjRef, CFArrayRef, CFDictionaryRef);
	const void *pearl_calibration;          /* 0x7227 */
	const void *reserved[3];
};
struct stream_class {
	uint64_t version;               /* 2 */
	OSStatus (*SIGNED_CODE(0x0d9f) start)(CMBaseObjRef);
	OSStatus (*SIGNED_CODE(0x82f5) stop)(CMBaseObjRef);
	OSStatus (*SIGNED_CODE(0xd980) add_attachments)(CMBaseObjRef, CMSampleBufferRef, CFDictionaryRef);
	const void *reserved[2];
};
struct device_vtable {
	const void *reserved;
	const struct base_class *SIGNED_DATA(0xb911) base;
	const struct device_class *SIGNED_DATA(0xe0cc) derived;
};
struct stream_vtable {
	const void *reserved;
	const struct base_class *SIGNED_DATA(0xb911) base;
	const struct stream_class *SIGNED_DATA(0x49c6) derived;
};

#define ERR_PARAM               (-12780)
#define ERR_UNSUPPORTED         (-12782)
#define ERR_NOT_AVAILABLE       (-12783)

static OSStatus (*derived_create)(CFAllocatorRef, const void *, CMBaseClassIDRef, CMBaseObjRef *);
static void *(*derived_storage)(CMBaseObjRef);
static CMBaseClassIDRef (*device_class_id)(void);
static CMBaseClassIDRef (*stream_class_id)(void);
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */
static CFStringRef md_port;             /* kFigCaptureStreamMetadata_PortType */

/* CMCapture's OriginalPresentationTimeStamp: the time the sensor gave the frame. */
static void
put_frame_time(CFMutableDictionaryRef m, CMTime time)
{
	CFDictionaryRef t = CMTimeCopyAsDictionary(time, NULL);

	if (t != NULL) {
		CFDictionarySetValue(m, CFSTR("OriginalPresentationTimeStamp"), t);
		CFRelease(t);
	}
}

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
	md_attachment = symbol_string("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_port = symbol_string("kFigCaptureStreamMetadata_PortType");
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
			CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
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
	{ "PortType", "String", "ReadOnly" }, { "ModuleInfo", "Collection", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" },
	{ "ModelID", "String", "ReadOnly" }, { "LocalizedName", "String", "ReadOnly" }, { "Manufacturer", "String", "ReadOnly" },
	{ "WhiteBalanceGain", "Collection", "ReadOnly" },
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" }, { "TorchLevel", "Number", "ReadWrite" },
	 { "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "Number", "ReadWrite" },
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "ImagerUnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "LockAFNow", "Boolean", "WriteOnly" }, { "AFWindowParams", "Collection", "ReadWrite" },
	{ "AutoFocusMode", "Number", "ReadWrite" }, { "FaceDetectionConfiguration", "Collection", "ReadWrite" },
	/* the photograph's raw side: BWFigVideoCaptureDevice asks for the pool's shape before the graph is made. The still
	 * graph sets SceneClassifierVersion with requireSupported (OneiOS upstream 84a5e313, 23899595). */
	{ "SensorRawOutputBufferPoolRequirements", "Collection", "ReadOnly" },
	{ "ActiveNondisruptiveSwitchingFormatsSensorRawOutputBufferPoolRequirements", "Collection", "ReadOnly" },
	{ "SensorRawOutputBufferPool", "Collection", "ReadWrite" }, { "SensorRawOutputBufferPools", "Collection", "ReadWrite" },
	{ "SensorRawOutputRetainedBufferCount", "Number", "ReadWrite" }, { "SensorRawOutputRetainedBufferCounts", "Collection", "ReadWrite" },
	{ "MaximumFrameRateForSensorRawOutputBufferPoolRequirements", "Number", "ReadWrite" },
	{ "SceneClassifierVersion", "Number", "ReadWrite" }, { "GeometricDistortionCorrectedRects", "Collection", "ReadOnly" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "SupportedISPProcessionSessionTypes", "Collection", "ReadOnly" },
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
/* The raw pictures a stream says it has: the still graph's consumer takes only bxc8 or bvc8, which is what Apple's own
 * H16ISP hands out (OneiOS upstream 5f190277). No raw picture is ever made here. */
#define PF_SENSOR_RAW PF_BVC8
#define MAX_STREAMS 3
#define MAX_INTEGRATION_US (1000000 / 15)
#define OUTPUTS 4
#define HELD 3                  /* pictures kept after they are given, so the pool hands out others (HakiOS) */
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage", "IntermediateTap" };

struct camera {
	uint32_t role;                  /* the phone's: ONEIOS_CAMERA_WIDE, ONEIOS_CAMERA_FRONT */
	const char *name;               /* for the log and NonLocalizedName */
	const char *unique_id;
	const char *port;               /* the port type CMCapture looks the stream up by */
	const char *devices[4];         /* the plist's devices on this port: the uniqueName, or its start with a '*' */
	unsigned guest_turn;            /* clockwise: how iOS turns this port's pictures with the phone upright */
	double focal_length, f_number, pixel_size;
};

/*
 * The back camera, and the phone's front camera as each front camera an iPhone may have. CMCapture's
 * _BWCaptureDevicePositionAndDeviceTypeToPortType (24C69) gives every front device that is not infrared one of three
 * ports: the outer one of a foldable and any "Front Ultra Wide Camera" (types 7, 11, 18, 19, 23, 25) is
 * PortTypeFrontSuperWide, the inner one of a foldable (22, 24, 28) PortTypeRenoFrontSuperWide, a plain "Front Camera" (2)
 * PortTypeFront. A camera is made when the plist has a device for it.
 */
static const struct camera known[] = {
	{ ONEIOS_CAMERA_WIDE, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", "PortTypeBack",
	  { "Back Camera" }, 90, 6.3, 1.7, 1.0 },
	{ ONEIOS_CAMERA_FRONT, "Outer Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:11", "PortTypeFrontSuperWide",
	  { "Outer *", "Front Ultra Wide *" }, 270, 3.3, 2.2, 1.0 },
	{ ONEIOS_CAMERA_FRONT, "Inner Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:10", "PortTypeRenoFrontSuperWide",
	  { "Inner *", "Reno Front *" }, 0, 3.3, 2.2, 1.0 },
	{ ONEIOS_CAMERA_FRONT, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", "PortTypeFront",
	  { "Front Camera" }, 270, 3.3, 2.2, 1.0 },
};
#define KNOWN (sizeof(known) / sizeof(known[0]))
#define KNOWN_WIDE_FRONT 1      /* with it, the plain front camera's devices are made of it, not of a port of their own */
#define KNOWN_PLAIN_FRONT 3

#ifndef ONEIOS_CAMERA_SESSION_FOLDER
#define ONEIOS_CAMERA_SESSION_FOLDER "/System/Library/PrivateFrameworks/CMCapture.framework"
#endif

static CFPropertyListRef session_plist, setup_plist;
static char session_folder[160];        /* .../CMCapture.framework/V68: this iPhone's */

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

static CFTypeRef
dict_get(CFTypeRef d, CFStringRef key, CFTypeID type)
{
	CFTypeRef v = d != NULL && CFGetTypeID(d) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(d, key) : NULL;

	return v != NULL && CFGetTypeID(v) == type ? v : NULL;
}

/* This iPhone's plists: CMCapture.framework has one folder V<number> with an AVCaptureSession.plist on a device. */
static void
find_plists(void)
{
	char path[220];

	for (int v = 1; v < 200 && session_plist == NULL; v++) {
		snprintf(session_folder, sizeof(session_folder), "%s/V%d", ONEIOS_CAMERA_SESSION_FOLDER, v);
		snprintf(path, sizeof(path), "%s/AVCaptureSession.plist", session_folder);
		session_plist = read_plist(path);
	}
	if (session_plist == NULL) {
		oneios_camera_say("%s/V*/AVCaptureSession.plist: not read", ONEIOS_CAMERA_SESSION_FOLDER);
		return;
	}
	snprintf(path, sizeof(path), "%s/CameraSetup.plist", session_folder);
	setup_plist = read_plist(path);
	oneios_camera_say("%s: AVCaptureSession.plist read, CameraSetup.plist %s", session_folder, setup_plist ? "read" : "not there");
}

static bool
device_is(CFStringRef name, const struct camera *c)
{
	char text[96] = "";

	if (name == NULL || !CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8)) {
		return false;
	}
	for (int i = 0; i < 4 && c->devices[i] != NULL; i++) {
		size_t n = strlen(c->devices[i]);

		if (c->devices[i][n - 1] == '*' ? strncmp(text, c->devices[i], n - 1) == 0 : strcmp(text, c->devices[i]) == 0) {
			return true;
		}
	}
	return false;
}

static CFArrayRef
plist_devices(void)
{
	return dict_get(session_plist, CFSTR("AVCaptureDevices"), CFArrayGetTypeID());
}

static bool
plist_has(const struct camera *c)
{
	CFArrayRef devices = plist_devices();

	for (CFIndex i = 0; devices != NULL && i < CFArrayGetCount(devices); i++) {
		if (device_is(dict_get(CFArrayGetValueAtIndex(devices, i), CFSTR("uniqueName"), CFStringGetTypeID()), c)) {
			return true;
		}
	}
	return false;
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

/*
 * The two scalers, which feed the preview and the video. An ultra wide front camera has "geometricDistortionCorrection" in
 * its plist: CMCapture then takes only a scaler that corrects the lens (-[BWMultiStreamCameraSourceNode
 * _isVideoCaptureOutputSupportedByOutputID:]), finds none and ends the graph with -12780 (24C69). The phone's own camera
 * has corrected its pictures before they come here.
 */
static CFDictionaryRef
scaler_output_info(int width, int height)
{
	CFMutableDictionaryRef o = (CFMutableDictionaryRef)output_info(width, height);

	put(o, "GeometricDistortionCorrectionSupported", CFRetain(kCFBooleanTrue));
	return o;
}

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

/*
 * Not the crops: they belong to the plist's entry, not to the sensor. CMCapture finds an entry's stream format by the sensor's
 * and the front-end scaler's size, the rate and the binning only, so "Video-FES-30" can find "Video-16x10-FES-30"; with that
 * one's crop in it a device format is larger than its stream and is left out ("csu_validateDeviceFormatAgainstStreamFormat").
 * The iPhone Duo's front cameras lost 1080p30-16x9 so, the default: activeFormat was nil and Camera ended when it changed to
 * them (24C69).
 */
static void
copy_entry(const void *key, const void *value, void *context)
{
	static const CFStringRef crops[] = { CFSTR("SensorCropWidth"), CFSTR("SensorCropHeight"), CFSTR("CropWidthForFES"),
	    CFSTR("CropHeightForFES"), CFSTR("FESInputCropWidth"), CFSTR("FESInputCropHeight") };

	for (size_t i = 0; i < sizeof(crops) / sizeof(crops[0]); i++) {
		if (CFEqual(key, crops[i])) {
			return;
		}
	}
	CFDictionarySetValue(context, key, value);
}

/* One stream format: the plist's entry (all its keys but the crops), with the keys a stream's own format carries. */
static CFDictionaryRef
format(CFStringRef name, CFDictionaryRef entry)
{
	CFMutableDictionaryRef f = new_dict(), outputs = new_dict();
	int w = (int)number_of(entry ? CFDictionaryGetValue(entry, CFSTR("SensorWidth")) : NULL, 1920);
	int h = (int)number_of(entry ? CFDictionaryGetValue(entry, CFSTR("SensorHeight")) : NULL, 1080);
	double fps = number_of(entry ? CFDictionaryGetValue(entry, CFSTR("MaxFrameRate")) : NULL, 30);
	int fes_w = (int)number_of(entry ? CFDictionaryGetValue(entry, CFSTR("FESWidth")) : NULL, 0);
	int fes_h = (int)number_of(entry ? CFDictionaryGetValue(entry, CFSTR("FESHeight")) : NULL, 0);
	bool fes = number_of(entry ? CFDictionaryGetValue(entry, CFSTR("FES")) : NULL, 0) != 0;
	bool hdr = number_of(entry ? CFDictionaryGetValue(entry, CFSTR("HDR")) : NULL, 0) != 0;
	bool signs = number_of(entry ? CFDictionaryGetValue(entry, CFSTR("SecureSigningFaceIDSupported")) : NULL, 0) != 0;
	bool binned = number_of(entry ? CFDictionaryGetValue(entry, CFSTR("Binned")) : NULL, 0) != 0;
	CMVideoFormatDescriptionRef fd = NULL;

	if (entry != NULL) {
		CFDictionaryApplyFunction(entry, copy_entry, f);
	}
	if (name != NULL) {
		CFDictionarySetValue(f, CFSTR("FormatName"), name);
	}
	if (CMVideoFormatDescriptionCreate(NULL, PF_420F, w, h, NULL, &fd) == 0 && fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	put(f, "VideoMinFrameRate", number_f(2));
	put(f, "VideoMaxFrameRate", number_f(fps));
	/*
	 * What CMCapture's _csu_resolveFormatIndexForNamedStreamFormat compares with the plist's entry under another name
	 * (24C69): the front-end scaler's output, the sensor's HDR mode, a signing sensor, and a binning factor of the short
	 * integration frame that the entry leaves out (then the format's own binning).
	 */
	put(f, "FrontEndScalerOutputWidth", number_i(!fes ? 0 : fes_w > 0 ? fes_w : w));
	put(f, "FrontEndScalerOutputHeight", number_i(!fes ? 0 : fes_h > 0 ? fes_h : h));
	put(f, "SensorHDRMode", number_i(hdr ? 1 : 0));
	put(f, "SensorSigningEnabled", CFRetain(signs ? kCFBooleanTrue : kCFBooleanFalse));
	if (entry != NULL && CFDictionaryGetValue(entry, CFSTR("SIFRBinningFactor")) == NULL) {
		put(f, "SIFRBinningFactor", number_i(binned ? 2 : 1));
	}
	put(f, "VideoIsBinned", CFRetain(binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(78));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(MAX_INTEGRATION_US));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(w));
	put(f, "VideoMaxHeight", number_i(h));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(w));
	put(f, "SensorHeight", number_i(h));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));
	put(outputs, "PrimaryScaler", scaler_output_info(w / 2, h / 2));
	put(outputs, "SecondaryScaler", scaler_output_info(w / 2, h / 2));
	put(outputs, "StillImage", output_info(w, h));
	/* Every output the camera source node looks for in a format; one that is not listed ends the graph with -12780 and
	 * no message (BWMultiStreamCameraSourceNode _updateOutputRequirements; OneiOS upstream e42fe6fd). */
	put(outputs, "IntermediateTap", output_info(w / 2, h / 2));
	put(outputs, "StillImageIntermediateTap", output_info(w, h));
	put(outputs, "StillImageRaw", raw_output_info(w, h));
	put(outputs, "Raw", raw_output_info(w, h));
	put(outputs, "StillImageQuadra", raw_output_info(w, h));
	put(outputs, "HueMap", huemap_output_info(w / 2, h / 2));
	put(outputs, "FrontEndPyramidScale0", output_info(w / 2, h / 2));
	put(outputs, "FrontEndPyramidScale1", output_info(w / 2, h / 2));
	put(outputs, "SecureSurfaces", output_info(w / 2, h / 2));
	put(outputs, "Depth", output_info(w / 2, h / 2));
	put(outputs, "Metadata", metadata_output_info());
	put(f, "SensorRawPixelFormat", number_i((int64_t)PF_SENSOR_RAW));
	put(f, "SupportedOutputs", outputs);
	return f;
}

static CFComparisonResult
compare_names(const void *a, const void *b, void *context)
{
	(void)context;
	return CFStringCompare(a, b, 0);
}

static void
formats_add(CFMutableArrayRef out, CFDictionaryRef list)
{
	CFIndex n = CFDictionaryGetCount(list);
	const void **keys = calloc((size_t)n + 1, sizeof(void *));
	CFMutableArrayRef names = CFArrayCreateMutable(NULL, n, &kCFTypeArrayCallBacks);

	CFDictionaryGetKeysAndValues(list, keys, NULL);
	for (CFIndex i = 0; i < n; i++) {
		CFArrayAppendValue(names, keys[i]);
	}
	CFArraySortValues(names, CFRangeMake(0, n), compare_names, NULL);
	for (CFIndex i = 0; i < n; i++) {
		CFStringRef name = CFArrayGetValueAtIndex(names, i);
		CFDictionaryRef entry = dict_get(list, name, CFDictionaryGetTypeID()), f;

		if (entry != NULL) {
			f = format(name, entry);
			if (!CFArrayContainsValue(out, CFRangeMake(0, CFArrayGetCount(out)), f)) {
				CFArrayAppendValue(out, f);
			}
			CFRelease(f);
		}
	}
	CFRelease(names);
	free(keys);
}

/* A device's own stream formats, then those of the files it is based on ("deviceInfoBase", beside the session plist). */
static void
formats_of_device(CFMutableArrayRef out, CFDictionaryRef device)
{
	CFDictionaryRef list = dict_get(dict_get(device, CFSTR("MultiStream"), CFDictionaryGetTypeID()), CFSTR("FigCaptureStreamFormats"),
	    CFDictionaryGetTypeID());
	CFStringRef base = dict_get(device, CFSTR("deviceInfoBase"), CFStringGetTypeID());
	CFPropertyListRef held = NULL;

	if (list != NULL) {
		formats_add(out, list);
	}
	for (int depth = 0; base != NULL && depth < 4; depth++) {
		char name[96], path[280];
		CFPropertyListRef file = NULL;

		if (CFStringGetCString(base, name, sizeof(name), kCFStringEncodingUTF8) && strchr(name, '/') == NULL) {
			snprintf(path, sizeof(path), "%s/%s", session_folder, name);
			file = read_plist(path);
		}
		if (held != NULL) {
			CFRelease(held);
		}
		held = file;
		list = dict_get(dict_get(file, CFSTR("MultiStream"), CFDictionaryGetTypeID()), CFSTR("FigCaptureStreamFormats"),
		    CFDictionaryGetTypeID());
		if (list != NULL) {
			formats_add(out, list);
		}
		base = dict_get(file, CFSTR("deviceInfoBase"), CFStringGetTypeID());
	}
	if (held != NULL) {
		CFRelease(held);
	}
}

/* The stream's formats: one for each stream format of the plist's devices on this port (so that every AVCaptureDevice
 * format of theirs resolves to one); without the plist, 1920x1080 at 30. */
static CFArrayRef
formats_for(const struct camera *c)
{
	CFMutableArrayRef out = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	CFArrayRef devices = plist_devices();

	for (CFIndex i = 0; devices != NULL && i < CFArrayGetCount(devices); i++) {
		CFDictionaryRef d = CFArrayGetValueAtIndex(devices, i);
		CFStringRef name = dict_get(d, CFSTR("uniqueName"), CFStringGetTypeID());

		if (device_is(name, c) || (c == &known[KNOWN_WIDE_FRONT] && device_is(name, &known[KNOWN_PLAIN_FRONT]))) {
			formats_of_device(out, d);
		}
	}
	if (CFArrayGetCount(out) == 0) {
		CFDictionaryRef f = format(NULL, NULL);

		CFArrayAppendValue(out, f);
		CFRelease(f);
	}
	return out;
}

/* { sensorID: the number of the sensor this iPhone's tuning is for }: CMCapture asks every stream and picks its tuning by it
 * ("0x%04x" in CameraSetup.plist's TuningParameters.DefaultSensorIDs). 0 without the plist. */
static CFDictionaryRef
module_info(const struct camera *c)
{
	CFMutableDictionaryRef d = new_dict();
	CFStringRef port = CFStringCreateWithCString(NULL, c->port, kCFStringEncodingUTF8);
	CFStringRef id = dict_get(dict_get(dict_get(setup_plist, CFSTR("TuningParameters"), CFDictionaryGetTypeID()),
	    CFSTR("DefaultSensorIDs"), CFDictionaryGetTypeID()), port, CFStringGetTypeID());
	char text[24] = "0";

	if (id != NULL) {
		CFStringGetCString(id, text, sizeof(text), kCFStringEncodingUTF8);
	}
	put(d, "sensorID", number_i(strtol(text, NULL, 0)));
	/*
	 * The lens parts CMCapture looks the lens' numbers up by (FigMotionProcessingUtilities.c, 24C69): all three must be
	 * there or the back camera's stream is not made (-12783). V68's table says 0 for each, which matches any number.
	 * A focus part and an actuator lead to the table's LensCoefficients, which the back camera has; without a focus part
	 * LensCoefficient is read, which the front ones have.
	 */
	put(d, "ModuleLensID", number_i(1));
	put(d, "ModuleActuatorID", number_i(1));
	put(d, "ModuleIntegratorID", number_i(1));
	put(d, "ModuleFocusID", number_i(c->role == ONEIOS_CAMERA_WIDE ? 1 : 0));
	put(d, "ModuleIRFilterID", number_i(0));
	CFRelease(port);
	return d;
}

/* ---- the stream ---- */
typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

struct output {
	const char *name;
	CFDictionaryRef config;         /* from VideoOutputConfigurations */
	bool enabled;
	void *handler;                  /* a block ^(CVPixelBufferRef, CMTime) */
	uint64_t delivered, refused;
	bool said_pool, said_format, said_limit;
	CVPixelBufferPoolRef own_pool;  /* StillImage, when the configuration brings none */
	CVPixelBufferRef held[HELD];
	unsigned held_next;
};

struct stream {
	const struct camera *camera;
	CFStringRef port;
	CFArrayRef formats;
	CFDictionaryRef supported, module, colour_info;
	int format_index;
	double min_fps, max_fps, zoom;
	unsigned unasked;               /* frames seen while a Metadata handler had no wish */
	CFMutableDictionaryRef extra_configs, extra_enabled, extra_handlers;   /* what the graph sets for outputs with no pictures of ours */
	CFTypeRef raw_pool, raw_pools, raw_retained_counts;                     /* SensorRawOutput...: kept as set */
	int64_t raw_retained_count, scene_classifier_version;
	double raw_pool_max_fps;
	unsigned stills_wanted;
	struct output out[OUTPUTS];
	pthread_mutex_t lock;
	bool black;                     /* the last picture was a black one */
	bool whole;                     /* all of the camera's picture, see format_is_for_faces() */
};

static struct stream *
stream_of(CMBaseObjRef o)
{
	return derived_storage(o);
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

static void
let_go(struct output *out)
{
	for (unsigned i = 0; i < HELD; i++) {
		if (out->held[i] != NULL) {
			CVPixelBufferRelease(out->held[i]);
			out->held[i] = NULL;
		}
	}
}

static void
copy_dict_entry(const void *key, const void *value, void *context)
{
	CFDictionarySetValue((CFMutableDictionaryRef)context, key, value);
}

static bool
same_entry(CFDictionaryRef a, CFDictionaryRef b, CFStringRef key)
{
	CFTypeRef x = CFDictionaryGetValue(a, key), y = CFDictionaryGetValue(b, key);

	return y == NULL || (x != NULL && CFEqual(x, y));
}

/*
 * One output's configuration, with s->lock held. iOS gives it in parts: the size and format in one dictionary, the
 * graph's pool in another, so a part is laid over what is there. A pool of another size or format is not kept.
 */
static void
take_config(struct output *out, CFTypeRef value)
{
	CFDictionaryRef old = out->config;

	let_go(out);
	if (out->own_pool != NULL) {
		CVPixelBufferPoolRelease(out->own_pool);
		out->own_pool = NULL;
	}
	out->said_pool = out->said_limit = false;
	out->config = NULL;
	if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
		CFMutableDictionaryRef merged = old != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, old) : new_dict();

		if (old != NULL && (!same_entry(old, value, CFSTR("Width")) || !same_entry(old, value, CFSTR("Height")) ||
		    !same_entry(old, value, CFSTR("PixelFormat")))) {
			CFDictionaryRemoveValue(merged, CFSTR("BufferPool"));
		}
		CFDictionaryApplyFunction(value, copy_dict_entry, merged);
		out->config = merged;
	}
	if (old != NULL) {
		CFRelease(old);
	}
}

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

/* The colour each output's pictures are expected in, learned from the source node (OneiOSCamera.c). */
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

static CFDictionaryRef
learned_colour_copy(void)
{
	CFDictionaryRef d;

	pthread_mutex_lock(&colour_lock);
	d = learned_colour != NULL ? CFDictionaryCreateCopy(NULL, learned_colour) : NULL;
	pthread_mutex_unlock(&colour_lock);
	return d != NULL ? d : new_dict();
}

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

/* Keeps `value` (NULL: none) in place of what *kept holds. */
static void
keep(CFTypeRef *kept, CFTypeRef value)
{
	if (value != NULL) {
		CFRetain(value);
	}
	if (*kept != NULL) {
		CFRelease(*kept);
	}
	*kept = value;
}

/* What CGRectCreateDictionaryRepresentation gives for (0, 0, width, height). */
static CFDictionaryRef
whole_rect(double width, double height)
{
	CFMutableDictionaryRef r = new_dict();

	put(r, "X", number_f(0));
	put(r, "Y", number_f(0));
	put(r, "Width", number_f(width));
	put(r, "Height", number_f(height));
	return r;
}

/*
 * { output: the part of its picture that has pixels after the lens' correction }, as Apple's H16ISP answers it: the primary
 * scaler and the still picture, in the output's pixels. The phone's camera corrected its picture before it came here, so all of
 * it. CMCapture (24C69) asks once for each format whose scaler corrects the lens, and on an error it empties the camera's whole
 * table of formats: no front camera format was left, activeFormat was nil and Camera ended. Called with the stream's lock held.
 */
static CFDictionaryRef
corrected_rects(struct stream *s)
{
	static const char *const names[] = { "PrimaryScaler", "StillImage" };
	CFMutableDictionaryRef d = new_dict();
	CFDictionaryRef f = CFArrayGetValueAtIndex(s->formats, s->format_index);
	CFDictionaryRef outputs = dict_get(f, CFSTR("SupportedOutputs"), CFDictionaryGetTypeID());

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		CFStringRef name = CFStringCreateWithCString(NULL, names[i], kCFStringEncodingUTF8);
		CFDictionaryRef info = dict_get(outputs, name, CFDictionaryGetTypeID());
		CFDictionaryRef config = s->out[output_index(name)].config;
		double w = number_of(info != NULL ? CFDictionaryGetValue(info, CFSTR("NativeWidth")) : NULL, 1920);
		double h = number_of(info != NULL ? CFDictionaryGetValue(info, CFSTR("NativeHeight")) : NULL, 1080);

		if (config != NULL) {
			w = number_of(CFDictionaryGetValue(config, CFSTR("Width")), w);
			h = number_of(CFDictionaryGetValue(config, CFSTR("Height")), h);
		}
		put(d, names[i], whole_rect(w, h));
		CFRelease(name);
	}
	return d;
}

static OSStatus
stream_copy_property(CMBaseObjRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Apple Inc."));
	} else if (key_is(key, "ModuleInfo")) {
		value = CFRetain(s->module);
	} else if (key_is(key, "AEMaxGain")) {
		value = number_f(64);
	} else if (key_is(key, "AEMinGain")) {
		value = number_f(1);
	} else if (key_is(key, "MaxIntegrationTime")) {
		value = number_i(MAX_INTEGRATION_US);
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
	} else if (key_is(key, "TorchLevel") || key_is(key, "ExposureBias")) {
		value = number_f(0);
	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/* Read back by the graph while it builds (HakiOS: a failed read tears the graph down). */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = new_dict();

		pthread_mutex_lock(&s->lock);
		CFDictionaryApplyFunction(configs ? s->extra_configs : s->extra_enabled, copy_dict_entry, d);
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
	} else if (key_is(key, "GeometricDistortionCorrectedRects")) {
		pthread_mutex_lock(&s->lock);
		value = corrected_rects(s);
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		value = s->colour_info != NULL ? CFRetain(s->colour_info) : node_colour_info(s);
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
	} else if (key_is(key, "ColorSpace") || key_is(key, "DeviceOrientation") || key_is(key, "FlashMode")) {
		value = number_i(0);
	} else if (key_is(key, "HasAutoFocusPositionSensor") || key_is(key, "DeferAdditionOfAttachments")) {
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
	} else if (key_is(key, "FaceDetectionConfiguration")) {
		value = new_dict();
	} else if (key_is(key, "WhiteBalanceGain")) {
		/* integers with 12 fraction bits: 1 each, the phone's picture comes white-balanced */
		CFMutableDictionaryRef g = new_dict();

		put(g, "RedGain", number_i(1 << 12));
		put(g, "GreenGain", number_i(1 << 12));
		put(g, "BlueGain", number_i(1 << 12));
		value = g;
	} else {
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

/* What the graph sets for "Metadata", once for each stream and each answer to "are objects wanted". */
static void
say_metadata(struct stream *s, CFStringRef key, CFTypeRef value)
{
	bool dict = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID();
	CFTypeRef wish = dict ? CFDictionaryGetValue(value, CFSTR("Metadata_SecureObjectDetectionEnabled")) : NULL;
	char what[96];

	snprintf(what, sizeof(what), "stream %s: Metadata (%ld keys, objects %s, value %d) in", s->camera->name,
	    dict ? (long)CFDictionaryGetCount(value) : -1L, wish == NULL ? "not named" : number_of(wish, 0) != 0 ? "wanted" : "not wanted",
	    dict ? -1 : (int)number_of(value, -1));
	say_once(what, key, NULL);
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

			if (key_is(keys[i], "Metadata")) {
				say_metadata(s, key, values[i]);
			}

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
				take_config(out, values[i]);
			} else if (enabled) {
				out->enabled = number_of(values[i], 1) != 0;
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
	{
		struct {
			const char *name;
			CFTypeRef *kept;
		} raw[] = { { "SensorRawOutputBufferPool", &s->raw_pool }, { "SensorRawOutputBufferPools", &s->raw_pools },
			{ "SensorRawOutputRetainedBufferCounts", &s->raw_retained_counts } };

		for (size_t i = 0; i < sizeof(raw) / sizeof(raw[0]); i++) {
			if (key_is(key, raw[i].name)) {
				pthread_mutex_lock(&s->lock);
				keep(raw[i].kept, value);
				pthread_mutex_unlock(&s->lock);
				return 0;
			}
		}
	}
	if (key_is(key, "SensorRawOutputRetainedBufferCount") || key_is(key, "SceneClassifierVersion")) {
		*(key_is(key, "SceneClassifierVersion") ? &s->scene_classifier_version : &s->raw_retained_count) = (int64_t)number_of(value, 0);
		return 0;
	}
	if (key_is(key, "MaximumFrameRateForSensorRawOutputBufferPoolRequirements")) {
		s->raw_pool_max_fps = number_of(value, s->max_fps);
		return 0;
	}
	say_once("stream: set (taken, not used)", key, value);
	return 0;
}

/* ---- the frames ---- */
static CVPixelBufferPoolRef
own_still_pool(struct output *out)
{
	int width = (int)number_of(CFDictionaryGetValue(out->config, CFSTR("Width")), 0);
	int height = (int)number_of(CFDictionaryGetValue(out->config, CFSTR("Height")), 0);
	int64_t pf = (int64_t)number_of(CFDictionaryGetValue(out->config, CFSTR("PixelFormat")), PF_420F);
	CFMutableDictionaryRef pool, buffers, surface;

	if (out->own_pool != NULL || width <= 0 || height <= 0) {
		return out->own_pool;
	}
	pool = new_dict();
	buffers = new_dict();
	surface = new_dict();
	CFDictionarySetValue(buffers, kCVPixelBufferIOSurfacePropertiesKey, surface);
	put(buffers, "Width", number_i(width));
	put(buffers, "Height", number_i(height));
	put(buffers, "PixelFormatType", number_i((int)pf));
	put(buffers, "BytesPerRowAlignment", number_i(64));
	put(pool, "MinimumBufferCount", number_i(HELD));
	if (CVPixelBufferPoolCreate(NULL, pool, buffers, &out->own_pool) != kCVReturnSuccess) {
		out->own_pool = NULL;
	}
	CFRelease(surface);
	CFRelease(buffers);
	CFRelease(pool);
	return out->own_pool;
}

/*
 * A buffer of the graph's pool, or none when all the pool was made for are in use: the frame is dropped then. The pool
 * itself never refuses (iOS's own nodes give the limit with each request), and without the limit a graph slower than
 * the camera queued every frame: 42 s behind and 1.8 GB on 2026-12-24.
 */
static CVPixelBufferRef
output_buffer(struct output *out)
{
	CFTypeRef value = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;
	bool ours = value == NULL || CFGetTypeID(value) != CVPixelBufferPoolGetTypeID();
	CVPixelBufferPoolRef pool = !ours ? (CVPixelBufferPoolRef)value :
	    out->config != NULL && strcmp(out->name, "StillImage") == 0 ? own_still_pool(out) : NULL;
	CVPixelBufferRef pb = NULL;
	CFDictionaryRef attributes;
	CFMutableDictionaryRef aux;
	int limit;

	if (ours && !out->said_pool) {
		out->said_pool = true;
		oneios_camera_say("%s: no pool of the graph's in the configuration: %s", out->name,
		    pool != NULL ? "one of ours" : "no pictures");
		if (out->config != NULL) {
			oneios_camera_say("%s: asked for %dx%d, format 0x%x, %d entries", out->name,
			    (int)number_of(CFDictionaryGetValue(out->config, CFSTR("Width")), 0),
			    (int)number_of(CFDictionaryGetValue(out->config, CFSTR("Height")), 0),
			    (unsigned)number_of(CFDictionaryGetValue(out->config, CFSTR("PixelFormat")), 0),
			    (int)CFDictionaryGetCount(out->config));
		}
	}
	if (pool == NULL) {
		return NULL;
	}
	attributes = CVPixelBufferPoolGetAttributes(pool);
	limit = (int)number_of(attributes != NULL ? CFDictionaryGetValue(attributes, kCVPixelBufferPoolMinimumBufferCountKey) : NULL, 0);
	if (!out->said_limit) {
		out->said_limit = true;
		oneios_camera_say("%s: the pool is made for %d buffers%s", out->name, limit, limit > 0 ? "" : ": 16 taken");
	}
	limit = limit > 0 ? limit : 16;
	aux = new_dict();
	CFTypeRef most = number_i(limit);
	CFDictionarySetValue(aux, kCVPixelBufferPoolAllocationThresholdKey, most);
	CFRelease(most);
	for (unsigned i = 0; CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, pool, aux, &pb) != kCVReturnSuccess; i++) {
		unsigned oldest = (out->held_next + i) % HELD;

		pb = NULL;
		if (i >= HELD) {
			break;
		}
		if (out->held[oldest] != NULL) {
			CVPixelBufferRelease(out->held[oldest]);
			out->held[oldest] = NULL;
		}
	}
	CFRelease(aux);
	if (pb == NULL && out->refused++ % 300 == 0) {
		oneios_camera_say("%s: all %d buffers of the pool in use: frame dropped (%llu so far)", out->name, limit,
		    (unsigned long long)out->refused);
	}
	return pb;
}

/*
 * One picture into one output's buffer and to its handler. The feed calls for one stream at a time. False: there was no
 * buffer or nobody to take it, so a photograph asked for is still owed. A format not filled here is true: no later
 * picture would do better.
 */
static bool
deliver(struct stream *s, struct output *out, const struct oneios_camera_frame *f, const uint8_t *picture, unsigned turn)
{
	CVPixelBufferRef pb;
	pixel_buffer_handler handler;
	uint32_t pf, width, height;
	double zoom;
	int e = -EINVAL;

	pthread_mutex_lock(&s->lock);
	handler = out->handler != NULL && out->config != NULL ? (pixel_buffer_handler)CFRetain(out->handler) : NULL;
	pb = handler != NULL ? output_buffer(out) : NULL;
	zoom = s->zoom <= 1 && s->whole ? 0 : s->zoom;
	pthread_mutex_unlock(&s->lock);
	if (pb == NULL) {
		if (handler != NULL) {
			CFRelease((CFTypeRef)handler);
		}
		return false;
	}
	pf = CVPixelBufferGetPixelFormatType(pb);
	width = (uint32_t)CVPixelBufferGetWidth(pb);
	height = (uint32_t)CVPixelBufferGetHeight(pb);
	if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
		if ((pf == PF_420F || pf == PF_420V) && CVPixelBufferGetPlaneCount(pb) == 2) {
			e = oneios_camera_fill_nv12(f, picture, turn, zoom, CVPixelBufferGetBaseAddressOfPlane(pb, 0),
			    CVPixelBufferGetBytesPerRowOfPlane(pb, 0), CVPixelBufferGetBaseAddressOfPlane(pb, 1),
			    CVPixelBufferGetBytesPerRowOfPlane(pb, 1), width, height, pf == PF_420V);
		} else if ((pf == PF_X420 || pf == PF_X422 || pf == PF_XF20 || pf == PF_XF22) && CVPixelBufferGetPlaneCount(pb) == 2) {
			e = oneios_camera_fill_10bit(f, picture, turn, zoom, CVPixelBufferGetBaseAddressOfPlane(pb, 0),
			    CVPixelBufferGetBytesPerRowOfPlane(pb, 0), CVPixelBufferGetBaseAddressOfPlane(pb, 1),
			    CVPixelBufferGetBytesPerRowOfPlane(pb, 1), width, height, pf == PF_X420 || pf == PF_X422, pf == PF_X422 || pf == PF_XF22);
		} else if (pf == PF_BGRA) {
			e = oneios_camera_fill_bgra(f, picture, turn, zoom, CVPixelBufferGetBaseAddress(pb), CVPixelBufferGetBytesPerRow(pb),
			    width, height);
		}
		CVPixelBufferUnlockBaseAddress(pb, 0);
	}
	if (e != 0) {
		if (!out->said_format) {
			out->said_format = true;
			oneios_camera_say("%s: %ux%u '%c%c%c%c' buffers are not filled here", out->name, width, height, (char)(pf >> 24),
			    (char)(pf >> 16), (char)(pf >> 8), (char)pf);
		}
		CVPixelBufferRelease(pb);
		CFRelease((CFTypeRef)handler);
		return true;
	}
	if (!tag_learned_colour(pb, out->name)) {
		CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
		CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
		CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
	}
	if (md_attachment != NULL) {
		CFMutableDictionaryRef m = new_dict();

		if (md_port != NULL) {
			CFDictionarySetValue(m, md_port, s->port);
		}
		/*
		 * BWTemporalFilterNode (24C69, renderSampleBuffer:forInput:) drops a frame whose metadata has no
		 * OriginalPresentationTimeStamp, so its output never goes live. The node itself is left out of the graph
		 * (oneios_camera_disable_temporal_filter); the time stays, every frame of Apple's has it.
		 */
		put_frame_time(m, CMClockMakeHostTimeFromSystemUnits(f->time));
		CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
		CFRelease(m);
	}
	handler(pb, CMClockMakeHostTimeFromSystemUnits(f->time));
	CFRelease((CFTypeRef)handler);
	if (strcmp(out->name, "StillImage") != 0) {
		pthread_mutex_lock(&s->lock);
		if (out->held[out->held_next] != NULL) {
			CVPixelBufferRelease(out->held[out->held_next]);
		}
		out->held[out->held_next] = pb;
		out->held_next = (out->held_next + 1) % HELD;
		pthread_mutex_unlock(&s->lock);
	} else {
		CVPixelBufferRelease(pb);
	}
	if (out->delivered++ == 0) {
		oneios_camera_say("%s %s: the first picture given (%ux%u '%c%c%c%c' from %ux%u, turned %u)", s->camera->name, out->name, width,
		    height, (char)(pf >> 24), (char)(pf >> 16), (char)(pf >> 8), (char)pf, f->width, f->height, turn);
	}
	return true;
}

/*
 * What an iPhone's exclave says about a frame. CMCapture gives the stream a second kind of handler, VideoOutputHandlers'
 * "Metadata" = { "DictionaryHandler": ^(CFDictionaryRef, CMTime) }, and turns on what it wants with
 * Metadata_SecureObjectDetectionEnabled in the "Metadata" part of VideoOutputConfigurations. Each such output of
 * BWMultiStreamCameraSourceNode goes live with its first dictionary only: when none comes the graph never finishes its
 * start and cameracaptured ends itself 8 s later (iPhone Duo 27.3, "SecureDetectedObjects ... outputs that aren't yet live",
 * the page that learns a face for Unlock with Front Camera). So every frame gets an answer, "nothing found" too.
 * On that page the graph waited for the output while the stream had not been told of a wish (run 32a, 2026-12-24):
 * a handler without a wish gets an answer every UNASKED_EVERY frames, enough to make the output live.
 */
#define UNASKED_EVERY 15
typedef void (^dictionary_handler)(CFDictionaryRef, CMTime);

static bool
metadata_wants_objects(CFDictionaryRef configs)
{
	CFTypeRef m = configs != NULL ? CFDictionaryGetValue(configs, CFSTR("Metadata")) : NULL;

	return m != NULL && CFGetTypeID(m) == CFDictionaryGetTypeID() &&
	    number_of(CFDictionaryGetValue(m, CFSTR("Metadata_SecureObjectDetectionEnabled")), 0) != 0;
}

static void
deliver_metadata(struct stream *s, const struct oneios_camera_frame *f)
{
	dictionary_handler handler = NULL;
	CFMutableDictionaryRef all, objects, faces, frame;
	CMTime time = CMClockMakeHostTimeFromSystemUnits(f->time);
	bool asked;

	pthread_mutex_lock(&s->lock);
	asked = metadata_wants_objects(s->extra_configs);
	if (asked || s->unasked++ % UNASKED_EVERY == 0) {
		CFTypeRef h = s->extra_handlers != NULL ? CFDictionaryGetValue(s->extra_handlers, CFSTR("Metadata")) : NULL;

		h = h != NULL && CFGetTypeID(h) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(h, CFSTR("DictionaryHandler")) : NULL;
		handler = h != NULL ? (dictionary_handler)CFRetain(h) : NULL;
	}
	pthread_mutex_unlock(&s->lock);
	if (handler == NULL) {
		return;
	}
	all = new_dict();
	objects = new_dict();
	faces = new_dict();
	put(faces, "ObjectsArray", CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks));
	put(objects, "HumanFaces", faces);
	put(all, "SecureDetectedObjects", objects);
	frame = new_dict();
	put_frame_time(frame, time);
	put(all, "SecureFrameMetadata", frame);
	handler(all, time);
	CFRelease(all);
	CFRelease((CFTypeRef)handler);
	say_once(asked ? "stream: detected objects are answered for" : "stream: detected objects are answered unasked for", s->port,
	    NULL);
}

/* A picture of the feed, the camera's or a black one, to the outputs that want it. */
static void
stream_give(void *stream, const struct oneios_camera_frame *header, const uint8_t *picture, bool black)
{
	struct stream *s = stream;
	unsigned turn = black ? 0 : oneios_camera_turn(header->orientation, s->camera->guest_turn);

	if (black != s->black) {
		s->black = black;
		oneios_camera_say("stream %s: %s", s->camera->name, black ? "no frames: black pictures" : "the camera's frames");
	}
	for (int i = 0; i < OUTPUTS; i++) {
		struct output *out = &s->out[i];
		bool still = i == 2, wanted;

		pthread_mutex_lock(&s->lock);
		wanted = (out->enabled || i == 0) && (!still || s->stills_wanted > 0);
		pthread_mutex_unlock(&s->lock);
		if (wanted && deliver(s, out, header, picture, turn) && still) {
			pthread_mutex_lock(&s->lock);
			if (s->stills_wanted > 0) {
				s->stills_wanted--;
			}
			pthread_mutex_unlock(&s->lock);
		}
	}
	deliver_metadata(s, header);
}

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

/*
 * The one format of the iPhone Duo's front camera made for "Unlock with Front Camera" (24C69, Video-Binned-60). The enrolment
 * page (FacialAwareness) picks it by this mark and wants a face at most 0.22 of the long side wide, then 0.27, at 10 to 20
 * inches. A phone's 16:9 picture is cut out of its 4:3 sensor: held upright that is a quarter of its width, and the face is
 * too large at arm's length. So this format gets all of the 4:3 picture, black beside it.
 */
static bool
format_is_for_faces(const struct stream *s)
{
	CFDictionaryRef f = s->formats != NULL && s->format_index >= 0 && s->format_index < CFArrayGetCount(s->formats) ?
	    CFArrayGetValueAtIndex(s->formats, s->format_index) : NULL;

	return s->camera->role != ONEIOS_CAMERA_WIDE && f != NULL &&
	    number_of(CFDictionaryGetValue(f, CFSTR("PerceptionThumbnailChannelCoexistenceSupported")), 0) != 0;
}

/* 1920x1080 for a wide or tall output, else the camera's 4:3, which sees more: the largest of each a frame may have. */
static OSStatus
stream_start(CMBaseObjRef o)
{
	struct stream *s = stream_of(o);
	double w = 0, h = 0;
	bool wide, whole;

	pthread_mutex_lock(&s->lock);
	if (s->out[0].config != NULL) {
		w = number_of(CFDictionaryGetValue(s->out[0].config, CFSTR("Width")), 0);
		h = number_of(CFDictionaryGetValue(s->out[0].config, CFSTR("Height")), 0);
	}
	whole = s->whole = format_is_for_faces(s);
	pthread_mutex_unlock(&s->lock);
	wide = !whole && w > 0 && h > 0 && (w * 2 > h * 3 || h * 2 > w * 3);
	oneios_camera_say("stream %s: the graph starts it (format %d, output %.0fx%.0f%s)", s->camera->name, s->format_index, w, h,
	    whole ? ", all of the picture" : "");
	post(o, CFSTR("StreamStarting"));
	if (!oneios_feed_start(s, s->camera->role, wide ? 1920 : 1440, 1080, stream_give)) {
		return ERR_UNSUPPORTED;
	}
	post(o, CFSTR("StreamStarted"));
	return 0;
}

/* The camera is closed when this returns, unless another stream uses it. */
static OSStatus
stream_stop_quietly(CMBaseObjRef o)
{
	struct stream *s = stream_of(o);
	uint64_t given = s->out[0].delivered;

	oneios_feed_stop(s);
	pthread_mutex_lock(&s->lock);
	s->stills_wanted = 0;
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
	}
	/* The next user may want no objects; one who does says so again right before its start. */
	if (metadata_wants_objects(s->extra_configs)) {
		CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, CFDictionaryGetValue(s->extra_configs, CFSTR("Metadata")));

		CFDictionaryRemoveValue(m, CFSTR("Metadata_SecureObjectDetectionEnabled"));
		CFDictionarySetValue(s->extra_configs, CFSTR("Metadata"), m);
		CFRelease(m);
	}
	pthread_mutex_unlock(&s->lock);
	if (given != 0) {
		oneios_camera_say("stream %s: stopped (%llu pictures given)", s->camera->name, (unsigned long long)given);
		s->out[0].delivered = 0;
	}
	return 0;
}

/* The graph waits for both on every stop, also of a stream that never ran. */
static OSStatus
stream_stop(CMBaseObjRef o)
{
	post(o, CFSTR("StreamStopping"));
	(void)stream_stop_quietly(o);
	post(o, CFSTR("StreamStopped"));
	return 0;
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
	return stream_stop(o);
}

static void
stream_finalize(CMBaseObjRef o)
{
	struct stream *s = stream_of(o);

	(void)stream_stop_quietly(o);
	CFRelease(s->extra_configs);
	CFRelease(s->extra_enabled);
	CFRelease(s->extra_handlers);
	keep(&s->raw_pool, NULL);
	keep(&s->raw_pools, NULL);
	keep(&s->raw_retained_counts, NULL);
	for (int i = 0; i < OUTPUTS; i++) {
		take_config(&s->out[i], NULL);
		if (s->out[i].handler) {
			CFRelease(s->out[i].handler);
		}
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
	if (s->module) {
		CFRelease(s->module);
	}
	if (s->port) {
		CFRelease(s->port);
	}
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
	pthread_mutex_destroy(&s->lock);
}

static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, NULL, stream_copy_property, stream_set_property,
	NULL, { NULL, NULL, NULL }
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments, { NULL, NULL } };
static const struct stream_vtable stream_vtable = { NULL, &stream_base, &stream_derived };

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
	s->port = CFStringCreateWithCString(NULL, camera->port, kCFStringEncodingUTF8);
	s->module = module_info(camera);
	s->min_fps = 2;
	s->max_fps = 30;
	s->zoom = 1;
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
	}
	s->formats = formats_for(camera);
	{
		static const struct {
			const char *name;
			uint32_t pf;
		} passive[] = {
			{ "Depth", PF_420F }, { "StillImageIntermediateTap", PF_420F }, { "StillImageRaw", PF_SENSOR_RAW }, { "Raw", PF_SENSOR_RAW },
			{ "StillImageQuadra", PF_SENSOR_RAW }, { "HueMap", PF_L008 }, { "FrontEndPyramidScale0", PF_420F },
			{ "FrontEndPyramidScale1", PF_420F }, { "SecureSurfaces", PF_420F },
		};
		int w = 0, h = 0;

		/* read back by the source node before it sets them */
		active_format_dims(s, &w, &h);
		s->extra_configs = new_dict();
		s->extra_enabled = new_dict();
		s->extra_handlers = new_dict();
		put(s->extra_configs, "Metadata", default_metadata_config());
		for (size_t i = 0; i < sizeof(passive) / sizeof(passive[0]); i++) {
			put(s->extra_configs, passive[i].name, make_metadata_feature_cfg(w, h, passive[i].pf));
			put(s->extra_enabled, passive[i].name, CFRetain(kCFBooleanFalse));
		}
	}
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
	/* A reservation: the graph configures the streams, no camera is opened before a stream starts. */
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjRef o, CFArrayRef streams, CFDictionaryRef options)
{
	static unsigned said;

	(void)o;
	(void)options;
	for (CFIndex i = 0; streams != NULL && i < CFArrayGetCount(streams); i++) {
		(void)stream_stop_quietly((CMBaseObjRef)CFArrayGetValueAtIndex(streams, i));
	}
	if (said++ < 5) {
		oneios_camera_say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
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

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, NULL, device_copy_property, device_set_property,
	NULL, { NULL, NULL, NULL }
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL, { NULL, NULL, NULL } };
static const struct device_vtable device_vtable = { NULL, &device_base, &device_derived };

/* The cameras to make: those of `known` the plist has devices for and the kernel's list has the phone's camera of. */
static unsigned
cameras_there(const struct camera **out)
{
	oneios_camera_reader r;
	struct oc_camera list[OC_MAX_CAMERAS];
	unsigned n = 0, have = 0;
	int e = oneios_camera_reader_open(&r, NULL);

	if (e == 0) {
		have = oneios_camera_reader_cameras(&r, list, OC_MAX_CAMERAS);
		oneios_camera_reader_close(&r);
	} else if (e != -EBUSY) {
		oneios_camera_say("the kernel's camera: %s", strerror(-e));
		return 0;
	}
	for (unsigned k = 0; k < KNOWN && n < MAX_STREAMS; k++) {
		bool listed = have == 0 && known[k].role == ONEIOS_CAMERA_WIDE;

		if (session_plist != NULL && !plist_has(&known[k])) {
			continue;
		}
		if (session_plist == NULL && k != 0 && k != KNOWN_PLAIN_FRONT) {
			continue;
		}
		if (k == KNOWN_PLAIN_FRONT && session_plist != NULL && plist_has(&known[KNOWN_WIDE_FRONT])) {
			continue;
		}
		for (unsigned i = 0; i < have; i++) {
			listed = listed || list[i].role == known[k].role;
		}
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
	if (!usable) {
		static bool tried;

		if (!tried) {
			tried = true;
			usable = find_functions();
			find_plists();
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
