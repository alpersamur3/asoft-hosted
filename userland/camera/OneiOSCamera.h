/*
 * SPDX-License-Identifier: MIT
 *
 * The capture plug-in's shared parts (OneiOSCamera.c): its log and its off switch. The device: OneiOSCaptureDevice.c.
 */
#ifndef ONEIOS_CAMERA_PLUGIN_H
#define ONEIOS_CAMERA_PLUGIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "oneios_camera_abi.h"

/* One line: "ONEIOS CAMERA: ios: ..." to the unified log, the console (the kernel's log, xnuhost.log on the phone)
 * and /private/var/oneios/log/camera.log, each where the process may write. */
void oneios_camera_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* /private/var/oneios/camera/off exists: the plug-in makes no device. */
bool oneios_camera_off(void);
/* Disable ANE-only SmartStyle / TextureStyle capability getters in CMCapture when the host has no Apple Neural Engine
 * (safe no-op if CMCapture classes are not loaded or oneios-camera-smartstyle=1 is in kern.bootargs). */
void oneios_camera_disable_ane_smartstyle(void);
/* Wrap -[BWNodeConnection resolveCommonBufferFormat] and +[BWVideoFormat formatByResolvingRequirements:printErrors:]
 * (answers unchanged) so a connection with no common format logs its nodes and requirements ("format: ..."). */
void oneios_camera_name_format_failures(void);
/* -[FigCaptureSourceVideoFormat isPocketDetectionSupported] -> NO when [CMSuppressionManager isAvailable] is not YES (the
 * Cover Sheet camera's BWPocketDetectionNode needs it; graph -12780 without). After oneios_camera_name_format_failures. */
void oneios_camera_disable_pocket_detection(void);
/* responsiveShutterSupported -> NO on the still pipeline configurations: their BWCompressedShotBufferNode keeps a ring
 * of CMPhoto-compressed sensor-raw frames, which the software ISP never writes. */
void oneios_camera_disable_responsive_shutter(void);
void oneios_camera_disable_temporal_filter(void);
/* No compressed pixel formats between the nodes: CoreVideo cannot make their buffers here. Same time. */
void oneios_camera_plain_formats(void);
/* The colour attachments the source node expects on an output's buffers (learned from the source node, oneios_camera_node_colour_info): the
 * stream reports them in VideoOutputsColorInfo and tags that output's frames with them. OneiOSCaptureDevice.c. */
void oneios_camera_learn_output_colour(const void *output, const void *attachments); /* CFStringRef, CFDictionaryRef */
/* Wrap -[BWMultiStreamCameraSourceNode allocateOrReuseBufferPoolsFromSourceNode:] so its node is known while it runs;
 * oneios_camera_node_colour_info() then gives that node's expected colour attachments of each named output whose
 * colour-space properties are not 0 (a retained CFDictionary keyed by output name, learned too), or NULL outside it.
 * After oneios_camera_name_format_failures. */
void oneios_camera_learn_output_colours(void);
const void *oneios_camera_node_colour_info(const char *const *outputs, size_t count);

/* Scales a frame's NV12 picture into a two-plane 4:2:0 buffer of any size (nearest pixel; video_range: 420v's
 * 16-235/240 levels), into a two-plane 10-bit buffer ('x420'/'xf20' 4:2:0, or 'x422'/'xf22' 4:2:2 with chroma_422;
 * video_range false = full range 0..1023, true = video range 64..940/960; the strides in bytes), or into a BGRA
 * buffer. 0, or -EINVAL. (oneios_camera_scale.c; the host tests run them.) */
int oneios_camera_scale_nv12(const struct oneios_camera_frame *h, const uint8_t *picture, uint8_t *y, size_t y_stride, uint8_t *cbcr,
    size_t cbcr_stride, uint32_t width, uint32_t height, bool video_range);
int oneios_camera_scale_10bit(const struct oneios_camera_frame *h, const uint8_t *picture, uint8_t *y, size_t y_stride, uint8_t *cbcr,
    size_t cbcr_stride, uint32_t width, uint32_t height, bool chroma_422);
int oneios_camera_scale_10bit_range(const struct oneios_camera_frame *h, const uint8_t *picture, uint8_t *y, size_t y_stride, uint8_t *cbcr,
    size_t cbcr_stride, uint32_t width, uint32_t height, bool chroma_422, bool video_range);
int oneios_camera_scale_bgra(const struct oneios_camera_frame *h, const uint8_t *picture, uint8_t *bgra, size_t stride, uint32_t width,
    uint32_t height);

#endif
