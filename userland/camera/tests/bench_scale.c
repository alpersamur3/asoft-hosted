/*
 * SPDX-License-Identifier: MIT
 *
 * Standalone host benchmark for userland/camera/oneios_camera_scale.c.
 *
 * Build:
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -D_DEFAULT_SOURCE \
 *      -Iuserland/camera -Idrivers/camera \
 *      userland/camera/tests/bench_scale.c userland/camera/oneios_camera_scale.c \
 *      -o /tmp/bench_scale
 * Run:
 *   /tmp/bench_scale
 */
#include "OneiOSCamera.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
	SRC_W = 1920,
	SRC_H = 1080,
	DST_W = 1280,
	DST_H = 720,
	FRAMES = 100,
};

static volatile uint64_t g_sink;

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void *
xmalloc(size_t n)
{
	void *p = malloc(n);
	if (!p) {
		fprintf(stderr, "bench_scale: out of memory (%zu bytes)\n", n);
		exit(1);
	}
	return p;
}

int
main(void)
{
	const size_t src_bytes = (size_t)SRC_W * SRC_H * 3 / 2;
	uint8_t *src = xmalloc(src_bytes);
	for (size_t i = 0; i < (size_t)SRC_W * SRC_H; i++) {
		src[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
	}
	for (size_t i = (size_t)SRC_W * SRC_H; i < src_bytes; i++) {
		src[i] = (uint8_t)(64u + ((i * 17u) & 0x7fu));
	}

	struct oneios_camera_frame h;
	memset(&h, 0, sizeof h);
	h.width = SRC_W;
	h.height = SRC_H;
	h.stride = SRC_W;
	h.format = ONEIOS_CAMERA_NV12;

	uint8_t *nv12_y_720 = xmalloc((size_t)DST_W * DST_H);
	uint8_t *nv12_c_720 = xmalloc((size_t)DST_W * (DST_H / 2));
	uint8_t *nv12_y_1080 = xmalloc((size_t)SRC_W * SRC_H);
	uint8_t *nv12_c_1080 = xmalloc((size_t)SRC_W * (SRC_H / 2));
	uint8_t *p10_y_720 = xmalloc((size_t)DST_W * 2 * DST_H);
	uint8_t *p10_c_720 = xmalloc((size_t)DST_W * 2 * (DST_H / 2));
	uint8_t *bgra_720 = xmalloc((size_t)DST_W * 4 * DST_H);

	uint64_t acc = 0;

	/* (a) oneios_camera_scale_nv12: 1920x1080 -> 1280x720 full->video range */
	if (oneios_camera_scale_nv12(&h, src, nv12_y_720, DST_W, nv12_c_720, DST_W, DST_W, DST_H, true) != 0) {
		fprintf(stderr, "nv12 video failed\n");
		return 1;
	}
	double t0 = now_ms();
	for (int f = 0; f < FRAMES; f++) {
		int rc = oneios_camera_scale_nv12(&h, src, nv12_y_720, DST_W, nv12_c_720, DST_W, DST_W, DST_H, true);
		if (rc != 0) return 1;
		acc += nv12_y_720[f] + nv12_c_720[f];
	}
	double ms = now_ms() - t0;
	printf("BENCH camera_scale_nv12_1080p_to_720p_video: %.2f ms (%.1f fps)\n", ms, (double)FRAMES / (ms / 1000.0));

	/* (b) oneios_camera_scale_nv12: 1:1 1920x1080 full-range copy */
	if (oneios_camera_scale_nv12(&h, src, nv12_y_1080, SRC_W, nv12_c_1080, SRC_W, SRC_W, SRC_H, false) != 0) {
		fprintf(stderr, "nv12 1:1 failed\n");
		return 1;
	}
	t0 = now_ms();
	for (int f = 0; f < FRAMES; f++) {
		int rc = oneios_camera_scale_nv12(&h, src, nv12_y_1080, SRC_W, nv12_c_1080, SRC_W, SRC_W, SRC_H, false);
		if (rc != 0) return 1;
		acc += nv12_y_1080[f] + nv12_c_1080[f];
	}
	ms = now_ms() - t0;
	printf("BENCH camera_scale_nv12_1080p_1to1_full: %.2f ms (%.1f fps)\n", ms, (double)FRAMES / (ms / 1000.0));

	/* (c) oneios_camera_scale_10bit_range: 1920x1080 -> 1280x720 4:2:0 video range */
	if (oneios_camera_scale_10bit_range(&h, src, p10_y_720, (size_t)DST_W * 2, p10_c_720, (size_t)DST_W * 2, DST_W, DST_H, false, true) != 0) {
		fprintf(stderr, "10bit failed\n");
		return 1;
	}
	t0 = now_ms();
	for (int f = 0; f < FRAMES; f++) {
		int rc = oneios_camera_scale_10bit_range(&h, src, p10_y_720, (size_t)DST_W * 2, p10_c_720, (size_t)DST_W * 2, DST_W, DST_H, false, true);
		if (rc != 0) return 1;
		acc += p10_y_720[f] + p10_c_720[f];
	}
	ms = now_ms() - t0;
	printf("BENCH camera_scale_10bit_1080p_to_720p_video: %.2f ms (%.1f fps)\n", ms, (double)FRAMES / (ms / 1000.0));

	/* (d) oneios_camera_scale_bgra: 1920x1080 -> 1280x720 */
	if (oneios_camera_scale_bgra(&h, src, bgra_720, (size_t)DST_W * 4, DST_W, DST_H) != 0) {
		fprintf(stderr, "bgra failed\n");
		return 1;
	}
	t0 = now_ms();
	for (int f = 0; f < FRAMES; f++) {
		int rc = oneios_camera_scale_bgra(&h, src, bgra_720, (size_t)DST_W * 4, DST_W, DST_H);
		if (rc != 0) return 1;
		acc += bgra_720[f * 4];
	}
	ms = now_ms() - t0;
	printf("BENCH camera_scale_bgra_1080p_to_720p: %.2f ms (%.1f fps)\n", ms, (double)FRAMES / (ms / 1000.0));

	g_sink = acc;

	free(src);
	free(nv12_y_720);
	free(nv12_c_720);
	free(nv12_y_1080);
	free(nv12_c_1080);
	free(p10_y_720);
	free(p10_c_720);
	free(bgra_720);
	return 0;
}
