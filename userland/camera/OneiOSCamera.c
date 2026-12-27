/*
 * SPDX-License-Identifier: MIT
 *
 * OneiOSCamera: the capture plug-in's log, off switch and load report. The plug-in is one dylib that iOS 27's
 * CMCapture loads itself, as /System/Library/MediaCapture/H9ISP.mediacapture, when its probe finds the kernel's
 * AppleH9CamIn (drivers/camera/OneiOSCameraService.cpp; README.md has the whole route). The device it makes:
 * OneiOSCaptureDevice.c.
 *
 * Before 2026-11-12 this file replaced +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor] (HakiOS's route on
 * iOS 16, where nothing loaded a plug-in by itself). iOS 27 does not need that: the vendor takes the create function
 * from the plug-in it loads (FigCaptureGetCaptureDeviceCreateFunction). The only CMCapture overrides installed here
 * are the ANE-only SmartStyle/TextureStyle capability gates (oneios_camera_disable_ane_smartstyle), because V54's
 * sealed AVCaptureSession.plist enables SmartStyleRenderingVersion=1 / SmartStyleRenderingSupported=true and causes
 * FigCaptureCameraSourcePipeline to attach BWSmartStyleLearningNode, which fails _initVMRefinerInference with
 * preparationStatus=-31701 (no Apple Neural Engine on Galaxy S24 Ultra).
 *
 * Files it reads: /private/var/oneios/camera/off (exists: no device). Log: oneios_camera_say().
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "OneiOSCamera.h"

#define OFF_FILE "/private/var/oneios/camera/off"
#define LOG_FILE "/private/var/oneios/log/camera.log"

void
oneios_camera_say(const char *fmt, ...)
{
	static int console = -2;
	static bool log_denied;
	char line[512];
	va_list ap;
	int n;
	FILE *f;

	n = snprintf(line, sizeof(line), "ONEIOS CAMERA: ios: %s[%d]: ", getprogname(), (int)getpid());
	va_start(ap, fmt);
	vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
	va_end(ap);
	os_log(OS_LOG_DEFAULT, "%{public}s", line);
	if (console == -2) {
		console = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	}
	n = (int)strlen(line);
	line[n++] = '\n';
	line[n] = 0;
	if (console >= 0) {
		(void)write(console, line, (size_t)n);
	}
#ifdef ONEIOS_CAMERA_SAY_STDERR
	(void)write(2, line, (size_t)n);        /* the host tests */
#endif
	if (!log_denied) {
		if ((f = fopen(LOG_FILE, "a")) != NULL) {
			fputs(line, f);
			fclose(f);
		} else if (errno == EPERM || errno == EACCES) {
			log_denied = true;
		}
	}
}

bool
oneios_camera_off(void)
{
	static bool said;
	bool off = access(OFF_FILE, F_OK) == 0;

	if (off && !said) {
		said = true;
		oneios_camera_say("%s exists: off, no device", OFF_FILE);
	}
	return off;
}

typedef void (*oneios_objc_imp_t)(void);

static int
oneios_ret_zero_int(void *self, void *cmd)
{
	(void)self;
	(void)cmd;
	return 0;
}

static bool
oneios_ret_false_bool(void *self, void *cmd)
{
	(void)self;
	(void)cmd;
	return false;
}

static bool
boot_argument(const char *word)
{
	char args[1024] = { 0 };
	size_t size = sizeof(args) - 1;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, word) != NULL;
}

static bool
smartstyle_forced_on(void)
{
	return boot_argument("oneios-camera-smartstyle=1");
}

/*
 * Disable ANE-dependent SmartStyle / TextureStyle capability getters in CMCapture inside cameracaptured.
 *
 * Boot13 (iOS 27.2.1 24B156 on S24 Ultra) showed FigCaptureCameraSourcePipeline passing BWMultiStreamCameraSourceNode
 * on both Back (format 19) and Front (format 34), then failing graph build 188/188 times inside
 * BWSmartStyleLearningNode._initVMRefinerInference (BWInferenceTypeVMRefiner preparationStatus=-31701 ->
 * BWSmartStyleLearningNode.m:476 err=-12780 -> FigCaptureCameraSourcePipeline.m:8833/8173/6465/583 err=-12786)
 * because S24 Ultra has no Apple Neural Engine (ANEServicesDeviceOpen failed: 0x8).
 *
 * V54's sealed AVCaptureSession.plist sets SmartStyleRenderingVersion=1 and SmartStyleRenderingSupported=true with no
 * FigCaptureStream/FigCaptureDevice property override. Replacing these capability getters via libobjc (resolved through
 * dlsym so no extra link dependency is added) causes _captureSession_buildGraphWithConfiguration and
 * _captureSession_createCameraSourcePipelineConfigurationFromParsedConfiguration to leave smartStyleLearningEnabled=NO
 * (skipping BWSmartStyleLearningNode, BWSmartStyleApplyNode, and PhotonicEngine SmartStyle renderers) while keeping
 * Photo/Video preview and still capture working on both rear and front cameras.
 */
void
oneios_camera_disable_ane_smartstyle(void)
{
	static bool done;
	void *(*fn_get_class)(const char *);
	void *(*fn_sel_reg)(const char *);
	void *(*fn_get_method)(void *, void *);
	oneios_objc_imp_t (*fn_set_imp)(void *, oneios_objc_imp_t);
	static const struct {
		const char *cls;
		const char *sel;
		bool is_int;
	} hooks[] = {
		{ "FigCaptureSourceCommonSettings", "smartStyleRenderingVersion", true },
		{ "FigCaptureSourceCommonSettings", "textureStyleRenderingVersion", true },
		{ "FigCaptureSourceVideoFormat", "isSmartStyleRenderingSupported", false },
		{ "FigCaptureSourceVideoFormat", "isTextureStyleSupported", false },
		{ "FigCaptureSessionConfiguration", "smartStyleRenderingEnabled", false },
		{ "FigCaptureSessionConfiguration", "smartStyleReversibilityEnabled", false },
		{ "FigCaptureSessionConfiguration", "textureStyleEnabled", false },
		{ "FigCaptureSessionParsedConfiguration", "smartStyleRenderingEnabled", false },
		{ "FigCaptureSessionParsedConfiguration", "smartStyleReversibilityEnabled", false },
		{ "FigCaptureSessionParsedConfiguration", "textureStyleEnabled", false },
	};
	unsigned patched = 0;

	if (done || oneios_camera_off() || smartstyle_forced_on()) {
		return;
	}
	fn_get_class = dlsym(RTLD_DEFAULT, "objc_getClass");
	fn_sel_reg = dlsym(RTLD_DEFAULT, "sel_registerName");
	fn_get_method = dlsym(RTLD_DEFAULT, "class_getInstanceMethod");
	fn_set_imp = dlsym(RTLD_DEFAULT, "method_setImplementation");
	if (fn_get_class == NULL || fn_sel_reg == NULL || fn_get_method == NULL || fn_set_imp == NULL) {
		return;
	}
	for (size_t i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
		void *cls = fn_get_class(hooks[i].cls);
		void *sel;
		void *m;

		if (cls == NULL) {
			continue;
		}
		sel = fn_sel_reg(hooks[i].sel);
		m = sel != NULL ? fn_get_method(cls, sel) : NULL;
		if (m != NULL) {
			(void)fn_set_imp(m, hooks[i].is_int ? (oneios_objc_imp_t)oneios_ret_zero_int
			                                    : (oneios_objc_imp_t)oneios_ret_false_bool);
			patched++;
		}
	}
	if (patched > 0) {
		done = true;
		oneios_camera_say("smartstyle: disabled ANE-only SmartStyle/TextureStyle on no-ANE host (%u/%zu methods)",
		    patched, sizeof(hooks) / sizeof(hooks[0]));
	}
}

/*
 * The graph's format failures, named (a lasting log, only on failure). Boot 15c: once the stream listed
 * SceneClassifierVersion, every graph build still failed -16401 at BWGraph.m:1395, which is -[BWGraph
 * commitConfigurationWithID:error:] after -[BWGraph _resolveFormats:]: one -[BWNodeConnection
 * resolveCommonBufferFormat] answered NO (no format both of its ends accept) and CMCapture logs nothing about which.
 * The wrappers below keep CMCapture's answers unchanged; when a connection fails they log its two nodes, its media
 * type and, from +[BWVideoFormat formatByResolvingRequirements:printErrors:] calls inside it that came back nil, the
 * requirements that could not be met (pixel formats, sizes, alignments). At most FORMAT_FAILURE_LOGS failures per
 * process: the camera app retries a failed graph about 100 times a session.
 */
#define FORMAT_FAILURE_LOGS 8
#define DESCRIPTION_MAX 1400

struct objc_fns {
	void *(*get_class)(const char *);
	void *(*sel)(const char *);
	void *(*instance_method)(void *, void *);
	void *(*class_method)(void *, void *);
	oneios_objc_imp_t (*set_imp)(void *, oneios_objc_imp_t);
	bool (*responds)(void *, void *);
	void *(*object_class)(void *);
	void *(*pool_push)(void);
	void (*pool_pop)(void *);
	void *msg_send;
};

static struct objc_fns objc;
static bool (*orig_resolve_common)(void *, void *);
static void *(*orig_format_by_resolving)(void *, void *, void *, bool);
static _Thread_local int resolving_depth;
static _Thread_local char unmet[DESCRIPTION_MAX];
static int format_failures;

/* [obj sel], or NULL when obj is nil or does not answer sel. */
static void *
send0(void *obj, const char *sel_name)
{
	void *sel = objc.sel(sel_name);

	if (obj == NULL || sel == NULL || !objc.responds(objc.object_class(obj), sel)) {
		return NULL;
	}
	return ((void *(*)(void *, void *))objc.msg_send)(obj, sel);
}

/* [[obj description] UTF8String] (or [obj sel] first) copied into out, "nil" for none; whitespace runs folded. */
static const char *
describe(void *obj, const char *sel_name, char *out, size_t size)
{
	void *value = sel_name != NULL ? send0(obj, sel_name) : obj;
	void *text = send0(value, "description");
	const char *utf8 = send0(text, "UTF8String");
	size_t n = 0;
	bool space = false;

	if (size == 0) {
		return out;
	}
	if (utf8 == NULL) {
		utf8 = value == NULL ? "nil" : "?";
	}
	for (; *utf8 != 0 && n + 1 < size; utf8++) {
		bool ws = *utf8 == ' ' || *utf8 == '\n' || *utf8 == '\t';

		if (ws && space) {
			continue;
		}
		out[n++] = ws ? ' ' : *utf8;
		space = ws;
	}
	out[n] = 0;
	return out;
}

/* [obj sel] for a selector that returns a FourCharCode (BWNodeOutput mediaType: 'vide', not an object; Boot 15e
 * crashed cameracaptured by asking that number for its description), as its four letters; "????" when unanswered. */
static const char *
fourcc(void *obj, const char *sel_name, char out[8])
{
	void *sel = objc.sel(sel_name);
	uint32_t v;

	if (obj == NULL || sel == NULL || !objc.responds(objc.object_class(obj), sel)) {
		return strcpy(out, "????");
	}
	v = ((uint32_t (*)(void *, void *))objc.msg_send)(obj, sel);
	for (int i = 0; i < 4; i++) {
		char c = (char)(v >> (24 - 8 * i));

		out[i] = c >= 0x20 && c < 0x7f ? c : '.';
	}
	out[4] = 0;
	return out;
}

/* A long text over several lines of the log (oneios_camera_say keeps 512 bytes a line). */
static void
say_long(const char *label, const char *text)
{
	const size_t piece = 360;
	size_t len = strlen(text);
	size_t parts = len == 0 ? 1 : (len + piece - 1) / piece;

	for (size_t part = 0; part < parts; part++) {
		size_t at = part * piece;
		size_t n = len - at < piece ? len - at : piece;

		oneios_camera_say("format: %s [%zu/%zu] %.*s", label, part + 1, parts, (int)n, text + at);
	}
}

/* The nodes behind a passthrough "to" node, whose input requirements its own input carries (Boot 15g: the Still Image
 * Coordinator's input said "any" while the unmet set held a [bxc8, bvc8] requirement from further down). Each output
 * in passthrough mode is followed through its connection to the next node, up to 4 deep and 4 outputs a node:
 * "format: downstream D <node> input requires ...". Only on a failure, under FORMAT_FAILURE_LOGS. */
static void
say_downstream(void *node, int depth)
{
	void *outputs = send0(node, "outputs");
	void *at = objc.sel("objectAtIndex:");
	size_t count = (size_t)(uintptr_t)send0(outputs, "count");
	char text[DESCRIPTION_MAX], label[32];

	if (outputs == NULL || at == NULL || depth > 4 || !objc.responds(objc.object_class(outputs), at)) {
		return;
	}
	for (size_t i = 0; i < count && i < 4; i++) {
		void *output = ((void *(*)(void *, void *, size_t))objc.msg_send)(outputs, at, i);
		void *config = send0(output, "primaryMediaConfiguration");
		void *input = send0(send0(output, "connection"), "input");
		void *next = send0(input, "node");

		if ((int)(intptr_t)send0(config, "passthroughMode") == 0 || next == NULL) {
			continue;
		}
		snprintf(label, sizeof(label), "downstream %d", depth);
		say_long(label, describe(next, NULL, text, sizeof(text)));
		snprintf(label, sizeof(label), "downstream %d input requires", depth);
		say_long(label, describe(input, "formatRequirements", text, sizeof(text)));
		say_downstream(next, depth + 1);
	}
}

static void *
hook_format_by_resolving(void *cls, void *cmd, void *requirements, bool print_errors)
{
	void *format = orig_format_by_resolving(cls, cmd, requirements, print_errors);

	if (format == NULL && resolving_depth > 0) {
		describe(requirements, NULL, unmet, sizeof(unmet));
	}
	return format;
}

static bool
hook_resolve_common(void *self, void *cmd)
{
	bool ok;

	resolving_depth++;
	if (resolving_depth == 1) {
		unmet[0] = 0;
	}
	ok = orig_resolve_common(self, cmd);
	resolving_depth--;
	if (!ok && resolving_depth == 0 && format_failures < FORMAT_FAILURE_LOGS) {
		void *pool = objc.pool_push != NULL ? objc.pool_push() : NULL;
		char from[DESCRIPTION_MAX], to[DESCRIPTION_MAX], media[8];
		void *output = send0(self, "output");
		void *input = send0(self, "input");

		format_failures++;
		oneios_camera_say("format: connection %d of this process found no common format (graph -16401): media %s",
		    format_failures, fourcc(output, "mediaType", media));
		say_long("from", describe(send0(output, "node"), NULL, from, sizeof(from)));
		say_long("to", describe(send0(input, "node"), NULL, to, sizeof(to)));
		say_long("output requires", describe(output, "formatRequirements", from, sizeof(from)));
		say_long("input requires", describe(input, "formatRequirements", to, sizeof(to)));
		if (unmet[0] != 0) {
			say_long("unmet together", unmet);
		}
		say_downstream(send0(input, "node"), 1);
		if (pool != NULL) {
			objc.pool_pop(pool);
		}
	}
	return ok;
}

void
oneios_camera_name_format_failures(void)
{
	static bool done;
	void *cls, *m;

	if (done || oneios_camera_off()) {
		return;
	}
	objc.get_class = dlsym(RTLD_DEFAULT, "objc_getClass");
	objc.sel = dlsym(RTLD_DEFAULT, "sel_registerName");
	objc.instance_method = dlsym(RTLD_DEFAULT, "class_getInstanceMethod");
	objc.class_method = dlsym(RTLD_DEFAULT, "class_getClassMethod");
	objc.set_imp = dlsym(RTLD_DEFAULT, "method_setImplementation");
	objc.responds = dlsym(RTLD_DEFAULT, "class_respondsToSelector");
	objc.object_class = dlsym(RTLD_DEFAULT, "object_getClass");
	objc.pool_push = dlsym(RTLD_DEFAULT, "objc_autoreleasePoolPush");
	objc.pool_pop = dlsym(RTLD_DEFAULT, "objc_autoreleasePoolPop");
	objc.msg_send = dlsym(RTLD_DEFAULT, "objc_msgSend");
	if (objc.get_class == NULL || objc.sel == NULL || objc.instance_method == NULL || objc.class_method == NULL ||
	    objc.set_imp == NULL || objc.responds == NULL || objc.object_class == NULL || objc.msg_send == NULL ||
	    (objc.pool_push == NULL) != (objc.pool_pop == NULL)) {
		return;
	}
	done = true;
	cls = objc.get_class("BWVideoFormat");
	m = cls != NULL ? objc.class_method(cls, objc.sel("formatByResolvingRequirements:printErrors:")) : NULL;
	if (m != NULL) {
		orig_format_by_resolving = (void *(*)(void *, void *, void *, bool))objc.set_imp(m, (oneios_objc_imp_t)hook_format_by_resolving);
	}
	cls = objc.get_class("BWNodeConnection");
	m = cls != NULL ? objc.instance_method(cls, objc.sel("resolveCommonBufferFormat")) : NULL;
	if (m != NULL) {
		orig_resolve_common = (bool (*)(void *, void *))objc.set_imp(m, (oneios_objc_imp_t)hook_resolve_common);
	}
	oneios_camera_say("format: graph format failures are named (resolveCommonBufferFormat %s, formatByResolvingRequirements %s)",
	    orig_resolve_common != NULL ? "wrapped" : "not found", orig_format_by_resolving != NULL ? "wrapped" : "not found");
}


/*
 * Pocket detection off where CoreMotion cannot back it (Boot 15e, 2026-12-06). The camera opened from the Cover Sheet
 * (or the lock screen) asks for pocket detection: FigCapturePreviewSinkPipeline adds a BWPocketDetectionNode, whose
 * BWCoreMotionSuppressionStateMonitor needs [CMSuppressionManager isAvailable] (the always-on motion processor's
 * pocket state). On the S24 Ultra it is not available, so the node is nil and every graph build failed -12780
 * (FigCapturePreviewSinkPipeline.m:1092 "pocketDetectionNode", FigCaptureSession.m:15770), 100+ times a session.
 * -[FigCaptureSourceVideoFormat isPocketDetectionSupported] (V54's PocketDetectionSupported format key) answers NO
 * then, so CMCapture never asks for the node. Kept when the suppression manager reports itself available.
 */
void
oneios_camera_disable_pocket_detection(void)
{
	static bool done;
	void *mgr, *avail, *m;

	if (done || oneios_camera_off() || objc.get_class == NULL || objc.sel == NULL || objc.instance_method == NULL ||
	    objc.set_imp == NULL || objc.responds == NULL || objc.object_class == NULL || objc.msg_send == NULL) {
		return;
	}
	done = true;
	mgr = objc.get_class("CMSuppressionManager");
	avail = objc.sel("isAvailable");
	if (mgr != NULL && avail != NULL && objc.responds(objc.object_class(mgr), avail) &&
	    ((bool (*)(void *, void *))objc.msg_send)(mgr, avail)) {
		oneios_camera_say("pocket: CMSuppressionManager is available: pocket detection kept");
		return;
	}
	m = objc.get_class("FigCaptureSourceVideoFormat") != NULL ?
	    objc.instance_method(objc.get_class("FigCaptureSourceVideoFormat"), objc.sel("isPocketDetectionSupported")) : NULL;
	if (m != NULL) {
		(void)objc.set_imp(m, (oneios_objc_imp_t)oneios_ret_false_bool);
	}
	oneios_camera_say("pocket: no CMSuppressionManager%s: pocket detection %s", mgr == NULL ? " class" : " (not available)",
	    m != NULL ? "off (isPocketDetectionSupported -> NO)" : "left (isPocketDetectionSupported not found)");
}

/*
 * Responsive Shutter off: its ring of compressed raw frames needs Apple's ISP (Boot 15f, 2026-12-06).
 * -[FigCapturePhotonicEngineSinkPipeline _buildStillImageSinkPipeline...] adds a BWCompressedShotBufferNode when the
 * configuration's responsiveShutterSupported and fastCapturePrioritizationEnabled are both YES; it keeps a ring of
 * the source's sensor-raw frames, each compressed by CMPhoto (SlimX). Our camera is a software ISP that makes NV12
 * and never writes the raw outputs, so that ring would only compress empty buffers. responsiveShutterSupported
 * answers NO on both still-image pipeline configurations, as on an iPhone without Responsive Shutter.
 * (Boot 15g showed it was not the cause of the -16401: the shot buffer's input takes any format, in passthrough; the
 * cause was the stream's bgg4 sensor raw, PF_SENSOR_RAW in OneiOSCaptureDevice.c.)
 */
void
oneios_camera_disable_responsive_shutter(void)
{
	static const char *const classes[] = {
		"FigCapturePhotonicEngineSinkPipelineConfiguration",
		"FigCaptureStillImageUnifiedBracketingSinkPipelineConfiguration",
	};
	static bool done;
	void *sel, *c, *m;
	int set = 0;

	if (done || oneios_camera_off() || objc.get_class == NULL || objc.sel == NULL || objc.instance_method == NULL ||
	    objc.set_imp == NULL) {
		return;
	}
	done = true;
	sel = objc.sel("responsiveShutterSupported");
	for (size_t i = 0; sel != NULL && i < sizeof(classes) / sizeof(classes[0]); i++) {
		c = objc.get_class(classes[i]);
		m = c != NULL ? objc.instance_method(c, sel) : NULL;
		if (m != NULL) {
			(void)objc.set_imp(m, (oneios_objc_imp_t)oneios_ret_false_bool);
			set++;
		}
	}
	oneios_camera_say("shutter: responsiveShutterSupported -> NO on %d of 2 still pipeline configurations (no "
	    "compressed shot buffer: it would compress raw frames a software ISP never writes)", set);
}

static void *
oneios_ret_nil(void *self, void *cmd)
{
	(void)self;
	(void)cmd;
	return NULL;
}

/*
 * No motion compensated temporal filter in the video data output (iPhone Duo 27.3, 24C69, run 32a of 2026-12-24).
 * captureSession_buildGraphWithConfiguration adds a BWTemporalFilterNode when any stream of the source has a
 * motionCompensatedTemporalFilterNoiseReductionConfiguration that says Supported; V68's CameraSetup.plist has one, with
 * ForceEnabled, for PortTypeRenoFrontSuperWide. Its VTTemporalFilter session is not to be had here
 * (VTTemporalFilterSelection err -12217), so the node gave nothing and the app waiting for frames gave up. Without a
 * configuration the graph is built without the node, as for the cameras that have none.
 */
void
oneios_camera_disable_temporal_filter(void)
{
	static const char *const classes[] = { "FigCaptureSourceAttributes", "FigCaptureSourceExtendedAttributes" };
	static bool done;
	void *sel, *c, *m;
	int set = 0;

	if (done || oneios_camera_off() || objc.get_class == NULL || objc.sel == NULL || objc.instance_method == NULL ||
	    objc.set_imp == NULL) {
		return;
	}
	done = true;
	sel = objc.sel("motionCompensatedTemporalFilterNoiseReductionConfiguration");
	for (size_t i = 0; sel != NULL && i < sizeof(classes) / sizeof(classes[0]); i++) {
		c = objc.get_class(classes[i]);
		m = c != NULL ? objc.instance_method(c, sel) : NULL;
		if (m != NULL) {
			(void)objc.set_imp(m, (oneios_objc_imp_t)oneios_ret_nil);
			set++;
		}
	}
	oneios_camera_say("noise: no temporal filter in the graph (%d of 2 classes answer nil)", set);
}

/*
 * No live depth in the preview. The front camera's Photo mode asks for it (portraits in Photo, "f"), and the preview
 * pipeline then adds a BWVideoDepthNode, whose monocular network is a file Apple's asset service brings later:
 * AppleDepth: "could not find network files for requested model:CMM_PP" (S25, iOS 27.3 24C69, 2026-12-23), a nil node,
 * and cameracaptured ends with "Can't add a nil node" at every start of the session. The connection's three preview
 * depth settings, the source's and the photo's depth delivery and the kind of streaming depth answer "none", so no part
 * of the graph waits for depth another part does not make. The photo sink (FigCaptureIrisSinkConfiguration) gives the
 * photo pipeline its depth type: 6 or 10 adds inference 106 (AppleDepth's Mona-OS27, not in this iOS either), and its
 * nil network URL ended cameracaptured at every start of the front camera (S25, 2026-12-23). The boot argument
 * oneios-camera-depth=1 leaves them all alone.
 */
static void
oneios_camera_no_preview_depth(void)
{
	static const struct {
		const char *cls;
		const char *sel;
	} hooks[] = {
		{ "FigVideoCaptureConnectionConfiguration", "previewDepthDataDeliveryEnabled" },
		{ "FigVideoCaptureConnectionConfiguration", "previewDepthFilterRenderingEnabled" },
		{ "FigVideoCaptureConnectionConfiguration", "portraitAutoSuggestEnabled" },
		{ "FigCaptureVideoPreviewSinkConfiguration", "depthDataDeliveryEnabled" },
		{ "FigCaptureVideoPreviewSinkConfiguration", "portraitAutoSuggestEnabled" },
		{ "FigCaptureSourceConfiguration", "depthDataDeliveryEnabled" },
		{ "FigCaptureStillImageSettings", "depthDataDeliveryEnabled" },
		{ "FigCaptureIrisSinkConfiguration", "depthDataDeliveryEnabled" },
		{ "FigMomentCaptureSettings", "depthDataDeliveryEnabled" },
		{ "FigCaptureCameraParameters", "monocularStreamingDepthType" },
	};
	static bool done;
	unsigned set = 0;

	if (done || oneios_camera_off() || boot_argument("oneios-camera-depth=1") || objc.get_class == NULL ||
	    objc.sel == NULL || objc.instance_method == NULL || objc.set_imp == NULL) {
		return;
	}
	done = true;
	for (size_t i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
		void *c = objc.get_class(hooks[i].cls);
		void *m = c != NULL ? objc.instance_method(c, objc.sel(hooks[i].sel)) : NULL;

		if (m != NULL) {
			/* the int 0 is the NO of the BOOL ones as well */
			(void)objc.set_imp(m, (oneios_objc_imp_t)oneios_ret_zero_int);
			set++;
		} else {
			oneios_camera_say("depth: no -[%s %s]", hooks[i].cls, hooks[i].sel);
		}
	}
	oneios_camera_say("depth: no live depth (%u of %zu answers; its network is not in this iOS)", set,
	    sizeof(hooks) / sizeof(hooks[0]));
}

/*
 * No compressed pictures between the nodes. CMCapture offers Apple's compressed YCbCr formats ('&8v0', '-8f0', ...) by
 * the chip it reads from the device tree, and a node such as BWPreviewStitcherNode then asks for a buffer pool of one:
 * CoreVideo has no description of it here (-6680, "pixelFormatDesc is NULL") and every preview frame is dropped
 * (StitchingFailure). -[BWVideoFormatRequirements setSupportedPixelFormats:] leaves them out of the list when anything
 * else is in it, so both sides of a connection agree on a plain format.
 */
static void (*orig_set_formats)(void *, void *, void *);

static bool
compressed_format(uint32_t pf)
{
	uint8_t c = (uint8_t)(pf >> 24);

	return c == '&' || c == '-' || c == '|' || c == '/';
}

/*
 * The packed 10-bit formats, three samples in 32 bits (p420, pf20, ...). Our stream never writes one (x420, xf20); a node
 * of Video mode chose p420 for the preview, whose texture, RGB10_420_2P_PACKED, no plane image holds. They are left out
 * where the list has a plain 10-bit one.
 */
static bool
packed_ten_bit(uint32_t pf)
{
	return (pf & 0xffff0000u) == 0x70340000u || (pf & 0xffff0000u) == 0x70660000u;      /* 'p4..', 'pf..' */
}

static bool
plain_ten_bit(uint32_t pf)
{
	return (pf & 0xffff0000u) == 0x78340000u || (pf & 0xffff0000u) == 0x78660000u;      /* 'x4..', 'xf..' */
}

static void
hook_set_formats(void *self, void *cmd, void *list)
{
	static _Atomic uint32_t said;
	CFArrayRef formats = list;
	CFMutableArrayRef plain;
	CFIndex n;
	bool ten = false;

	if (list == NULL || CFGetTypeID(list) != CFArrayGetTypeID() || (n = CFArrayGetCount(formats)) == 0) {
		orig_set_formats(self, cmd, list);
		return;
	}
	for (CFIndex i = 0; !ten && i < n; i++) {
		CFTypeRef one = CFArrayGetValueAtIndex(formats, i);
		int64_t pf = 0;

		ten = CFGetTypeID(one) == CFNumberGetTypeID() && CFNumberGetValue(one, kCFNumberSInt64Type, &pf) &&
		    plain_ten_bit((uint32_t)pf);
	}
	plain = CFArrayCreateMutable(NULL, n, &kCFTypeArrayCallBacks);
	for (CFIndex i = 0; plain != NULL && i < n; i++) {
		CFTypeRef one = CFArrayGetValueAtIndex(formats, i);
		int64_t pf = 0;

		if (CFGetTypeID(one) == CFNumberGetTypeID() && CFNumberGetValue(one, kCFNumberSInt64Type, &pf) &&
		    (compressed_format((uint32_t)pf) || (ten && packed_ten_bit((uint32_t)pf)))) {
			continue;
		}
		CFArrayAppendValue(plain, one);
	}
	if (plain != NULL && CFArrayGetCount(plain) > 0 && CFArrayGetCount(plain) < n) {
		if (atomic_fetch_add(&said, 1) == 0) {
			oneios_camera_say("formats: compressed pictures are left out (first list: %ld of %ld kept)",
			    (long)CFArrayGetCount(plain), (long)n);
		}
		orig_set_formats(self, cmd, plain);
	} else {
		orig_set_formats(self, cmd, list);
	}
	if (plain != NULL) {
		CFRelease(plain);
	}
}

void
oneios_camera_plain_formats(void)
{
	static bool done;
	void *cls, *m;

	if (done || oneios_camera_off() || objc.get_class == NULL || objc.sel == NULL || objc.instance_method == NULL ||
	    objc.set_imp == NULL) {
		return;
	}
	done = true;
	cls = objc.get_class("BWVideoFormatRequirements");
	m = cls != NULL ? objc.instance_method(cls, objc.sel("setSupportedPixelFormats:")) : NULL;
	if (m != NULL) {
		orig_set_formats = (void (*)(void *, void *, void *))objc.set_imp(m, (oneios_objc_imp_t)hook_set_formats);
	}
	oneios_camera_say("formats: plain pictures between the nodes (%s)", m != NULL ? "on" : "setSupportedPixelFormats: not found");
}

/*
 * Each output's colour, as an ISP reports it (Boot 15h/15i, 2026-12-06). With the sensor raw fixed the graph built,
 * and every session start then failed -12780 at -[BWMultiStreamCameraSourceNode _verifyColorSpacePropertiesForAllOutputs]
 * (BWMultiStreamCameraSourceNode.m:15630): for each output it compares the stream's VideoOutputsColorInfo[output] with
 * +[BWVideoFormat pixelBufferAttachmentsForColorSpaceProperties:] of the node's colour-space properties for that
 * output (properties 0 skip the check). An ISP tags every output's buffers that way and reports the tags (H16ISP's
 * CopyVideoOutputsColorInfo); CMCapture never sets the property here, and the properties (0, 1 and 2 are all
 * ColorSpace 0, sRGB) are the node's own, so the stream cannot work them out alone. The check, the node's
 * _colorSpacePropertiesForOuputID: and _bringStreamUpToDate are all called directly (Boot 15i: wrapping the check
 * changed nothing), so -[BWMultiStreamCameraSourceNode allocateOrReuseBufferPoolsFromSourceNode:], sent through
 * objc_msgSend and calling _bringStreamUpToDate, notes its node for the length of the call; the stream's
 * VideoOutputsColorInfo read inside it (OneiOSCaptureDevice.c) asks oneios_camera_node_colour_info() for that node's
 * expected attachments of each output, reports them and tags that output's frames with them.
 */
static void *(*orig_allocate_pools)(void *, void *, void *);
static _Thread_local void *colour_node;
static int colour_logs;

static void *
hook_allocate_pools(void *self, void *cmd, void *source)
{
	void *saved = colour_node, *r;

	colour_node = self;
	r = orig_allocate_pools(self, cmd, source);
	colour_node = saved;
	return r;
}

/* The 8- and 10-bit formats with a video range (24C69, 0x1b0476038): with one of them the still picture's colour follows the node's. */
static bool
video_range_format(int pf)
{
	static const char names[][5] = { "&xv0", "&xv2", "&xv4", "&8v0", "-8v0", "-xv0", "-xv2", "/8v0", "/xv0", "/xv2", "420v", "[8v0", "[xv0",
		"en8v", "enxv", "p420", "p422", "p444", "x420", "x422", "x444", "y420", "yuvs", "|8v0", "|xv0", "|xv2", "}8v0", "}xv0" };

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if ((uint32_t)pf == ((uint32_t)names[i][0] << 24 | (uint32_t)names[i][1] << 16 | (uint32_t)names[i][2] << 8 | (uint32_t)names[i][3])) {
			return true;
		}
	}
	return false;
}

/*
 * -[BWMultiStreamCameraSourceNode _stillImageColorSpaceProperties] (24C69), which cannot be called (objc_direct). A still
 * picture of 10 bits has properties 1 (or 3, wide) also where the node's own are 0; reporting nothing then ended the back
 * camera's graph with -12780 (BWMultiStreamCameraSourceNode.m:15650, the S25, 2026-12-23).
 */
static int
still_colour_properties(int node, bool firmware, bool video_range, bool ten_bits)
{
	if (!firmware) {
		return node;
	}
	if (video_range && node != 0) {
		return node >= 5 && node <= 7 ? 7 : 1;
	}
	if (ten_bits) {
		return node == 3 || node == 4 || node == 10 || node == 11 ? 3 : 1;
	}
	return node;
}

const void *
oneios_camera_node_colour_info(const char *const *outputs, size_t count)
{
	/*
	 * _colorSpacePropertiesForOuputID: is compiled objc_direct (no ObjC method list entry, so
	 * class_respondsToSelector returns NO; Boot 15l). Its public getter -[BWMultiStreamCameraSourceNode
	 * colorSpaceProperties] reads the exact same _colorSpaceProperties ivar used for preview/video/intermediate
	 * outputs; StillImage uses the same value on our sRGB stream unless firmware still image forces 10-bit or
	 * limited-range sRGB (props 1) or wide (props 3).
	 */
	void *props_sel = objc.sel != NULL ? objc.sel("colorSpaceProperties") : NULL;
	void *attach_sel = objc.sel != NULL ? objc.sel("pixelBufferAttachmentsForColorSpaceProperties:") : NULL;
	void *format_cls, *dict_cls, *string_cls, *dict, *pool, *cfg;
	int node_props, still_props;
	char text[DESCRIPTION_MAX];

	if (colour_node == NULL || props_sel == NULL || attach_sel == NULL ||
	    !objc.responds(objc.object_class(colour_node), props_sel)) {
		return NULL;
	}
	format_cls = objc.get_class("BWVideoFormat");
	dict_cls = objc.get_class("NSMutableDictionary");
	string_cls = objc.get_class("NSString");
	if (format_cls == NULL || dict_cls == NULL || string_cls == NULL || !objc.responds(objc.object_class(format_cls), attach_sel)) {
		return NULL;
	}
	node_props = ((int (*)(void *, void *))objc.msg_send)(colour_node, props_sel);
	still_props = node_props;
	cfg = send0(colour_node, "configuration");
	if (cfg != NULL) {
		void *fw_sel = objc.sel("usesFirmwareStillImageOutput");
		void *force_sel = objc.sel("forceFirmwareStillImageOutputEnabled");
		void *bit10_sel = objc.sel("stillImageOutputRequires10BitPixelFormat");
		void *cfg_cls = objc.object_class(cfg);
		bool fw_still = (fw_sel != NULL && objc.responds(cfg_cls, fw_sel) &&
		    ((bool (*)(void *, void *))objc.msg_send)(cfg, fw_sel)) ||
		    (force_sel != NULL && objc.responds(cfg_cls, force_sel) &&
		    ((bool (*)(void *, void *))objc.msg_send)(cfg, force_sel));
		bool req10 = bit10_sel != NULL && objc.responds(cfg_cls, bit10_sel) &&
		    ((bool (*)(void *, void *))objc.msg_send)(cfg, bit10_sel);
		void *format_sel = objc.sel("clientVideoFormat");
		int format = format_sel != NULL && objc.responds(cfg_cls, format_sel) ?
		    ((int (*)(void *, void *))objc.msg_send)(cfg, format_sel) : 0;

		still_props = still_colour_properties(node_props, fw_still, video_range_format(format), req10);
		if (colour_logs < FORMAT_FAILURE_LOGS) {
			oneios_camera_say("colour: node %d, still %d (firmware still %d, 10 bits %d, client format %#x)", node_props,
			    still_props, fw_still, req10, (unsigned)format);
		}
	}
	dict = send0(send0(dict_cls, "alloc"), "init");      /* retained: the caller releases it (CFRelease) */
	pool = objc.pool_push != NULL ? objc.pool_push() : NULL;
	for (size_t i = 0; dict != NULL && i < count; i++) {
		int props = strcmp(outputs[i], "StillImage") == 0 || strcmp(outputs[i], "StillImageIntermediateTap") == 0 ? still_props : node_props;
		void *name = ((void *(*)(void *, void *, const char *))objc.msg_send)(string_cls, objc.sel("stringWithUTF8String:"), outputs[i]);
		void *expected;

		if (name == NULL || props == 0) {
			continue;
		}
		expected = ((void *(*)(void *, void *, int))objc.msg_send)(format_cls, attach_sel, props);
		if (expected == NULL) {
			continue;
		}
		((void (*)(void *, void *, void *, void *))objc.msg_send)(dict, objc.sel("setObject:forKey:"), expected, name);
		oneios_camera_learn_output_colour(name, expected);
		if (colour_logs < FORMAT_FAILURE_LOGS) {
			colour_logs++;
			oneios_camera_say("colour: %s: the node's properties %d: reported and tagged %s", outputs[i], props,
			    describe(expected, NULL, text, sizeof(text)));
		}
	}
	if (pool != NULL) {
		objc.pool_pop(pool);
	}
	return dict;
}

void
oneios_camera_learn_output_colours(void)
{
	static bool done;
	void *cls, *m;

	if (done || oneios_camera_off() || objc.get_class == NULL || objc.sel == NULL || objc.instance_method == NULL ||
	    objc.set_imp == NULL || objc.responds == NULL || objc.object_class == NULL || objc.msg_send == NULL) {
		return;
	}
	done = true;
	cls = objc.get_class("BWMultiStreamCameraSourceNode");
	m = cls != NULL ? objc.instance_method(cls, objc.sel("allocateOrReuseBufferPoolsFromSourceNode:")) : NULL;
	if (m != NULL) {
		orig_allocate_pools = (void *(*)(void *, void *, void *))objc.set_imp(m, (oneios_objc_imp_t)hook_allocate_pools);
	}
	oneios_camera_say("colour: output colours %s", orig_allocate_pools != NULL ?
	    "from the source node (allocateOrReuseBufferPoolsFromSourceNode: wrapped)" : "not learned (no allocateOrReuseBufferPoolsFromSourceNode:)");
}

/*
 * The plain photograph. iPhone Duo's list of abilities (AVCaptureSession.plist, V68) asks for Apple's photonic engine: raw
 * frames, a software ISP, Deep Fusion and learned noise reduction, a Live Photo's film and a HEIC file. Our frames are
 * pictures the phone's own camera has already developed, no raw one is ever made, and three parts of that engine are
 * hardware this machine does not have: the memory-to-memory scaler (NRFV4's PyramidStage_NRF: "_m2mController" nil,
 * -73339, so "Failed to setup resource coordinator -- all processing will fail!" after 20 s of setup), the Neural Engine
 * and the video encoder. The photograph asked for then never ended, and Camera kept its shutter and its camera switch off
 * ("Still image requests: 28 ... are still in flight"; S25, iOS 27.3 24C69, 2026-12-24).
 *
 * So the lists that cameracaptured makes, and sends to every app, say what this camera does. A source of
 * noise-reduction-and-fusion scheme 0 with no software ISP gets FigCaptureStillImageSinkPipeline, iOS's own pipeline for a
 * plain camera (_captureSession_createStillImageSinkPipelineSessionStorage: 3 and 4 are unified bracketing, 5 the
 * photonic engine); without HEIF, AVCapturePhotoOutput offers JPEG alone, which CMPhoto also writes in software. Camera asks
 * before it turns any of these on. Both lists pass one method each, and this library is loaded before the first is
 * made. The boot argument oneios-camera-photonic=1 leaves them alone.
 */
static void *(*orig_format_init)(void *, void *, CFDictionaryRef, uint32_t);
static void *(*orig_backing_init)(void *, void *, uint32_t, CFDictionaryRef, void *, void *, void *, void *, void *);

/* A source format's abilities that the plain pipeline has no part for, or whose hardware is missing. */
static const CFStringRef format_without[] = {
	/* the photonic engine and its raw frames */
	CFSTR("DeepFusionSupported"), CFSTR("LearnedFusionSupported"), CFSTR("LearnedFusionEnhancedResolutionSupported"),
	CFSTR("LearnedFusionUltraHighResolutionSupported"), CFSTR("AdaptiveFusionSupported"), CFSTR("LearnedNRSupported"),
	CFSTR("LearnedHRNRSupported"), CFSTR("DigitalFlashSupported"), CFSTR("DigitalFlashRawNightModeSupported"),
	CFSTR("DigitalFlashZeroShutterLagSupported"), CFSTR("ConfigureForDigitalFlashSupport"),
	CFSTR("ConfigureForSoftISPSupport"), CFSTR("SushiRawSupported"), CFSTR("SupportedRawPixelFormat"),
	CFSTR("SupportedDemosaicedRawPixelFormat"), CFSTR("InternalDemosaicedRawPixelFormat"),
	CFSTR("StillImageProcessingDimensionsByResolutionFlavor"), CFSTR("HighPhotoQualitySupported"),
	CFSTR("CaptureTimePhotoCurationSupported"), CFSTR("PersonalPhotographerSupported"),
	/* brackets of several exposures */
	CFSTR("HDRSupported"), CFSTR("GNRHDRSupported"), CFSTR("VideoHDRFusionSupported"), CFSTR("HDROriginalImageDeliverySupported"),
	CFSTR("SISSupported"), CFSTR("ConfigureForSISSupport"), CFSTR("StereoFusionSupported"), CFSTR("StereoPhotoCaptureSupported"),
	/* pictures kept from before the shutter: ours is made when it is asked for */
	CFSTR("ZeroShutterLagSupported"), CFSTR("ZeroShutterLagWithDepthSupported"), CFSTR("UltraHighResolutionZeroShutterLagSupported"),
	CFSTR("AutoFullFullUltraHighResolutionZeroShutterLagSupported"), CFSTR("ConfigureForUltraHighResolutionZeroShutterLagSupport"),
	CFSTR("ResponsiveShutterSupported"), CFSTR("DeferredPhotoProcessingSupported"),
	/* more pixels than the sensor's: they come out of the fusion */
	CFSTR("HighResStillImageWidth"), CFSTR("HighResStillImageHeight"),
	CFSTR("HighResStillImageDimensions"), CFSTR("StillImageEnhancedResByMaintainingSensorResolutionSupported"),
	/* the lens: the phone's camera has corrected its picture */
	CFSTR("IntelligentDistortionCorrectionSupported"), CFSTR("StillImageGDCSourceMode"),
	/* a style developed with the photograph (Neural Engine) */
	CFSTR("SmartStyleRenderingSupported"), CFSTR("SmartStyleBaseLookSupported"), CFSTR("SemanticStyleRenderingSupported"),
	CFSTR("TextureStyleSupported"), CFSTR("TextureStyleBaseLookSupported"),
	/* a Live Photo's film needs the video encoder */
	CFSTR("IrisSupported"),
};

/* The same for the camera as a whole. */
static const CFStringRef source_without[] = {
	CFSTR("HEIF"), CFSTR("HEVC"), CFSTR("PrefersHEVC"), CFSTR("SIS"), CFSTR("RedEyeReduction"), CFSTR("Flash"),
	CFSTR("DemosaicedRawConfigurationSupported"), CFSTR("CapturePipeliningSupported"),
};

static CFMutableDictionaryRef
copy_without(CFDictionaryRef from, const CFStringRef *keys, size_t count)
{
	CFMutableDictionaryRef d = CFDictionaryCreateMutableCopy(NULL, 0, from);

	for (size_t i = 0; d != NULL && i < count; i++) {
		CFDictionaryRemoveValue(d, keys[i]);
	}
	return d;
}

static void *
hook_format_init(void *self, void *cmd, CFDictionaryRef format, uint32_t pixel_format)
{
	const size_t n = sizeof(format_without) / sizeof(format_without[0]);
	CFMutableDictionaryRef plain;
	CFTypeRef fast;
	void *made;

	if (format == NULL || CFGetTypeID(format) != CFDictionaryGetTypeID() || (plain = copy_without(format, format_without, n)) == NULL) {
		return orig_format_init(self, cmd, format, pixel_format);
	}
	/* "ConfigureFor..." is read from here first */
	fast = CFDictionaryGetValue(plain, CFSTR("FastSwitchingConfiguration"));
	if (fast != NULL && CFGetTypeID(fast) == CFDictionaryGetTypeID()) {
		CFMutableDictionaryRef f = copy_without(fast, format_without, n);

		if (f != NULL) {
			CFDictionarySetValue(plain, CFSTR("FastSwitchingConfiguration"), f);
			CFRelease(f);
		}
	}
	made = orig_format_init(self, cmd, plain, pixel_format);
	CFRelease(plain);
	return made;
}

static void *
hook_backing_init(void *self, void *cmd, uint32_t media_type, CFDictionaryRef attributes, void *cached, void *formats, void *missing,
    void *synchronized, void *unsynchronized)
{
	CFMutableDictionaryRef plain;
	const int none = 0;
	CFNumberRef scheme;
	void *made;

	if (attributes == NULL || CFGetTypeID(attributes) != CFDictionaryGetTypeID() ||
	    (plain = copy_without(attributes, source_without, sizeof(source_without) / sizeof(source_without[0]))) == NULL) {
		return orig_backing_init(self, cmd, media_type, attributes, cached, formats, missing, synchronized, unsynchronized);
	}
	scheme = CFNumberCreate(NULL, kCFNumberIntType, &none);
	if (scheme != NULL) {
		CFDictionarySetValue(plain, CFSTR("StillImageNoiseReductionAndFusionScheme"), scheme);
		CFRelease(scheme);
	}
	CFDictionarySetValue(plain, CFSTR("SoftISP"), kCFBooleanFalse);
	made = orig_backing_init(self, cmd, media_type, plain, cached, formats, missing, synchronized, unsynchronized);
	CFRelease(plain);
	return made;
}

static void
oneios_camera_plain_photograph(void)
{
	static bool done;
	void *c, *format = NULL, *backing = NULL;

	if (done || oneios_camera_off() || boot_argument("oneios-camera-photonic=1") || objc.get_class == NULL ||
	    objc.sel == NULL || objc.instance_method == NULL || objc.set_imp == NULL) {
		return;
	}
	done = true;
	c = objc.get_class("FigCaptureSourceVideoFormat");
	if (c != NULL) {
		format = objc.instance_method(c, objc.sel("initWithFigCaptureStreamFormatDictionary:pixelFormatOverride:"));
	}
	c = objc.get_class("FigCaptureSourceBacking");
	if (c != NULL) {
		backing = objc.instance_method(c, objc.sel("initWithMediaType:attributes:cachedProperties:formats:missingFormatNames:"
		    "synchronizedStreamUniqueIDs:unsynchronizedStreamUniqueIDs:"));
	}
	/* both or neither: a plain source with the engine's formats is no camera iOS knows */
	if (format == NULL || backing == NULL) {
		oneios_camera_say("photograph: Apple's engine is left on (format list %s, source list %s)", format != NULL ? "found" :
		    "not found", backing != NULL ? "found" : "not found");
		return;
	}
	orig_format_init = (void *(*)(void *, void *, CFDictionaryRef, uint32_t))objc.set_imp(format, (oneios_objc_imp_t)hook_format_init);
	orig_backing_init = (void *(*)(void *, void *, uint32_t, CFDictionaryRef, void *, void *, void *, void *, void *))
	    objc.set_imp(backing, (oneios_objc_imp_t)hook_backing_init);
	oneios_camera_say("photograph: iOS's plain pipeline and JPEG (no photonic engine, Live Photo or HEIC: their hardware is missing)");
}

__attribute__((constructor))
static void
oneios_camera_load(void)
{
	oneios_camera_say("loaded (H9ISPCaptureDeviceCreate for CMCapture's vendor)%s", access(OFF_FILE, F_OK) == 0 ? "; off" : "");
	oneios_camera_disable_ane_smartstyle();
	oneios_camera_name_format_failures();
	oneios_camera_disable_pocket_detection();
	oneios_camera_disable_responsive_shutter();
	oneios_camera_disable_temporal_filter();
	oneios_camera_no_preview_depth();
	oneios_camera_plain_photograph();
	oneios_camera_plain_formats();
	oneios_camera_learn_output_colours();
}
