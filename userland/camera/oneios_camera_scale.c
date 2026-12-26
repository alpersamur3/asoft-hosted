/*
 * SPDX-License-Identifier: MIT
 *
 * The capture plug-in's scalers (OneiOSCamera.h): the kernel's NV12 frame (BT.601 full range) into the buffer of the
 * pool the capture graph gave an output, nearest pixel. Plain C, so the host tests (tests/test_formats.c) run them.
 * Uses 1:1 contiguous/row copies, static range LUTs, precomputed horizontal index maps (with exact zero-division DDA
 * fallback for >4096-wide frames), and 16.16 fixed-point YUV->BGRA with chroma reuse to avoid burning CPU during live
 * preview.
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "OneiOSCamera.h"

#define SCALE_XMAP_MAX 4096u

/* Full-range [0..255] -> BT.601 video-range luma [16..235] and chroma [16..240]. */
static const uint8_t k_nv12_y_video[256] = {
	 16,  16,  17,  18,  19,  20,  21,  22,  22,  23,  24,  25,  26,  27,  28,  28,
	 29,  30,  31,  32,  33,  34,  34,  35,  36,  37,  38,  39,  40,  40,  41,  42,
	 43,  44,  45,  46,  46,  47,  48,  49,  50,  51,  52,  52,  53,  54,  55,  56,
	 57,  58,  58,  59,  60,  61,  62,  63,  64,  64,  65,  66,  67,  68,  69,  70,
	 70,  71,  72,  73,  74,  75,  76,  76,  77,  78,  79,  80,  81,  82,  82,  83,
	 84,  85,  86,  87,  88,  89,  89,  90,  91,  92,  93,  94,  95,  95,  96,  97,
	 98,  99, 100, 101, 101, 102, 103, 104, 105, 106, 107, 107, 108, 109, 110, 111,
	112, 113, 113, 114, 115, 116, 117, 118, 119, 119, 120, 121, 122, 123, 124, 125,
	125, 126, 127, 128, 129, 130, 131, 131, 132, 133, 134, 135, 136, 137, 137, 138,
	139, 140, 141, 142, 143, 143, 144, 145, 146, 147, 148, 149, 149, 150, 151, 152,
	153, 154, 155, 155, 156, 157, 158, 159, 160, 161, 162, 162, 163, 164, 165, 166,
	167, 168, 168, 169, 170, 171, 172, 173, 174, 174, 175, 176, 177, 178, 179, 180,
	180, 181, 182, 183, 184, 185, 186, 186, 187, 188, 189, 190, 191, 192, 192, 193,
	194, 195, 196, 197, 198, 198, 199, 200, 201, 202, 203, 204, 204, 205, 206, 207,
	208, 209, 210, 210, 211, 212, 213, 214, 215, 216, 216, 217, 218, 219, 220, 221,
	222, 222, 223, 224, 225, 226, 227, 228, 228, 229, 230, 231, 232, 233, 234, 235,
};

static const uint8_t k_nv12_c_video[256] = {
	 16,  16,  17,  18,  19,  20,  21,  22,  23,  23,  24,  25,  26,  27,  28,  29,
	 30,  30,  31,  32,  33,  34,  35,  36,  37,  37,  38,  39,  40,  41,  42,  43,
	 44,  44,  45,  46,  47,  48,  49,  50,  51,  52,  52,  53,  54,  55,  56,  57,
	 58,  59,  59,  60,  61,  62,  63,  64,  65,  66,  66,  67,  68,  69,  70,  71,
	 72,  73,  73,  74,  75,  76,  77,  78,  79,  80,  81,  81,  82,  83,  84,  85,
	 86,  87,  88,  88,  89,  90,  91,  92,  93,  94,  95,  95,  96,  97,  98,  99,
	100, 101, 102, 102, 103, 104, 105, 106, 107, 108, 109, 109, 110, 111, 112, 113,
	114, 115, 116, 117, 117, 118, 119, 120, 121, 122, 123, 124, 124, 125, 126, 127,
	128, 129, 130, 131, 131, 132, 133, 134, 135, 136, 137, 138, 138, 139, 140, 141,
	142, 143, 144, 145, 146, 146, 147, 148, 149, 150, 151, 152, 153, 153, 154, 155,
	156, 157, 158, 159, 160, 160, 161, 162, 163, 164, 165, 166, 167, 167, 168, 169,
	170, 171, 172, 173, 174, 174, 175, 176, 177, 178, 179, 180, 181, 182, 182, 183,
	184, 185, 186, 187, 188, 189, 189, 190, 191, 192, 193, 194, 195, 196, 196, 197,
	198, 199, 200, 201, 202, 203, 203, 204, 205, 206, 207, 208, 209, 210, 211, 211,
	212, 213, 214, 215, 216, 217, 218, 218, 219, 220, 221, 222, 223, 224, 225, 225,
	226, 227, 228, 229, 230, 231, 232, 232, 233, 234, 235, 236, 237, 238, 239, 240,
};

/* Top 10 bits of a little-endian 16-bit word: video range Y 64-940, CbCr 64-960; full range 0-1023. */
static const uint16_t k_10bit_y_video[256] = {
	0x1000u, 0x10c0u, 0x1180u, 0x1280u, 0x1340u, 0x1440u, 0x1500u, 0x1600u,
	0x16c0u, 0x1780u, 0x1880u, 0x1940u, 0x1a40u, 0x1b00u, 0x1c00u, 0x1cc0u,
	0x1d80u, 0x1e80u, 0x1f40u, 0x2040u, 0x2100u, 0x2200u, 0x22c0u, 0x23c0u,
	0x2480u, 0x2540u, 0x2640u, 0x2700u, 0x2800u, 0x28c0u, 0x29c0u, 0x2a80u,
	0x2b40u, 0x2c40u, 0x2d00u, 0x2e00u, 0x2ec0u, 0x2fc0u, 0x3080u, 0x3140u,
	0x3240u, 0x3300u, 0x3400u, 0x34c0u, 0x35c0u, 0x3680u, 0x3780u, 0x3840u,
	0x3900u, 0x3a00u, 0x3ac0u, 0x3bc0u, 0x3c80u, 0x3d80u, 0x3e40u, 0x3f00u,
	0x4000u, 0x40c0u, 0x41c0u, 0x4280u, 0x4380u, 0x4440u, 0x4500u, 0x4600u,
	0x46c0u, 0x47c0u, 0x4880u, 0x4980u, 0x4a40u, 0x4b40u, 0x4c00u, 0x4cc0u,
	0x4dc0u, 0x4e80u, 0x4f80u, 0x5040u, 0x5140u, 0x5200u, 0x52c0u, 0x53c0u,
	0x5480u, 0x5580u, 0x5640u, 0x5740u, 0x5800u, 0x5900u, 0x59c0u, 0x5a80u,
	0x5b80u, 0x5c40u, 0x5d40u, 0x5e00u, 0x5f00u, 0x5fc0u, 0x6080u, 0x6180u,
	0x6240u, 0x6340u, 0x6400u, 0x6500u, 0x65c0u, 0x6680u, 0x6780u, 0x6840u,
	0x6940u, 0x6a00u, 0x6b00u, 0x6bc0u, 0x6cc0u, 0x6d80u, 0x6e40u, 0x6f40u,
	0x7000u, 0x7100u, 0x71c0u, 0x72c0u, 0x7380u, 0x7440u, 0x7540u, 0x7600u,
	0x7700u, 0x77c0u, 0x78c0u, 0x7980u, 0x7a40u, 0x7b40u, 0x7c00u, 0x7d00u,
	0x7dc0u, 0x7ec0u, 0x7f80u, 0x8080u, 0x8140u, 0x8200u, 0x8300u, 0x83c0u,
	0x84c0u, 0x8580u, 0x8680u, 0x8740u, 0x8800u, 0x8900u, 0x89c0u, 0x8ac0u,
	0x8b80u, 0x8c80u, 0x8d40u, 0x8e00u, 0x8f00u, 0x8fc0u, 0x90c0u, 0x9180u,
	0x9280u, 0x9340u, 0x9440u, 0x9500u, 0x95c0u, 0x96c0u, 0x9780u, 0x9880u,
	0x9940u, 0x9a40u, 0x9b00u, 0x9bc0u, 0x9cc0u, 0x9d80u, 0x9e80u, 0x9f40u,
	0xa040u, 0xa100u, 0xa200u, 0xa2c0u, 0xa380u, 0xa480u, 0xa540u, 0xa640u,
	0xa700u, 0xa800u, 0xa8c0u, 0xa980u, 0xaa80u, 0xab40u, 0xac40u, 0xad00u,
	0xae00u, 0xaec0u, 0xaf80u, 0xb080u, 0xb140u, 0xb240u, 0xb300u, 0xb400u,
	0xb4c0u, 0xb5c0u, 0xb680u, 0xb740u, 0xb840u, 0xb900u, 0xba00u, 0xbac0u,
	0xbbc0u, 0xbc80u, 0xbd40u, 0xbe40u, 0xbf00u, 0xc000u, 0xc0c0u, 0xc1c0u,
	0xc280u, 0xc340u, 0xc440u, 0xc500u, 0xc600u, 0xc6c0u, 0xc7c0u, 0xc880u,
	0xc980u, 0xca40u, 0xcb00u, 0xcc00u, 0xccc0u, 0xcdc0u, 0xce80u, 0xcf80u,
	0xd040u, 0xd100u, 0xd200u, 0xd2c0u, 0xd3c0u, 0xd480u, 0xd580u, 0xd640u,
	0xd700u, 0xd800u, 0xd8c0u, 0xd9c0u, 0xda80u, 0xdb80u, 0xdc40u, 0xdd40u,
	0xde00u, 0xdec0u, 0xdfc0u, 0xe080u, 0xe180u, 0xe240u, 0xe340u, 0xe400u,
	0xe4c0u, 0xe5c0u, 0xe680u, 0xe780u, 0xe840u, 0xe940u, 0xea00u, 0xeb00u,
};

static const uint16_t k_10bit_c_video[256] = {
	0x1000u, 0x10c0u, 0x11c0u, 0x1280u, 0x1380u, 0x1440u, 0x1540u, 0x1600u,
	0x1700u, 0x17c0u, 0x18c0u, 0x1980u, 0x1a80u, 0x1b40u, 0x1c40u, 0x1d00u,
	0x1e00u, 0x1ec0u, 0x1fc0u, 0x2080u, 0x2180u, 0x2240u, 0x2340u, 0x2400u,
	0x2500u, 0x25c0u, 0x26c0u, 0x2780u, 0x2880u, 0x2940u, 0x2a40u, 0x2b00u,
	0x2c00u, 0x2cc0u, 0x2dc0u, 0x2e80u, 0x2f80u, 0x3080u, 0x3140u, 0x3240u,
	0x3300u, 0x3400u, 0x34c0u, 0x35c0u, 0x3680u, 0x3780u, 0x3840u, 0x3940u,
	0x3a00u, 0x3b00u, 0x3bc0u, 0x3cc0u, 0x3d80u, 0x3e80u, 0x3f40u, 0x4040u,
	0x4100u, 0x4200u, 0x42c0u, 0x43c0u, 0x4480u, 0x4580u, 0x4640u, 0x4740u,
	0x4800u, 0x4900u, 0x49c0u, 0x4ac0u, 0x4b80u, 0x4c80u, 0x4d40u, 0x4e40u,
	0x4f00u, 0x5000u, 0x5100u, 0x51c0u, 0x52c0u, 0x5380u, 0x5480u, 0x5540u,
	0x5640u, 0x5700u, 0x5800u, 0x58c0u, 0x59c0u, 0x5a80u, 0x5b80u, 0x5c40u,
	0x5d40u, 0x5e00u, 0x5f00u, 0x5fc0u, 0x60c0u, 0x6180u, 0x6280u, 0x6340u,
	0x6440u, 0x6500u, 0x6600u, 0x66c0u, 0x67c0u, 0x6880u, 0x6980u, 0x6a40u,
	0x6b40u, 0x6c00u, 0x6d00u, 0x6dc0u, 0x6ec0u, 0x6f80u, 0x7080u, 0x7180u,
	0x7240u, 0x7340u, 0x7400u, 0x7500u, 0x75c0u, 0x76c0u, 0x7780u, 0x7880u,
	0x7940u, 0x7a40u, 0x7b00u, 0x7c00u, 0x7cc0u, 0x7dc0u, 0x7e80u, 0x7f80u,
	0x8040u, 0x8140u, 0x8200u, 0x8300u, 0x83c0u, 0x84c0u, 0x8580u, 0x8680u,
	0x8740u, 0x8840u, 0x8900u, 0x8a00u, 0x8ac0u, 0x8bc0u, 0x8c80u, 0x8d80u,
	0x8e40u, 0x8f40u, 0x9040u, 0x9100u, 0x9200u, 0x92c0u, 0x93c0u, 0x9480u,
	0x9580u, 0x9640u, 0x9740u, 0x9800u, 0x9900u, 0x99c0u, 0x9ac0u, 0x9b80u,
	0x9c80u, 0x9d40u, 0x9e40u, 0x9f00u, 0xa000u, 0xa0c0u, 0xa1c0u, 0xa280u,
	0xa380u, 0xa440u, 0xa540u, 0xa600u, 0xa700u, 0xa7c0u, 0xa8c0u, 0xa980u,
	0xaa80u, 0xab40u, 0xac40u, 0xad00u, 0xae00u, 0xaec0u, 0xafc0u, 0xb0c0u,
	0xb180u, 0xb280u, 0xb340u, 0xb440u, 0xb500u, 0xb600u, 0xb6c0u, 0xb7c0u,
	0xb880u, 0xb980u, 0xba40u, 0xbb40u, 0xbc00u, 0xbd00u, 0xbdc0u, 0xbec0u,
	0xbf80u, 0xc080u, 0xc140u, 0xc240u, 0xc300u, 0xc400u, 0xc4c0u, 0xc5c0u,
	0xc680u, 0xc780u, 0xc840u, 0xc940u, 0xca00u, 0xcb00u, 0xcbc0u, 0xccc0u,
	0xcd80u, 0xce80u, 0xcf40u, 0xd040u, 0xd140u, 0xd200u, 0xd300u, 0xd3c0u,
	0xd4c0u, 0xd580u, 0xd680u, 0xd740u, 0xd840u, 0xd900u, 0xda00u, 0xdac0u,
	0xdbc0u, 0xdc80u, 0xdd80u, 0xde40u, 0xdf40u, 0xe000u, 0xe100u, 0xe1c0u,
	0xe2c0u, 0xe380u, 0xe480u, 0xe540u, 0xe640u, 0xe700u, 0xe800u, 0xe8c0u,
	0xe9c0u, 0xea80u, 0xeb80u, 0xec40u, 0xed40u, 0xee00u, 0xef00u, 0xf000u,
};

static const uint16_t k_10bit_full[256] = {
	0x0000u, 0x0100u, 0x0200u, 0x0300u, 0x0400u, 0x0500u, 0x0600u, 0x0700u,
	0x0800u, 0x0900u, 0x0a00u, 0x0b00u, 0x0c00u, 0x0d00u, 0x0e00u, 0x0f00u,
	0x1000u, 0x1100u, 0x1200u, 0x1300u, 0x1400u, 0x1500u, 0x1600u, 0x1700u,
	0x1800u, 0x1900u, 0x1a00u, 0x1b00u, 0x1c00u, 0x1d00u, 0x1e00u, 0x1f00u,
	0x2000u, 0x2100u, 0x2200u, 0x2300u, 0x2400u, 0x2500u, 0x2600u, 0x2700u,
	0x2800u, 0x2900u, 0x2a00u, 0x2b00u, 0x2c00u, 0x2d00u, 0x2e00u, 0x2f00u,
	0x3000u, 0x3100u, 0x3200u, 0x3300u, 0x3400u, 0x3500u, 0x3600u, 0x3700u,
	0x3800u, 0x3900u, 0x3a00u, 0x3b00u, 0x3c00u, 0x3d00u, 0x3e00u, 0x3f00u,
	0x4000u, 0x4100u, 0x4200u, 0x4300u, 0x4400u, 0x4500u, 0x4600u, 0x4700u,
	0x4800u, 0x4900u, 0x4a00u, 0x4b00u, 0x4c00u, 0x4d00u, 0x4e00u, 0x4f00u,
	0x5000u, 0x5100u, 0x5200u, 0x5300u, 0x5400u, 0x5540u, 0x5640u, 0x5740u,
	0x5840u, 0x5940u, 0x5a40u, 0x5b40u, 0x5c40u, 0x5d40u, 0x5e40u, 0x5f40u,
	0x6040u, 0x6140u, 0x6240u, 0x6340u, 0x6440u, 0x6540u, 0x6640u, 0x6740u,
	0x6840u, 0x6940u, 0x6a40u, 0x6b40u, 0x6c40u, 0x6d40u, 0x6e40u, 0x6f40u,
	0x7040u, 0x7140u, 0x7240u, 0x7340u, 0x7440u, 0x7540u, 0x7640u, 0x7740u,
	0x7840u, 0x7940u, 0x7a40u, 0x7b40u, 0x7c40u, 0x7d40u, 0x7e40u, 0x7f40u,
	0x8040u, 0x8140u, 0x8240u, 0x8340u, 0x8440u, 0x8540u, 0x8640u, 0x8740u,
	0x8840u, 0x8940u, 0x8a40u, 0x8b40u, 0x8c40u, 0x8d40u, 0x8e40u, 0x8f40u,
	0x9040u, 0x9140u, 0x9240u, 0x9340u, 0x9440u, 0x9540u, 0x9640u, 0x9740u,
	0x9840u, 0x9940u, 0x9a40u, 0x9b40u, 0x9c40u, 0x9d40u, 0x9e40u, 0x9f40u,
	0xa040u, 0xa140u, 0xa240u, 0xa340u, 0xa440u, 0xa540u, 0xa640u, 0xa740u,
	0xa840u, 0xa940u, 0xaa80u, 0xab80u, 0xac80u, 0xad80u, 0xae80u, 0xaf80u,
	0xb080u, 0xb180u, 0xb280u, 0xb380u, 0xb480u, 0xb580u, 0xb680u, 0xb780u,
	0xb880u, 0xb980u, 0xba80u, 0xbb80u, 0xbc80u, 0xbd80u, 0xbe80u, 0xbf80u,
	0xc080u, 0xc180u, 0xc280u, 0xc380u, 0xc480u, 0xc580u, 0xc680u, 0xc780u,
	0xc880u, 0xc980u, 0xca80u, 0xcb80u, 0xcc80u, 0xcd80u, 0xce80u, 0xcf80u,
	0xd080u, 0xd180u, 0xd280u, 0xd380u, 0xd480u, 0xd580u, 0xd680u, 0xd780u,
	0xd880u, 0xd980u, 0xda80u, 0xdb80u, 0xdc80u, 0xdd80u, 0xde80u, 0xdf80u,
	0xe080u, 0xe180u, 0xe280u, 0xe380u, 0xe480u, 0xe580u, 0xe680u, 0xe780u,
	0xe880u, 0xe980u, 0xea80u, 0xeb80u, 0xec80u, 0xed80u, 0xee80u, 0xef80u,
	0xf080u, 0xf180u, 0xf280u, 0xf380u, 0xf480u, 0xf580u, 0xf680u, 0xf780u,
	0xf880u, 0xf980u, 0xfa80u, 0xfb80u, 0xfc80u, 0xfd80u, 0xfe80u, 0xffc0u,
};

static inline uint8_t
clamp8(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

static inline bool
src_valid(const struct oneios_camera_frame *h, const uint8_t *picture)
{
	return h != NULL && picture != NULL && h->width >= 2 && h->height >= 2 && h->stride >= h->width;
}

static inline void
store_le16(uint8_t *dst, uint16_t v)
{
	dst[0] = (uint8_t)v;
	dst[1] = (uint8_t)(v >> 8);
}

static void
build_xmap(uint16_t *map, uint32_t dst_w, uint32_t src_w, uint32_t scale)
{
	uint32_t xq = src_w / dst_w, xr = src_w % dst_w;
	uint32_t sx = 0, xerr = 0;

	for (uint32_t x = 0; x < dst_w; x++) {
		map[x] = (uint16_t)(sx * scale);
		sx += xq;
		xerr += xr;
		if (xerr >= dst_w) {
			xerr -= dst_w;
			sx++;
		}
	}
}

int
oneios_camera_scale_nv12(const struct oneios_camera_frame *h, const uint8_t *picture, uint8_t *y, size_t y_stride, uint8_t *cbcr,
    size_t cbcr_stride, uint32_t width, uint32_t height, bool video_range)
{
	const uint8_t *src_c;
	uint32_t src_w, src_h, src_cw, src_ch, dst_cw, dst_ch;

	if (!src_valid(h, picture) || y == NULL || cbcr == NULL || width < 2 || height < 2 || y_stride < width || cbcr_stride < width) {
		return -EINVAL;
	}
	src_w = h->width;
	src_h = h->height;
	src_c = picture + (size_t)h->stride * src_h;
	src_cw = src_w / 2;
	src_ch = src_h / 2;
	dst_cw = width / 2;
	dst_ch = height / 2;

	if (!video_range && width == src_w && height == src_h) {
		if (y_stride == h->stride && y_stride == width) {
			memcpy(y, picture, (size_t)height * y_stride);
		} else {
			for (uint32_t row = 0; row < height; row++) {
				memcpy(y + (size_t)row * y_stride, picture + (size_t)row * h->stride, width);
			}
		}
		if (cbcr_stride == h->stride && cbcr_stride == (size_t)dst_cw * 2) {
			memcpy(cbcr, src_c, (size_t)dst_ch * cbcr_stride);
		} else {
			for (uint32_t row = 0; row < dst_ch; row++) {
				memcpy(cbcr + (size_t)row * cbcr_stride, src_c + (size_t)row * h->stride, (size_t)dst_cw * 2);
			}
		}
		return 0;
	}

	/* Luma plane */
	{
		uint32_t yq = src_h / height, yr = src_h % height, sy = 0, yerr = 0;
		uint16_t xmap[SCALE_XMAP_MAX];
		bool use_xmap = width != src_w && width <= SCALE_XMAP_MAX && src_w <= 65535u;

		if (use_xmap) {
			build_xmap(xmap, width, src_w, 1u);
		}
		for (uint32_t row = 0; row < height; row++) {
			const uint8_t *src = picture + (size_t)sy * h->stride;
			uint8_t *dst = y + (size_t)row * y_stride;

			if (!video_range && width == src_w) {
				memcpy(dst, src, width);
			} else if (video_range && width == src_w) {
				for (uint32_t x = 0; x < width; x++) {
					dst[x] = k_nv12_y_video[src[x]];
				}
			} else if (use_xmap && !video_range) {
				for (uint32_t x = 0; x < width; x++) {
					dst[x] = src[xmap[x]];
				}
			} else if (use_xmap) {
				for (uint32_t x = 0; x < width; x++) {
					dst[x] = k_nv12_y_video[src[xmap[x]]];
				}
			} else {
				uint32_t xq = src_w / width, xr = src_w % width;
				uint32_t sx = 0, xerr = 0;

				for (uint32_t x = 0; x < width; x++) {
					dst[x] = video_range ? k_nv12_y_video[src[sx]] : src[sx];
					sx += xq;
					xerr += xr;
					if (xerr >= width) {
						xerr -= width;
						sx++;
					}
				}
			}
			sy += yq;
			yerr += yr;
			if (yerr >= height) {
				yerr -= height;
				sy++;
			}
		}
	}

	/* Chroma plane (interleaved CbCr) */
	{
		uint32_t yq = src_ch / dst_ch, yr = src_ch % dst_ch, sy = 0, yerr = 0;
		uint16_t uv_xmap[SCALE_XMAP_MAX];
		bool use_xmap = dst_cw != src_cw && dst_cw <= SCALE_XMAP_MAX && src_cw * 2u <= 65535u;

		if (use_xmap) {
			build_xmap(uv_xmap, dst_cw, src_cw, 2u);
		}
		for (uint32_t row = 0; row < dst_ch; row++) {
			const uint8_t *src = src_c + (size_t)sy * h->stride;
			uint8_t *dst = cbcr + (size_t)row * cbcr_stride;

			if (!video_range && dst_cw == src_cw) {
				memcpy(dst, src, (size_t)dst_cw * 2);
			} else if (video_range && dst_cw == src_cw) {
				for (uint32_t x = 0; x < dst_cw * 2; x++) {
					dst[x] = k_nv12_c_video[src[x]];
				}
			} else if (use_xmap && !video_range) {
				for (uint32_t x = 0; x < dst_cw; x++) {
					uint32_t s = uv_xmap[x];

					dst[2 * x] = src[s];
					dst[2 * x + 1] = src[s + 1];
				}
			} else if (use_xmap) {
				for (uint32_t x = 0; x < dst_cw; x++) {
					uint32_t s = uv_xmap[x];

					dst[2 * x] = k_nv12_c_video[src[s]];
					dst[2 * x + 1] = k_nv12_c_video[src[s + 1]];
				}
			} else {
				uint32_t xq = src_cw / dst_cw, xr = src_cw % dst_cw;
				uint32_t sx = 0, xerr = 0;

				for (uint32_t x = 0; x < dst_cw; x++) {
					if (video_range) {
						dst[2 * x] = k_nv12_c_video[src[2 * sx]];
						dst[2 * x + 1] = k_nv12_c_video[src[2 * sx + 1]];
					} else {
						dst[2 * x] = src[2 * sx];
						dst[2 * x + 1] = src[2 * sx + 1];
					}
					sx += xq;
					xerr += xr;
					if (xerr >= dst_cw) {
						xerr -= dst_cw;
						sx++;
					}
				}
			}
			sy += yq;
			yerr += yr;
			if (yerr >= dst_ch) {
				yerr -= dst_ch;
				sy++;
			}
		}
	}
	return 0;
}

int
oneios_camera_scale_10bit_range(const struct oneios_camera_frame *h, const uint8_t *picture, uint8_t *y, size_t y_stride, uint8_t *cbcr,
    size_t cbcr_stride, uint32_t width, uint32_t height, bool chroma_422, bool video_range)
{
	const uint8_t *src_c;
	const uint16_t *y_lut, *c_lut;
	uint32_t src_w, src_h, src_cw, src_ch, dst_cw, chroma_rows;

	if (!src_valid(h, picture) || y == NULL || cbcr == NULL || width < 2 || height < 2 || y_stride < (size_t)width * 2 ||
	    cbcr_stride < (size_t)width * 2) {
		return -EINVAL;
	}
	src_w = h->width;
	src_h = h->height;
	src_c = picture + (size_t)h->stride * src_h;
	src_cw = src_w / 2;
	src_ch = src_h / 2;
	dst_cw = width / 2;
	chroma_rows = chroma_422 ? height : height / 2;
	y_lut = video_range ? k_10bit_y_video : k_10bit_full;
	c_lut = video_range ? k_10bit_c_video : k_10bit_full;

	/* Luma plane */
	{
		uint32_t yq = src_h / height, yr = src_h % height, sy = 0, yerr = 0;
		uint16_t xmap[SCALE_XMAP_MAX];
		bool use_xmap = width != src_w && width <= SCALE_XMAP_MAX && src_w <= 65535u;

		if (use_xmap) {
			build_xmap(xmap, width, src_w, 1u);
		}
		for (uint32_t row = 0; row < height; row++) {
			const uint8_t *src = picture + (size_t)sy * h->stride;
			uint8_t *dst = y + (size_t)row * y_stride;

			if (width == src_w) {
				for (uint32_t x = 0; x < width; x++) {
					store_le16(dst + 2 * x, y_lut[src[x]]);
				}
			} else if (use_xmap) {
				for (uint32_t x = 0; x < width; x++) {
					store_le16(dst + 2 * x, y_lut[src[xmap[x]]]);
				}
			} else {
				uint32_t xq = src_w / width, xr = src_w % width;
				uint32_t sx = 0, xerr = 0;

				for (uint32_t x = 0; x < width; x++) {
					store_le16(dst + 2 * x, y_lut[src[sx]]);
					sx += xq;
					xerr += xr;
					if (xerr >= width) {
						xerr -= width;
						sx++;
					}
				}
			}
			sy += yq;
			yerr += yr;
			if (yerr >= height) {
				yerr -= height;
				sy++;
			}
		}
	}

	/* Chroma plane */
	{
		uint32_t yq = src_ch / chroma_rows, yr = src_ch % chroma_rows, sy = 0, yerr = 0;
		uint16_t uv_xmap[SCALE_XMAP_MAX];
		bool use_xmap = dst_cw != src_cw && dst_cw <= SCALE_XMAP_MAX && src_cw * 2u <= 65535u;

		if (use_xmap) {
			build_xmap(uv_xmap, dst_cw, src_cw, 2u);
		}
		for (uint32_t row = 0; row < chroma_rows; row++) {
			const uint8_t *src = src_c + (size_t)sy * h->stride;
			uint8_t *dst = cbcr + (size_t)row * cbcr_stride;

			if (dst_cw == src_cw) {
				for (uint32_t x = 0; x < dst_cw; x++) {
					store_le16(dst + 4 * x, c_lut[src[2 * x]]);
					store_le16(dst + 4 * x + 2, c_lut[src[2 * x + 1]]);
				}
			} else if (use_xmap) {
				for (uint32_t x = 0; x < dst_cw; x++) {
					uint32_t s = uv_xmap[x];

					store_le16(dst + 4 * x, c_lut[src[s]]);
					store_le16(dst + 4 * x + 2, c_lut[src[s + 1]]);
				}
			} else {
				uint32_t xq = src_cw / dst_cw, xr = src_cw % dst_cw;
				uint32_t sx = 0, xerr = 0;

				for (uint32_t x = 0; x < dst_cw; x++) {
					store_le16(dst + 4 * x, c_lut[src[2 * sx]]);
					store_le16(dst + 4 * x + 2, c_lut[src[2 * sx + 1]]);
					sx += xq;
					xerr += xr;
					if (xerr >= dst_cw) {
						xerr -= dst_cw;
						sx++;
					}
				}
			}
			sy += yq;
			yerr += yr;
			if (yerr >= chroma_rows) {
				yerr -= chroma_rows;
				sy++;
			}
		}
	}
	return 0;
}

int
oneios_camera_scale_10bit(const struct oneios_camera_frame *h, const uint8_t *picture, uint8_t *y, size_t y_stride, uint8_t *cbcr,
    size_t cbcr_stride, uint32_t width, uint32_t height, bool chroma_422)
{
	return oneios_camera_scale_10bit_range(h, picture, y, y_stride, cbcr, cbcr_stride, width, height, chroma_422, true);
}

int
oneios_camera_scale_bgra(const struct oneios_camera_frame *h, const uint8_t *picture, uint8_t *bgra, size_t stride, uint32_t width,
    uint32_t height)
{
	const uint8_t *src_c;
	uint32_t src_w, src_h, yq, yr, sy = 0, yerr = 0;
	uint16_t xmap[SCALE_XMAP_MAX];
	bool use_xmap;

	if (!src_valid(h, picture) || bgra == NULL || width < 1 || height < 1 || stride < (size_t)width * 4) {
		return -EINVAL;
	}
	src_w = h->width;
	src_h = h->height;
	src_c = picture + (size_t)h->stride * src_h;
	yq = src_h / height;
	yr = src_h % height;
	use_xmap = width <= SCALE_XMAP_MAX && src_w <= 65535u;
	if (use_xmap) {
		build_xmap(xmap, width, src_w, 1u);
	}

	for (uint32_t row = 0; row < height; row++) {
		const uint8_t *ys = picture + (size_t)sy * h->stride;
		const uint8_t *cs = src_c + (size_t)(sy / 2) * h->stride;
		uint8_t *dst = bgra + (size_t)row * stride;
		uint32_t last_ux = UINT32_MAX;
		int b_off = 0, g_off = 0, r_off = 0;

		if (use_xmap) {
			for (uint32_t x = 0; x < width; x++) {
				uint32_t sx = xmap[x];
				uint32_t ux = sx & ~1u;

				if (ux != last_ux) {
					int cb = (int)cs[ux] - 128;
					int cr = (int)cs[ux + 1] - 128;

					/* BT.601 full range in 16.16 fixed point (matching runtime/bridges/camera/convert.rs). */
					b_off = (116130 * cb + 32768) >> 16;
					g_off = (22554 * cb + 46802 * cr + 32768) >> 16;
					r_off = (91881 * cr + 32768) >> 16;
					last_ux = ux;
				}
				int Y = ys[sx];

				dst[4 * x + 0] = clamp8(Y + b_off);
				dst[4 * x + 1] = clamp8(Y - g_off);
				dst[4 * x + 2] = clamp8(Y + r_off);
				dst[4 * x + 3] = 255;
			}
		} else {
			uint32_t xq = src_w / width, xr = src_w % width;
			uint32_t sx = 0, xerr = 0;

			for (uint32_t x = 0; x < width; x++) {
				uint32_t ux = sx & ~1u;

				if (ux != last_ux) {
					int cb = (int)cs[ux] - 128;
					int cr = (int)cs[ux + 1] - 128;

					b_off = (116130 * cb + 32768) >> 16;
					g_off = (22554 * cb + 46802 * cr + 32768) >> 16;
					r_off = (91881 * cr + 32768) >> 16;
					last_ux = ux;
				}
				int Y = ys[sx];

				dst[4 * x + 0] = clamp8(Y + b_off);
				dst[4 * x + 1] = clamp8(Y - g_off);
				dst[4 * x + 2] = clamp8(Y + r_off);
				dst[4 * x + 3] = 255;

				sx += xq;
				xerr += xr;
				if (xerr >= width) {
					xerr -= width;
					sx++;
				}
			}
		}
		sy += yq;
		yerr += yr;
		if (yerr >= height) {
			yerr -= height;
			sy++;
		}
	}
	return 0;
}
