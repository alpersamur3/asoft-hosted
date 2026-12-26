#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
static int logged; static char logs[16][400];
static void IOLog(const char *f, ...) { va_list a; va_start(a, f); vsnprintf(logs[logged < 16 ? logged : 15], 400, f, a); va_end(a); logged++; }
#include "region.c"
static uint32_t word(unsigned r, unsigned g, unsigned b, unsigned top) { return (top << 30) | (r << 20) | (g << 10) | b; }
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)
int main(void) {
  /* 4 pixels, one row, padded stride 32 bytes */
  uint32_t src[8] = { word(894, 384, 639, 3), word(0, 1023, 384, 3), word(385, 893, 894, 0), word(1000, 500, 100, 1) };
  uint32_t dst[8] = {0};
  CHECK(oneios_display_convert_packed10(dst, sizeof dst, 32, src, sizeof src, 32, 4, 1, 0x77333072), "w30r row converts");
  CHECK(dst[0] == 0xffff0080u, "XR: red 1.0 -> 255, green 0.0 -> 0, blue 0.5 (code 639) -> 128, got %08x", dst[0]);
  CHECK(dst[1] == 0xff00ff00u, "XR: code 0 (-0.75) -> 0, code 1023 (>1) -> 255, code 384 -> 0, got %08x", dst[1]);
  CHECK(((dst[2] >> 16) & 0xff) == 1 && ((dst[2] >> 8) & 0xff) == 255 && (dst[2] & 0xff) == 255, "XR: 385 -> 1, 893 -> 255 (254.5 rounds up), 894 -> 255, got %08x", dst[2]);
  CHECK(((dst[3] >> 16) & 0xff) == 255 && ((dst[3] >> 8) & 0xff) == 58 && (dst[3] & 0xff) == 0, "XR: 1000 -> 255, 500 -> 58, 100 -> 0, got %08x", dst[3]);
  memset(dst, 0, sizeof dst);
  CHECK(oneios_display_convert_packed10(dst, sizeof dst, 32, src, sizeof src, 32, 4, 1, 0x62336138), "b3a8 plane 0 converts like w30r");
  CHECK(dst[0] == 0xffff0080u, "b3a8 same as w30r");
  memset(dst, 0, sizeof dst);
  CHECK(oneios_display_convert_packed10(dst, sizeof dst, 32, src, sizeof src, 32, 4, 1, 0x6c313072), "l10r row converts");
  CHECK(((dst[0] >> 16) & 0xff) == 223 && ((dst[0] >> 8) & 0xff) == 96 && (dst[0] & 0xff) == 159, "l10r unorm: 894 -> 223, 384 -> 96, 639 -> 159, got %08x", dst[0]);
  CHECK((dst[1] & 0xffffff) == 0x00ff60u, "l10r: 0 -> 0, 1023 -> 255, 384 -> 96, got %08x", dst[1]);
  CHECK((dst[0] >> 24) == 0xff, "alpha opaque");
  /* bounds */
  CHECK(!oneios_display_convert_packed10(dst, 8, 32, src, sizeof src, 32, 4, 1, 0x77333072), "destination too short");
  CHECK(!oneios_display_convert_packed10(dst, sizeof dst, 32, src, 12, 32, 4, 1, 0x77333072), "source too short");
  CHECK(!oneios_display_convert_packed10(dst, sizeof dst, 8, src, sizeof src, 32, 4, 1, 0x77333072), "destination stride too small");
  CHECK(!oneios_display_convert_packed10(dst, sizeof dst, 32, src, sizeof src, 8, 4, 1, 0x77333072), "source stride too small");
  CHECK(!oneios_display_convert_packed10(dst, sizeof dst, 32, src, sizeof src, 32, 0, 1, 0x77333072), "no width");
  /* two rows, padded */
  uint32_t src2[16], dst2[16] = {0};
  for (int i = 0; i < 16; i++) src2[i] = word(894, 894, 894, 3);
  CHECK(oneios_display_convert_packed10(dst2, sizeof dst2, 32, src2, sizeof src2, 32, 4, 2, 0x77333072) && dst2[0] == 0xffffffffu && dst2[8] == 0xffffffffu && dst2[4] == 0, "two rows, the padding untouched");
  /* the refused surface: said once per distinct set, at most 8 */
  oneios_display_surface_refused(352, 430, 0x77333072, 1, 1408, 606208, 606208);
  oneios_display_surface_refused(352, 430, 0x77333072, 1, 1408, 606208, 606208);
  CHECK(logged == 1, "the same set is said once (%d)", logged);
  CHECK(strstr(logs[0], "352x430 format 'w30r' (0x77333072) planes 1 stride 1408 allocation 606208 descriptor 606208 bytes (set 1 of 8)"), "the line: %s", logs[0]);
  oneios_display_surface_refused(352, 430, 0x62336138, 2, 1408, 800000, 800000);
  oneios_display_surface_refused(352, 430, 0x00010203, 0, 1, 2, 3);
  CHECK(logged == 3 && strstr(logs[2], "format '?\x3f?\x3f'"), "non-printing FourCC: %s", logs[2]);
  for (unsigned i = 0; i < 20; i++) oneios_display_surface_refused(100 + i, 5, 0x42475241, 0, 400, 2000, 2000);
  CHECK(logged == 8, "at most 8 sets (%d)", logged);
  /* the descriptor the S25 reported (2026-12-14 r5): 352x430, b3a8, 2 planes, stride 384 (the alpha plane's), allocation 774144 = 606208 + 167936 */
  CHECK(oneios_display_plane0_stride(0x62336138, 2, 384, 352) == 1408, "plane 0 stride of b3a8 352 wide is 1408");
  CHECK(oneios_display_plane0_stride(0x62336138, 1, 1408, 352) == 1408, "one plane keeps the reported stride");
  CHECK(oneios_display_plane0_stride(0x42475241, 0, 1408, 352) == 1408, "BGRA keeps the reported stride");
  CHECK(oneios_display_plane0_stride(0x62336138, 2, 384, 353) == 1472, "353 wide rounds to 64: 1412 -> 1472");
  CHECK(oneios_display_surface_fits(0x62336138, 2, 352, 430, 384, 774144, 774144), "the reported b3a8 surface fits");
  CHECK(!oneios_display_surface_fits(0x62336138, 2, 352, 430, 384, 774144, 700000), "descriptor shorter than the allocation");
  CHECK(!oneios_display_surface_fits(0x62336138, 2, 352, 430, 384, 700000, 774144), "allocation shorter than both planes (1408+384)*430=769, 536");
  CHECK(oneios_display_surface_fits(0x62336138, 2, 352, 430, 384, 769 * 1000, 769 * 1000) == (769000 >= (uint64_t)(1408 + 384) * 430), "the exact sum is the limit");
  CHECK(!oneios_display_surface_fits(0x62336138, 2, 352, 430, 300, 774144, 774144), "alpha stride below the width");
  CHECK(!oneios_display_surface_fits(0x62336138, 2, 0, 430, 384, 774144, 774144), "no width");
  CHECK(oneios_display_surface_fits(0x42475241, 0, 352, 430, 1408, 606208, 606208), "plain BGRA as before");
  CHECK(!oneios_display_surface_fits(0x42475241, 0, 352, 430, 384, 774144, 774144), "BGRA with a stride below width x 4 stays refused (the old check)");
  CHECK(!oneios_display_surface_fits(0x77333072, 1, 352, 430, 384, 774144, 774144), "w30r with a short stride stays refused");
  /* with the allocation of the two planes the conversion's own bounds hold: plane 0 is read with stride 1408 from a 774144-byte source */
  {
    static uint32_t big[774144 / 4]; static uint32_t out[352 * 430];
    for (unsigned i = 0; i < 1408 / 4 * 430; i++) big[i] = word(894, 384, 639, 3);
    CHECK(oneios_display_convert_packed10(out, sizeof out, 1408, big, sizeof big, oneios_display_plane0_stride(0x62336138, 2, 384, 352), 352, 430, 0x62336138)
          && out[0] == 0xffff0080u && out[352 * 430 - 1] == 0xffff0080u, "b3a8 plane 0 of the reported surface converts, first and last pixel");
  }
  printf(fails ? "FAILED\n" : "ok\n");
  return fails != 0;
}
