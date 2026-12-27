// SPDX-License-Identifier: MIT
// Host test of oneios_camera_picture.c: which source pixel lands where after a turn, a crop and a scale.
#include "oneios_camera_picture.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

enum { W = 64, H = 48, STRIDE = 72 };
static uint8_t picture[STRIDE * H * 3 / 2];
static struct oneios_camera_frame frame = { .header_bytes = sizeof(struct oneios_camera_frame), .width = W, .height = H, .stride = STRIDE,
                                            .format = ONEIOS_CAMERA_NV12 };

// The picture's quarters: 10 top left, 60 top right, 110 bottom left, 160 bottom right; Cb the same + 1, Cr + 2.
static void quarters(void)
{
  memset(picture, 0xff, sizeof picture);
  for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) picture[y * STRIDE + x] = (uint8_t)(10 + 50 * (x >= W / 2) + 100 * (y >= H / 2));
  for (int y = 0; y < H / 2; y++) for (int x = 0; x < W / 2; x++) {
    int v = 10 + 50 * (x >= W / 4) + 100 * (y >= H / 4);
    picture[(H + y) * STRIDE + 2 * x] = (uint8_t)(v + 1);
    picture[(H + y) * STRIDE + 2 * x + 1] = (uint8_t)(v + 2);
  }
}

int main(void)
{
  // Back camera, sensor 90, phone upright: iOS turns by 90 itself, nothing is left to do. The outer front camera (270) the
  // same. The inner one, which iOS shows as it comes: the whole turn is ours.
  CHECK(oneios_camera_turn(90, 90) == 0 && oneios_camera_turn(270, 270) == 0 && oneios_camera_turn(270, 0) == 270);
  CHECK(oneios_camera_turn(0, 90) == 270 && oneios_camera_turn(180, 270) == 270 && oneios_camera_turn(90, 270) == 180);
  CHECK(oneios_camera_turn(360, 0) == 0 && oneios_camera_turn(89, 0) == 90);

  quarters();
  static const struct { unsigned turn; int w, h; uint8_t corner[4]; } cases[] = {   // top left, top right, bottom left, bottom right
    { 0, W, H, { 10, 60, 110, 160 } }, { 90, H, W, { 110, 10, 160, 60 } }, { 180, W, H, { 160, 110, 60, 10 } }, { 270, H, W, { 60, 160, 10, 110 } },
    { 90, 96, 128, { 110, 10, 160, 60 } }, { 270, 20, 20, { 60, 160, 10, 110 } },
  };
  for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    int w = cases[i].w, h = cases[i].h, ys = w + 6, cs = w + 10;
    uint8_t *y = malloc((size_t)(ys * h)), *c = malloc((size_t)(cs * h / 2)), *b = malloc((size_t)(w * 4 * h));
    memset(y, 0xee, (size_t)(ys * h)); memset(c, 0xee, (size_t)(cs * h / 2));
    CHECK(oneios_camera_fill_nv12(&frame, picture, cases[i].turn, 1, y, (size_t)ys, c, (size_t)cs, (uint32_t)w, (uint32_t)h, false) == 0);
    CHECK(y[0] == cases[i].corner[0] && y[w - 1] == cases[i].corner[1] && y[(h - 1) * ys] == cases[i].corner[2] && y[(h - 1) * ys + w - 1] == cases[i].corner[3]);
    CHECK(c[0] == cases[i].corner[0] + 1 && c[1] == cases[i].corner[0] + 2 && c[w - 2] == cases[i].corner[1] + 1 &&
          c[(h / 2 - 1) * cs] == cases[i].corner[2] + 1 && c[(h / 2 - 1) * cs + w - 1] == cases[i].corner[3] + 2);
    CHECK(y[w] == 0xee && c[w] == 0xee);      // nothing outside the rows
    CHECK(oneios_camera_fill_bgra(&frame, picture, cases[i].turn, 1, b, (size_t)w * 4, (uint32_t)w, (uint32_t)h) == 0 && b[3] == 255);
    free(y); free(c); free(b);
  }

  // The middle is kept, undistorted: a square buffer of a 4:3 picture loses the sides, equally.
  for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) picture[y * STRIDE + x] = (uint8_t)x;
  static uint8_t y[H][H], c[H / 2][H];
  CHECK(oneios_camera_fill_nv12(&frame, picture, 0, 1, y[0], H, c[0], H, H, H, false) == 0 && y[0][0] == 8 && y[0][H - 1] == 55 && y[H - 1][0] == 8);
  CHECK(oneios_camera_fill_nv12(&frame, picture, 0, 2, y[0], H, c[0], H, H, H, false) == 0 && y[0][0] == 20 && y[0][H - 1] == 43);   // zoom 2
  CHECK(oneios_camera_fill_nv12(&frame, picture, 90, 1, y[0], H, c[0], H, H, H, false) == 0 && y[0][0] == 8 && y[H - 1][0] == 55 && y[0][H - 1] == 8);

  // All of the picture (zoom 0): 64x48 in the middle of a wider buffer, black beside it; the same shape has no black; and turned.
  {
    enum { WW = 96 };
    static uint8_t wy[H][WW], wc[H / 2][WW], wb[H][WW * 4], ty[WW][H], tc[WW / 2][H];
    CHECK(oneios_camera_fill_nv12(&frame, picture, 0, 0, wy[0], WW, wc[0], WW, WW, H, true) == 0);
    CHECK(wy[0][15] == 16 && wy[0][16] == 16 && wy[0][17] == 17 && wy[0][79] == 16 + (63 * 219 + 127) / 255 && wy[H - 1][80] == 16);
    CHECK(wc[0][0] == 128 && wc[H / 2 - 1][95] == 128 && wc[0][16] == 16 + (111 * 0 + (11 * 224 + 127) / 255));
    CHECK(oneios_camera_fill_nv12(&frame, picture, 0, 0, wy[0], WW, wc[0], WW, WW, H, false) == 0 && wy[0][0] == 0 && wy[0][16] == 0 && wy[5][79] == 63);
    CHECK(oneios_camera_fill_bgra(&frame, picture, 0, 0, wb[0], WW * 4, WW, H) == 0 && wb[0][0] == 0 && wb[0][3] == 255 && wb[0][79 * 4 + 1] != 0 && wb[0][80 * 4 + 1] == 0);
    CHECK(oneios_camera_fill_nv12(&frame, picture, 90, 0, ty[0], H, tc[0], H, H, WW, false) == 0 && ty[15][0] == 0 && ty[17][0] == 1 && ty[79][5] == 63 && ty[80][5] == 0);
    CHECK(oneios_camera_fill_nv12(&frame, picture, 0, 0, wy[0], W, wc[0], W, W, H, false) == 0 && wy[0][0] == 0 && wy[0][W - 1] == 63);
  }

  // Levels: black and white in both ranges.
  memset(picture, 0, STRIDE * H); memset(picture + STRIDE * H, 128, STRIDE * H / 2); picture[0] = 255;
  static uint8_t v[H][W], vc[H / 2][W];
  CHECK(oneios_camera_fill_nv12(&frame, picture, 0, 1, v[0], W, vc[0], W, W, H, true) == 0 && v[0][0] == 235 && v[1][1] == 16 && vc[0][0] == 128);
  static uint8_t rgb[H][W * 4];
  CHECK(oneios_camera_fill_bgra(&frame, picture, 0, 1, rgb[0], W * 4, W, H) == 0 && rgb[0][0] == 255 && rgb[0][1] == 255 && rgb[0][2] == 255 && rgb[1][4] == 0 && rgb[1][7] == 255);
  CHECK(oneios_camera_fill_nv12(&frame, picture, 0, 1, v[0], W - 1, vc[0], W, W, H, true) == -EINVAL);
  CHECK(oneios_camera_fill_bgra(&frame, picture, 0, 1, rgb[0], W, W, H) == -EINVAL);

  // 10 bits a sample, in the upper bits of 16: the 8-bit picture's values, 4:2:0 and 4:2:2.
  for (int y = 0; y < H * 3 / 2; y++) for (int x = 0; x < W; x++) picture[y * STRIDE + x] = (uint8_t)(3 * x + 5 * y);
  for (int k = 0; k < 4; k++) {
    bool narrow = k & 1, tall = k & 2;
    static uint8_t y8[H][W], c8[H / 2][W];
    static uint16_t yw[H][W + 3], cw[H + 1][W + 5];
    memset(yw, 0xee, sizeof yw); memset(cw, 0xee, sizeof cw);
    CHECK(oneios_camera_fill_nv12(&frame, picture, 90, 1.5, y8[0], W, c8[0], W, W, H, narrow) == 0);
    CHECK(oneios_camera_fill_10bit(&frame, picture, 90, 1.5, (uint8_t *)yw, sizeof yw[0], (uint8_t *)cw, sizeof cw[0], W, H, narrow, tall) == 0);
    int bad = 0;
    for (int r = 0; r < H; r++) for (int x = 0; x < W; x++) bad += yw[r][x] != (uint16_t)((narrow ? y8[r][x] * 4 : y8[r][x] * 4 + y8[r][x] / 64) << 6);
    for (int r = 0; r < (tall ? H : H / 2); r++) for (int x = 0; x < W; x++) {
      int v = c8[tall ? r / 2 : r][x];
      bad += cw[r][x] != (uint16_t)((narrow ? v * 4 : v * 4 + v / 64) << 6);
    }
    CHECK(bad == 0);
    CHECK(yw[0][W] == 0xeeee && cw[0][W] == 0xeeee && cw[tall ? H : H / 2][0] == 0xeeee);
  }
  CHECK(oneios_camera_fill_10bit(&frame, picture, 0, 1, rgb[0], W, rgb[0], W, W, H, true, false) == -EINVAL);
  printf("camera picture: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
