/*
 * SPDX-License-Identifier: MIT
 *
 * oneios_camera_picture.h. A turn by a multiple of 90 degrees keeps rows and columns apart, so the place of a source
 * pixel is the sum of one number from the target's column and one from its row; both are worked out once per picture.
 */
#include "oneios_camera_picture.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

unsigned
oneios_camera_turn(unsigned upright, unsigned guest)
{
	return ((upright % 360 + 360 - guest % 360) % 360 + 45) / 90 % 4 * 90;
}

struct axes {
	uint32_t *column, *row;         /* offsets into the source plane */
};

static uint32_t
source_offset(bool is_row, bool reversed, uint32_t at, uint32_t length, uint32_t step, uint32_t stride)
{
	at = at < length ? at : length - 1;
	at = reversed ? length - 1 - at : at;
	return is_row ? at * stride : at * step;
}

/* One plane of sw x sh samples (`step` bytes apart, rows `stride` apart) for a target of width x height samples. */
static bool
axes_make(struct axes *a, uint32_t sw, uint32_t sh, uint32_t step, uint32_t stride, unsigned turn, double zoom, uint32_t width,
    uint32_t height)
{
	bool sideways = turn == 90 || turn == 270;
	double tw = sideways ? sh : sw, th = sideways ? sw : sh;        /* the turned picture */
	double scale = tw / width < th / height ? tw / width : th / height, x0, y0;

	scale /= zoom > 1 ? zoom : 1;
	x0 = (tw - scale * width) / 2;
	y0 = (th - scale * height) / 2;
	a->column = malloc(sizeof(uint32_t) * ((size_t)width + height));
	if (a->column == NULL) {
		return false;
	}
	a->row = a->column + width;
	/* Turned clockwise, a point (x, y) of the picture comes from: 90 (y, sh-1-x), 180 (sw-1-x, sh-1-y), 270 (sw-1-y, x). */
	for (uint32_t x = 0; x < width; x++) {
		a->column[x] = source_offset(sideways, turn == 90 || turn == 180, (uint32_t)(x0 + (x + 0.5) * scale), sideways ? sh : sw,
		    step, stride);
	}
	for (uint32_t y = 0; y < height; y++) {
		a->row[y] = source_offset(!sideways, turn == 180 || turn == 270, (uint32_t)(y0 + (y + 0.5) * scale), sideways ? sw : sh,
		    step, stride);
	}
	return true;
}

/* The part of a width x height buffer that all of the turned picture takes: in the middle, even numbers. */
static void
whole_place(const struct oneios_camera_frame *h, unsigned turn, uint32_t width, uint32_t height, uint32_t *x, uint32_t *y, uint32_t *w,
    uint32_t *hh)
{
	bool sideways = turn == 90 || turn == 270;
	uint64_t tw = sideways ? h->height : h->width, th = sideways ? h->width : h->height;

	*w = width;
	*hh = height;
	if (tw * height < th * width) {
		*w = (uint32_t)(tw * height / th) & ~1u;
	} else if (tw * height > th * width) {
		*hh = (uint32_t)(th * width / tw) & ~1u;
	}
	*w = *w < 2 ? 2 : *w;
	*hh = *hh < 2 ? 2 : *hh;
	*x = (width - *w) / 4 * 2;
	*y = (height - *hh) / 4 * 2;
}

int
oneios_camera_fill_nv12(const struct oneios_camera_frame *h, const uint8_t *picture, unsigned turn, double zoom, uint8_t *y,
    size_t y_stride, uint8_t *cbcr, size_t cbcr_stride, uint32_t width, uint32_t height, bool video_range)
{
	const uint8_t *chroma = picture + (size_t)h->stride * h->height;
	uint8_t luma_level[256], chroma_level[256];
	struct axes a;

	if (width < 2 || height < 2 || width > 16384 || height > 16384 || y_stride < width || cbcr_stride < (width & ~1u)) {
		return -EINVAL;
	}
	if (zoom < 1) {
		uint32_t px, py, pw, ph;

		whole_place(h, turn, width, height, &px, &py, &pw, &ph);
		for (uint32_t row = 0; row < height && (pw != width || ph != height); row++) {
			memset(y + row * y_stride, video_range ? 16 : 0, width);
			if (row < height / 2) {
				memset(cbcr + row * cbcr_stride, 128, width & ~1u);
			}
		}
		return oneios_camera_fill_nv12(h, picture, turn, 1, y + py * y_stride + px, y_stride, cbcr + py / 2 * cbcr_stride + px,
		    cbcr_stride, pw, ph, video_range);
	}
	for (unsigned i = 0; i < 256; i++) {
		luma_level[i] = video_range ? (uint8_t)(16 + (i * 219 + 127) / 255) : (uint8_t)i;
		chroma_level[i] = video_range ? (uint8_t)(16 + (i * 224 + 127) / 255) : (uint8_t)i;
	}
	if (!axes_make(&a, h->width, h->height, 1, h->stride, turn, zoom, width, height)) {
		return -ENOMEM;
	}
	for (uint32_t row = 0; row < height; row++) {
		const uint8_t *src = picture + a.row[row];
		uint8_t *dst = y + row * y_stride;

		for (uint32_t x = 0; x < width; x++) {
			dst[x] = luma_level[src[a.column[x]]];
		}
	}
	free(a.column);
	if (!axes_make(&a, h->width / 2, h->height / 2, 2, h->stride, turn, zoom, width / 2, height / 2)) {
		return -ENOMEM;
	}
	for (uint32_t row = 0; row < height / 2; row++) {
		const uint8_t *src = chroma + a.row[row];
		uint8_t *dst = cbcr + row * cbcr_stride;

		for (uint32_t x = 0; x < width / 2; x++) {
			dst[2 * x] = chroma_level[src[a.column[x]]];
			dst[2 * x + 1] = chroma_level[src[a.column[x] + 1]];
		}
	}
	free(a.column);
	return 0;
}

static inline uint8_t
clamp8(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

int
oneios_camera_fill_bgra(const struct oneios_camera_frame *h, const uint8_t *picture, unsigned turn, double zoom, uint8_t *bgra,
    size_t stride, uint32_t width, uint32_t height)
{
	const uint8_t *chroma = picture + (size_t)h->stride * h->height;
	struct axes a, c;

	if (width < 1 || height < 1 || width > 16384 || height > 16384 || stride < (size_t)width * 4) {
		return -EINVAL;
	}
	if (zoom < 1 && width > 1 && height > 1) {
		uint32_t px, py, pw, ph;

		whole_place(h, turn, width, height, &px, &py, &pw, &ph);
		for (uint32_t row = 0; row < height && (pw != width || ph != height); row++) {
			for (uint32_t x = 0; x < width; x++) {
				memcpy(bgra + row * stride + 4 * (size_t)x, (const uint8_t[4]){ 0, 0, 0, 255 }, 4);
			}
		}
		return oneios_camera_fill_bgra(h, picture, turn, 1, bgra + py * stride + 4 * (size_t)px, stride, pw, ph);
	}
	if (!axes_make(&a, h->width, h->height, 1, h->stride, turn, zoom, width, height)) {
		return -ENOMEM;
	}
	if (!axes_make(&c, h->width / 2, h->height / 2, 2, h->stride, turn, zoom, width, height)) {
		free(a.column);
		return -ENOMEM;
	}
	for (uint32_t row = 0; row < height; row++) {
		const uint8_t *ys = picture + a.row[row], *cs = chroma + c.row[row];
		uint8_t *dst = bgra + row * stride;

		for (uint32_t x = 0; x < width; x++) {
			int Y = ys[a.column[x]], cb = cs[c.column[x]] - 128, cr = cs[c.column[x] + 1] - 128;    /* BT.601 full range */

			dst[4 * x + 0] = clamp8(Y + (1772 * cb) / 1000);
			dst[4 * x + 1] = clamp8(Y - (344 * cb + 714 * cr) / 1000);
			dst[4 * x + 2] = clamp8(Y + (1402 * cr) / 1000);
			dst[4 * x + 3] = 255;
		}
	}
	free(a.column);
	free(c.column);
	return 0;
}

/* One 8-bit row, written in the first half of its 16-bit row, widened in place from its end. */
static void
widen(uint8_t *row, uint32_t samples, bool video_range)
{
	for (uint32_t i = samples; i-- > 0;) {
		uint16_t v = (uint16_t)(row[i] << 8 | (video_range ? 0 : row[i] & 0xc0));

		memcpy(row + 2 * (size_t)i, &v, sizeof(v));
	}
}

int
oneios_camera_fill_10bit(const struct oneios_camera_frame *h, const uint8_t *picture, unsigned turn, double zoom, uint8_t *y,
    size_t y_stride, uint8_t *cbcr, size_t cbcr_stride, uint32_t width, uint32_t height, bool video_range, bool tall_chroma)
{
	uint32_t across = (width + 1) / 2 * 2, rows = (height + 1) / 2;
	int e;

	if (y_stride < 2 * (size_t)width || cbcr_stride < 2 * (size_t)across) {
		return -EINVAL;
	}
	if ((e = oneios_camera_fill_nv12(h, picture, turn, zoom, y, y_stride, cbcr, cbcr_stride, width, height, video_range)) != 0) {
		return e;
	}
	for (uint32_t r = 0; r < height; r++) {
		widen(y + r * y_stride, width, video_range);
	}
	for (uint32_t r = 0; r < rows; r++) {
		widen(cbcr + r * cbcr_stride, across, video_range);
	}
	for (uint32_t r = tall_chroma ? height : 0; r-- > 0;) {
		if (r != r / 2) {
			memcpy(cbcr + r * cbcr_stride, cbcr + (r / 2) * cbcr_stride, 2 * (size_t)across);
		}
	}
	return 0;
}
