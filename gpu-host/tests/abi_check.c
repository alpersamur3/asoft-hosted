// SPDX-License-Identifier: LGPL-3.0-or-later
// Compiles reims_vgpu.h and checks the sizes and offsets src/rvg.rs repeats (its ABI mirror). Build: see build.sh abi-check.
#include <stddef.h>
#include <stdio.h>
#include "reims_vgpu.h"
#define EQ(a, b) _Static_assert((a) == (b), #a " == " #b)
EQ(sizeof(RvgGraphicsDeviceConfig), 112);
EQ(sizeof(RvgGraphicsCallbacks), 112);
EQ(sizeof(RvgMemoryRange), 24);
EQ(sizeof(RvgMemoryMap), 16);
EQ(sizeof(RvgMemoryRangeFile), 16);
EQ(offsetof(RvgGraphicsDeviceConfig, guest_arch), 40);
EQ(offsetof(RvgGraphicsDeviceConfig, display_windows), 56);
EQ(offsetof(RvgGraphicsDeviceConfig, pool_physical_address), 64);
EQ(offsetof(RvgGraphicsDeviceConfig, pool_host_memory), 80);
EQ(offsetof(RvgGraphicsDeviceConfig, headless_modes), 88);
EQ(offsetof(RvgGraphicsDeviceConfig, connected_displays), 96);
EQ(offsetof(RvgGraphicsDeviceConfig, region_file), 104);
int main(void) { puts("abi_check: header sizes and offsets match src/rvg.rs"); return 0; }
