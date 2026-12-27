/*
 * SPDX-License-Identifier: MIT
 *
 * One camera, several streams: who reads the kernel's camera and who gets the frames. The kernel has one client and
 * the phone's front camera stands for both front cameras of a foldable iPhone, which may run at the same time.
 *
 * The camera is open only while a stream runs: the first start opens it, the last stop closes it before it returns.
 * A stream that gets no frame (no permission, another app has the camera, the app is behind another one) gets black
 * pictures instead, so nothing in iOS waits for the camera. Plain C, tested on the host (tests/test_feed.c).
 */
#ifndef ONEIOS_CAMERA_FEED_H
#define ONEIOS_CAMERA_FEED_H

#include <stdbool.h>
#include <stdint.h>
#include "oneios_camera_abi.h"

/* A frame for a stream; `black`: ours, there is none from the camera. header->time only rises for one stream. Called
 * on a thread of the feed, one call at a time for each stream. */
typedef void (*oneios_feed_give)(void *stream, const struct oneios_camera_frame *header, const uint8_t *picture, bool black);

/* The stream runs: frames of the camera `role`, asked for at width x height. Of two roles at once the later start wins and the
 * other stream gets black pictures. False: too many streams, or no thread. */
bool oneios_feed_start(void *stream, uint32_t role, uint32_t width, uint32_t height, oneios_feed_give give);
/* The stream stops: no call of its `give` after this returns (but the one this is called from). */
void oneios_feed_stop(void *stream);

#endif
