/*
 * SPDX-License-Identifier: MIT
 *
 * A camera frame into the buffer iOS asks for: turned, cropped to the buffer's shape and scaled. Plain C, tested on
 * the host (tests/test_picture.c).
 */
#ifndef ONEIOS_CAMERA_PICTURE_H
#define ONEIOS_CAMERA_PICTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "oneios_camera_abi.h"

/*
 * How far a frame is turned clockwise (0, 90, 180, 270) before it goes to iOS. `upright`: the frame header's
 * orientation, the clockwise turn that makes it upright on the screen it is shown on. `guest`: the clockwise turn iOS
 * itself gives the pictures of this port with the phone upright (README.md, "Which way up").
 */
unsigned oneios_camera_turn(unsigned upright, unsigned guest);
/*
 * Fills a two-plane 4:2:0 buffer (video_range: 420v's levels, else full range) or a BGRA buffer with the middle of the
 * turned picture, as much of it as has the buffer's shape, over `zoom`. A zoom below 1: all of the picture, black beside it.
 * Nearest pixel. 0, or -EINVAL.
 */
int oneios_camera_fill_nv12(const struct oneios_camera_frame *h, const uint8_t *picture, unsigned turn, double zoom, uint8_t *y,
    size_t y_stride, uint8_t *cbcr, size_t cbcr_stride, uint32_t width, uint32_t height, bool video_range);
/* The same picture with 10 bits a sample, in the upper bits of 16 (x420, xf20; `tall_chroma`: 4:2:2, x422 and xf22). Strides in bytes. */
int oneios_camera_fill_10bit(const struct oneios_camera_frame *h, const uint8_t *picture, unsigned turn, double zoom, uint8_t *y,
    size_t y_stride, uint8_t *cbcr, size_t cbcr_stride, uint32_t width, uint32_t height, bool video_range, bool tall_chroma);
int oneios_camera_fill_bgra(const struct oneios_camera_frame *h, const uint8_t *picture, unsigned turn, double zoom, uint8_t *bgra,
    size_t stride, uint32_t width, uint32_t height);

#endif
