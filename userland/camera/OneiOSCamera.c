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
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <stdarg.h>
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
smartstyle_forced_on(void)
{
	char args[1024] = { 0 };
	size_t size = sizeof(args) - 1;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "oneios-camera-smartstyle=1") != NULL;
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
	if (node_props == 0) {
		return NULL;
	}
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
		if (fw_still && req10) {
			still_props = (node_props == 3 || node_props == 4 || node_props == 7 || node_props == 8) ? 3 : 1;
		}
	}
	dict = send0(send0(dict_cls, "alloc"), "init");      /* retained: the caller releases it (CFRelease) */
	pool = objc.pool_push != NULL ? objc.pool_push() : NULL;
	for (size_t i = 0; dict != NULL && i < count; i++) {
		int props = strcmp(outputs[i], "StillImage") == 0 ? still_props : node_props;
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
__attribute__((constructor))
static void
oneios_camera_load(void)
{
	oneios_camera_say("loaded (H9ISPCaptureDeviceCreate for CMCapture's vendor)%s", access(OFF_FILE, F_OK) == 0 ? "; off" : "");
	oneios_camera_disable_ane_smartstyle();
	oneios_camera_name_format_failures();
	oneios_camera_disable_pocket_detection();
	oneios_camera_disable_responsive_shutter();
	oneios_camera_learn_output_colours();
}
