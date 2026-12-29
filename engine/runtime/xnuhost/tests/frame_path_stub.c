// SPDX-License-Identifier: MIT
// The frame line's hooks (frame_path.c) for the tests that link input.c or gpu3d_kgsl.c without the rest of xnuhost: they do nothing.
#include <stdint.h>
void xh_frame_touch(uint64_t scan_us) { (void)scan_us; }
void xh_frame_submit(uint64_t now_us) { (void)now_us; }
void xh_frame_retired(uint64_t now_us, uint64_t took_us) { (void)now_us; (void)took_us; }
