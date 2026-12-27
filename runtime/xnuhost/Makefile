# xnuhost: XNU as a process on Android's Linux kernel.
#   make            the Android binary: build/android/xnuhost (static, aarch64-linux-android)
#   make test       unit tests on the build host (portable parts; no Apple files), then, when
#                   qemu-aarch64 is installed, the Android binary booting the test kernel under it (on an arm64
#                   Linux host the binary runs as it is). A Linux test: on a Mac, ../host-tests.sh
#   make check-arm64   only the second half
#   make check-stubcopy   xs_copy_state's arm64 path (stub/stub_abi.h) built with the NDK and run under qemu-aarch64
# The Android binary needs the drm2kgsl checkout (VIRGL, below): without it make test stops at gpu-renderer-check, which says how to
# build a 2D-only xnuhost on purpose (XNUHOST_2D_ONLY=1, which make test then takes as well).
# The loader library is ../loader.
include $(dir $(lastword $(MAKEFILE_LIST)))../host.mk
ANDROID_CC ?= $(TOOLS)/aarch64-linux-android30-clang
LLD := $(TOOLS)/ld.lld
OBJCOPY := $(TOOLS)/llvm-objcopy
QEMU ?= $(shell command -v qemu-aarch64 2>/dev/null)
# On an arm64 Linux host (the Mac's container of ../host-tests.sh) the Android binary runs as it is, without qemu.
ARM64_NATIVE := $(if $(filter Linux,$(HOST_OS)),$(filter aarch64 arm64,$(HOST_ARCH)))
ARM64_RUN := $(if $(ARM64_NATIVE),,$(QEMU))

WARN := -Wall -Wextra -Werror
INC := -Iinclude -Isrc -Istub -I../loader/include -I../bridges/include -I../../drivers/bridge -I../../drivers/camera
CFLAGS ?= -O2 -g
SRC := main x1 x1_island x1_table depac depac_macho depac_seal depac_map log perf pacing vsynclock frame_path config insn mem discard ramlock pressure mmio gic sysreg uart blk imageset cachefile virtio virtio_blk virtio_input virtio_gpu gpu3d display fold foldview input asoft_trackpad asoft_osk asoft_osk_session input_script input_socket cpu hostcalls task viewbench threads lifeline kgsl_import gpuhost
PORTABLE := x1 x1_island x1_table depac depac_macho depac_seal depac_map log perf pacing frame_path config insn discard ramlock pressure mmio gic sysreg uart blk imageset cachefile virtio virtio_blk virtio_input fold foldview input asoft_trackpad asoft_osk asoft_osk_session input_script input_socket virtio_gpu gpu3d cpu task threads lifeline gpuhost
LOADER_SRC := $(wildcard ../loader/src/*.c)
# The port file's store (bridges/port/port.c, bridges/port.h): config.c reads the `port` setting through it, and so does gpu3d_kgsl.c. The
# xnuhost binary gets it from libonebridges.a; a host test that links config.c or gpu3d_kgsl.c compiles it in. It logs through br_log,
# which those tests get from the bridges' topology.c.
PORT_SRC := ../bridges/port/port.c ../bridges/cpu/topology.c
HDR := $(wildcard include/xnuhost/*.h src/*.h stub/*.h ../loader/include/xnuloader/*.h)
A := build/android
H := build/host

all: $(A)/xnuhost $(A)/gpuctl

# ---- the GPU: Droid-VM's drm2kgsl, linked in (src/gpu3d_kgsl.c) ----
# The renderer and the few virglrenderer and mesa-util sources under it, from external/virglrenderer at the commit
# scripts/setup/get-references.sh pins; not virglrenderer.c (GL, libdrm). Without that checkout the Android artifacts
# (xnuhost, gpuctl, gpu3d.o) are refused at build time unless XNUHOST_2D_ONLY=1 asks for a 2D-only xnuhost: upstream OneiOS
# did the same in f4e31157 (YumikoHayamato/OneiOS b7efdea), because a 2D-only runtime came out without a word and iOS was
# drawn on the CPU. The check runs when the recipes do (gpu-renderer-check, an order-only prerequisite), so make clean, make -n
# and the host tests of a tree without the checkout keep working.
VIRGL ?= ../../external/virglrenderer
DRM2KGSL_SRC := src/drm/drm2kgsl/drm2kgsl_renderer.c src/drm/drm_context.c src/drm/drm_fence.c src/drm/drm_util.c \
                src/virgl_context.c src/virgl_resource.c src/virgl_util.c \
                src/gallium/auxiliary/util/u_hash_table.c src/mesa/util/hash_table.c src/mesa/util/ralloc.c \
                src/mesa/util/os_file.c src/mesa/util/anon_file.c src/mesa/util/u_debug.c src/mesa/util/u_math.c \
                src/mesa/util/u_cpu_detect.c
VIRGL_INC := -imacros drm2kgsl/config.h -DHAVE_CONFIG_H=1 -D_GNU_SOURCE -Idrm2kgsl -I$(VIRGL)/src -I$(VIRGL)/src/drm -I$(VIRGL)/src/mesa \
             -I$(VIRGL)/src/mesa/util -I$(VIRGL)/src/mesa/compat -I$(VIRGL)/src/mesa/pipe -I$(VIRGL)/src/gallium/include \
             -I$(VIRGL)/src/gallium/auxiliary -I$(VIRGL)/src/gallium/auxiliary/util
ifneq ($(wildcard $(VIRGL)/src/drm/drm2kgsl/drm2kgsl_renderer.c),)
GPU3D := $(A)/gpu3d_kgsl.o $(A)/libdrm2kgsl.a
GPU3D_DEF := -DXH_DRM2KGSL=1
DRM2KGSL_OBJ := $(patsubst %.c,$(A)/drm2kgsl/%.o,$(notdir $(DRM2KGSL_SRC)))
vpath %.c $(sort $(dir $(addprefix $(VIRGL)/,$(DRM2KGSL_SRC))))
$(A)/drm2kgsl/%.o: %.c drm2kgsl/config.h
	@mkdir -p $(A)/drm2kgsl
	$(ANDROID_CC) -std=gnu11 -O2 -g -w $(VIRGL_INC) -c $< -o $@
# drm2kgsl_renderer.c is compiled from a copy with drm2kgsl/patches applied (in name order): the checkout stays at its pin.
DRM2KGSL_PATCHES := $(sort $(wildcard drm2kgsl/patches/*.patch))
$(A)/drm2kgsl/patched/drm2kgsl_renderer.c: $(VIRGL)/src/drm/drm2kgsl/drm2kgsl_renderer.c $(DRM2KGSL_PATCHES)
	@mkdir -p $(A)/drm2kgsl/patched
	cp $< $@.tmp
	for p in $(DRM2KGSL_PATCHES); do patch -s --no-backup-if-mismatch -F0 $@.tmp < $$p || exit 1; done
	mv $@.tmp $@
$(A)/drm2kgsl/drm2kgsl_renderer.o: $(A)/drm2kgsl/patched/drm2kgsl_renderer.c drm2kgsl/config.h drm2kgsl/oneios_blobcache.h
	$(ANDROID_CC) -std=gnu11 -O2 -g -w $(VIRGL_INC) -c $< -o $@
# drm_context.c the same way, with drm2kgsl/patches/drm_context/*.patch (res_id 0 at a context's end, 2026-11-17).
DRM_CONTEXT_PATCHES := $(sort $(wildcard drm2kgsl/patches/drm_context/*.patch))
$(A)/drm2kgsl/patched/drm_context.c: $(VIRGL)/src/drm/drm_context.c $(DRM_CONTEXT_PATCHES)
	@mkdir -p $(A)/drm2kgsl/patched
	cp $< $@.tmp
	for p in $(DRM_CONTEXT_PATCHES); do patch -s --no-backup-if-mismatch -F0 $@.tmp < $$p || exit 1; done
	mv $@.tmp $@
$(A)/drm2kgsl/drm_context.o: $(A)/drm2kgsl/patched/drm_context.c drm2kgsl/config.h
	$(ANDROID_CC) -std=gnu11 -O2 -g -w $(VIRGL_INC) -c $< -o $@
# drm_fence.c too, with drm2kgsl/patches/drm_fence/*.patch: sync-file fences without virgl_fence.c's export table (virgl_fence.c is not built).
DRM_FENCE_PATCHES := $(sort $(wildcard drm2kgsl/patches/drm_fence/*.patch))
$(A)/drm2kgsl/patched/drm_fence.c: $(VIRGL)/src/drm/drm_fence.c $(DRM_FENCE_PATCHES)
	@mkdir -p $(A)/drm2kgsl/patched
	cp $< $@.tmp
	for p in $(DRM_FENCE_PATCHES); do patch -s --no-backup-if-mismatch -F0 $@.tmp < $$p || exit 1; done
	mv $@.tmp $@
$(A)/drm2kgsl/drm_fence.o: $(A)/drm2kgsl/patched/drm_fence.c drm2kgsl/config.h
	$(ANDROID_CC) -std=gnu11 -O2 -g -w $(VIRGL_INC) -c $< -o $@
$(A)/libdrm2kgsl.a: $(DRM2KGSL_OBJ)
	rm -f $@ && $(TOOLS)/llvm-ar rcs $@ $^
$(A)/gpu3d_kgsl.o: src/gpu3d_kgsl.c src/gpu3d.h drm2kgsl/config.h drm2kgsl/oneios_drm2kgsl.h
	@mkdir -p $(A)
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) -Wall -Wextra -Werror -Wno-unused-parameter -Isrc -I../bridges/include $(VIRGL_INC) -c $< -o $@
endif
$(A)/gpu3d.o: CFLAGS += $(GPU3D_DEF)
# gpu-renderer-check: phony, order-only for what would come out 2D-only, so no recipe's $^ or $< changes.
ifeq ($(GPU3D)$(filter 1,$(XNUHOST_2D_ONLY)),)
gpu-renderer-check:
	@echo "build: no GPU renderer: $(VIRGL)/src/drm/drm2kgsl is missing" >&2; echo "build: copy or fetch external/virglrenderer (VIRGL=DIR names another checkout), or set XNUHOST_2D_ONLY=1 for a 2D-only xnuhost" >&2; exit 1
else
gpu-renderer-check:
	@:
endif
$(A)/gpu3d.o $(A)/gpuctl $(A)/xnuhost: | gpu-renderer-check
# gpu3d.o holds the 2D-only stub of xh_gpu3d_kgsl_open unless XH_DRM2KGSL is set: it must be rebuilt when the
# virglrenderer checkout appears or goes, or a stale stub and gpu3d_kgsl.o both define it (release 0.1.2's first run).
GPU3D_MODE := $(if $(GPU3D_DEF),drm2kgsl,2d)
$(A)/gpu3d.mode: FORCE
	@mkdir -p $(A); echo '$(GPU3D_MODE)' | cmp -s - $@ || echo '$(GPU3D_MODE)' > $@
$(A)/gpu3d.o: $(A)/gpu3d.mode
# gpuctl: the renderer alone, for a check on the phone (tools/gpuctl.c).
$(A)/gpuctl: tools/gpuctl.c $(A)/gpu3d.o $(A)/kgsl_import.o $(GPU3D) src/gpu3d.h src/kgsl_import.h
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) $(WARN) -Wno-unused-parameter -Isrc -static -o $@ tools/gpuctl.c $(A)/gpu3d.o $(A)/kgsl_import.o $(GPU3D) -lm

# The renderer with the patched drm2kgsl on the build host, against a stand-in for KGSL's memory ioctls (tests/test_drm2kgsl.c).
ifneq ($(GPU3D),)
# drm2kgsl/host_c11.h: mesa's C11 threads shim beside a new glibc
HOST_C11 := -include drm2kgsl/host_c11.h
$(H)/test_drm2kgsl: tests/test_drm2kgsl.c tests/frame_path_stub.c src/gpu3d.c src/gpu3d_kgsl.c src/kgsl_import.c $(PORT_SRC) src/gpu3d.h src/kgsl_import.h drm2kgsl/oneios_drm2kgsl.h drm2kgsl/oneios_blobcache.h $(A)/drm2kgsl/patched/drm2kgsl_renderer.c $(A)/drm2kgsl/patched/drm_context.c $(A)/drm2kgsl/patched/drm_fence.c
	@mkdir -p $(H)/drm2kgsl
	for f in $(A)/drm2kgsl/patched/drm2kgsl_renderer.c $(A)/drm2kgsl/patched/drm_context.c $(A)/drm2kgsl/patched/drm_fence.c $(addprefix $(VIRGL)/,$(filter-out %/drm2kgsl_renderer.c %/drm_context.c %/drm_fence.c,$(DRM2KGSL_SRC))); do \
	  $(CC) -std=gnu11 -O1 -g -w -U_FORTIFY_SOURCE $(HOST_C11) $(VIRGL_INC) -c $$f -o $(H)/drm2kgsl/$$(basename $$f .c).o || exit 1; done
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-parameter -U_FORTIFY_SOURCE $(HOST_C11) -fsanitize=address,undefined -DXH_DRM2KGSL=1 -Isrc -I../bridges/include $(VIRGL_INC) \
	  tests/test_drm2kgsl.c tests/frame_path_stub.c src/gpu3d.c src/gpu3d_kgsl.c src/kgsl_import.c $(PORT_SRC) $(H)/drm2kgsl/*.o -Wl,--wrap=ioctl -Wl,--wrap=open -lpthread -lm -o $@
TEST_DRM2KGSL := $(H)/test_drm2kgsl
# The same renderer through many create/attach/detach/unref cycles, failed blobs and a reset: every fd and KGSL object back, and
# LeakSanitizer finding nothing (tests/test_gpu_leaks.c; CYCLES=N for more cycles).
$(H)/test_gpu_leaks: tests/test_gpu_leaks.c $(H)/test_drm2kgsl
	$(CC) -std=gnu11 -O1 -g $(WARN) -Wno-unused-parameter -U_FORTIFY_SOURCE $(HOST_C11) -fsanitize=address,undefined -DXH_DRM2KGSL=1 -Isrc -I../bridges/include $(VIRGL_INC) \
	  tests/test_gpu_leaks.c tests/frame_path_stub.c src/gpu3d.c src/gpu3d_kgsl.c src/kgsl_import.c $(PORT_SRC) $(H)/drm2kgsl/*.o -Wl,--wrap=ioctl -Wl,--wrap=open -lpthread -lm -o $@
TEST_GPU_LEAKS := $(H)/test_gpu_leaks
endif

# ---- the task stub: a flat, position-independent blob ----
STUB_FLAGS := -O2 -ffreestanding -fno-builtin -fno-stack-protector -fpie -fvisibility=hidden -mgeneral-regs-only \
              -fno-jump-tables -mbranch-protection=none -fno-asynchronous-unwind-tables -mno-outline-atomics
$(A)/stub.bin: stub/stub.c stub/stub.ld src/depac.c src/x1.c src/x1_island.c $(HDR)
	@mkdir -p $(A)
	$(ANDROID_CC) $(WARN) $(INC) $(STUB_FLAGS) -c stub/stub.c -o $(A)/stub.o
	$(LLD) -T stub/stub.ld -static --no-dynamic-linker -o $(A)/stub.elf $(A)/stub.o
	@if $(TOOLS)/llvm-readelf -S $(A)/stub.elf | grep -q '\.got\|\.data\|\.bss'; then echo "stub: needs relocation or data"; exit 1; fi
	$(OBJCOPY) -O binary $(A)/stub.elf $@

# ---- the Android binary ----
$(A)/%.o: src/%.c $(HDR)
	@mkdir -p $(A)
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) $(WARN) $(INC) -c $< -o $@
# C that runs in the kernel's context: no stack protector (its guard lives in bionic's TLS)
$(A)/kctx.o: src/kctx.c $(HDR)
	@mkdir -p $(A)
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) $(WARN) $(INC) -fno-stack-protector -c $< -o $@
$(A)/arch.o: src/arch_aarch64.S $(A)/stub.bin
	$(ANDROID_CC) -DXH_STUB_BIN='"$(A)/stub.bin"' -c $< -o $@
$(A)/loader_%.o: ../loader/src/%.c $(HDR)
	@mkdir -p $(A)
	$(ANDROID_CC) -std=c11 -D_POSIX_C_SOURCE=200809L $(CFLAGS) $(WARN) $(INC) -c $< -o $@
# The host bridges (runtime/bridges, the bridges agent's): network, sound, haptics, Bluetooth, CPU placement.
BRIDGES := ../bridges/build/android/libonebridges.a
# wifi=user's libslirp and glib, static, built for the NDK by ../bridges/user/deps/build-deps.sh into SLIRP. Without them the bridge is a stub
# that says so and xnuhost has no wifi=user (the log: "this build has no libslirp").
SLIRP ?= /root/asoft-rootless/slirp-deps/prefix
SLIRP_LIBS := $(if $(wildcard $(SLIRP)/lib/libslirp.a),-L$(SLIRP)/lib -lslirp -lglib-2.0 -lintl -lpcre2-8)
$(BRIDGES): FORCE
	$(MAKE) -s -C ../bridges NDK=$(NDK) SLIRP=$(SLIRP) build/android/libonebridges.a
# The camera's end in xnuhost (runtime/bridges/camera, fable-camera): the helper's socket and ring, the oneios,camera device.
CAMERA := ../bridges/camera/build/android/libonecamera.a
$(CAMERA): FORCE
	$(MAKE) -s -C ../bridges/camera NDK=$(NDK) build/android/libonecamera.a
FORCE:
# thread_wrap.o: every thread takes its fault signals (src/thread_wrap.c); in xnuhost only, so the tests that link
# the SRC objects do without the wrap.
$(A)/xnuhost: $(SRC:%=$(A)/%.o) $(A)/thread_wrap.o $(A)/kctx.o $(A)/arch.o $(patsubst ../loader/src/%.c,$(A)/loader_%.o,$(LOADER_SRC)) $(CAMERA) $(BRIDGES) $(GPU3D)
	$(ANDROID_CC) -static -Wl,--wrap=pthread_create -o $@ $^ $(SLIRP_LIBS) -lm

# ---- host unit tests ----
$(H)/test_xnuhost: tests/test_xnuhost.c $(PORTABLE:%=src/%.c) $(PORT_SRC) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -DXH_HOST_TEST -fsanitize=address,undefined tests/test_xnuhost.c $(PORTABLE:%=src/%.c) ../loader/src/adt.c ../loader/src/boot.c $(PORT_SRC) -lpthread -lm -o $@
# The real display.c (tests of test_xnuhost replace it) against a stand-in helper on the real socket.
$(H)/test_display_mode: tests/test_display_mode.c src/display.c src/fold.c src/pacing.c src/vsynclock.c src/config.c src/log.c src/threads.c $(PORT_SRC) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_display_mode.c src/display.c src/fold.c src/pacing.c src/vsynclock.c src/config.c src/log.c src/threads.c $(PORT_SRC) -lpthread -lm -o $@
# The image set (imageset.c) on stand-in files; ONEIOS_IMAGE_SET=DIR adds a real set's lists and trust caches.
# view-bench's round on a stand-in memfd (src/viewbench.c).
$(H)/test_viewbench: tests/test_viewbench.c src/viewbench.c src/log.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_viewbench.c src/viewbench.c src/log.c -lpthread -o $@
# The input socket's parser and its listener on a temporary folder (src/input_socket.c), with input.c's real filter and a recording stand-in for the device.
$(H)/test_input_socket: tests/test_input_socket.c tests/frame_path_stub.c src/input_socket.c src/fold.c src/input.c src/asoft_trackpad.c src/asoft_osk.c src/asoft_osk_session.c src/log.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_input_socket.c tests/frame_path_stub.c src/input_socket.c src/fold.c src/input.c src/asoft_trackpad.c src/asoft_osk.c src/asoft_osk_session.c src/log.c -lpthread -lm -o $@
# The virtio-input device's backlog and drain (src/virtio_input.c), with a stand-in for the virtio transport.
$(H)/test_virtio_input: tests/test_virtio_input.c src/virtio_input.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_virtio_input.c src/virtio_input.c -o $@
# The keyboard on the screen (src/asoft_osk.c), pure: its layout, keys and modifiers.
$(H)/test_asoft_osk: tests/test_asoft_osk.c src/asoft_osk.c src/asoft_osk.h
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_asoft_osk.c src/asoft_osk.c -lm -o $@
# The trackpad's gestures (src/asoft_trackpad.c), pure: frames of fingers in, mouse reports out.
$(H)/test_asoft_trackpad: tests/test_asoft_trackpad.c src/asoft_trackpad.c src/asoft_trackpad.h
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_asoft_trackpad.c src/asoft_trackpad.c -lm -o $@
# unmap-skip's bitmap (src/mapbits.h), pure: its rules and a randomized model of how task.c uses it.
$(H)/test_p16k: tests/test_p16k.c include/xnuhost/fill_run.h
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_p16k.c -o $@
$(H)/test_mapbits: tests/test_mapbits.c src/mapbits.h
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_mapbits.c -o $@
# threads.c: <session>/threads, the vCPUs' nice, the cap (2026-11-21).
$(H)/test_threads: tests/test_threads.c src/threads.c src/log.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_threads.c src/threads.c src/log.c -lpthread -o $@

# pacing.c: the frame pacer's decisions on made-up times (2026-12-12).
$(H)/test_pacing: tests/test_pacing.c src/pacing.c src/pacing.h
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) -fsanitize=address,undefined tests/test_pacing.c src/pacing.c -lm -o $@

# vsynclock.c and the kernel's side of its page (vsynclock_kernel.h): the panel's grid, the tick's loop, whole simulated runs (2026-12-13).
$(H)/test_vsynclock: tests/test_vsynclock.c src/vsynclock.c src/vsynclock.h src/vsynclock_kernel.h
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) -fsanitize=address,undefined tests/test_vsynclock.c src/vsynclock.c -lm -o $@

# lifeline.c: ASOFT_LIFE_FD's watcher and the data folder's lock wait (2026-12-10).
$(H)/test_lifeline: tests/test_lifeline.c src/lifeline.c src/log.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_lifeline.c src/lifeline.c src/log.c -lpthread -o $@

# gpuhost.c: asoft-gpu=remote's process: spawn, READY/gone lines, BYE and teardown, on stand-in children (2026-12-12).
$(H)/test_gpuhost: tests/test_gpuhost.c src/gpuhost.c src/log.c src/config.c $(PORT_SRC) $(LOADER_SRC) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_gpuhost.c src/gpuhost.c src/log.c src/config.c $(PORT_SRC) $(LOADER_SRC) -lpthread -o $@

# The guest console's display power lines (log.c): the parser, and the hook xh_log_raw hands them to.
# A foldable's lit panel (src/fold.c).
$(H)/test_fold: tests/test_fold.c src/fold.c src/log.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_fold.c src/fold.c src/log.c -lpthread -o $@
# Both panels at once for the app (src/foldview.c).
$(H)/test_foldview: tests/test_foldview.c src/foldview.c src/log.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_foldview.c src/foldview.c src/log.c -lpthread -o $@
$(H)/test_console_power: tests/test_console_power.c src/log.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_console_power.c src/log.c -lpthread -o $@
# The blob cache's logic (drm2kgsl/oneios_blobcache.h: key, LRU, budgets, punch drops, threads) with no KGSL.
$(H)/test_blobcache: tests/test_blobcache.c drm2kgsl/oneios_blobcache.h
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) -fsanitize=address,undefined tests/test_blobcache.c -lpthread -o $@
# The kernel's own host mappings at vm.max_map_count itself (src/mem.c): fills the test's own process to the host's limit.
$(H)/test_kva_limit: tests/test_kva_limit.c src/mem.c src/discard.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g -Wall -Isrc -Iinclude -I../loader/include tests/test_kva_limit.c src/discard.c -lpthread -o $@
# ... and the same range given back in slices beside threads that use it; `$(H)/test_kva_slice measure` times it against one whole flush.
$(H)/test_kva_slice: tests/test_kva_slice.c src/mem.c src/discard.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g -Wall -Isrc -Iinclude -I../loader/include tests/test_kva_slice.c src/discard.c -lpthread -o $@
$(H)/test_imageset: tests/test_imageset.c src/imageset.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_imageset.c src/imageset.c ../loader/src/adt.c ../loader/src/boot.c -lpthread -o $@

# The flush thread of the writable disk (src/virtio_blk.c), with fdatasync held back (--wrap); -tsan: the same under ThreadSanitizer.
BLK_FLUSH_SRC := tests/test_blk_flush.c src/virtio.c src/virtio_blk.c src/blk.c src/log.c src/threads.c
BLK_WRAP := -Wl,--wrap=fdatasync -Wl,--wrap=pread -Wl,--wrap=pwrite -Wl,--wrap=fallocate
$(H)/test_blk_flush: $(BLK_FLUSH_SRC) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined $(BLK_FLUSH_SRC) $(BLK_WRAP) -lpthread -o $@
$(H)/test_blk_flush_tsan: $(BLK_FLUSH_SRC) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=thread $(BLK_FLUSH_SRC) $(BLK_WRAP) -lpthread -o $@

# ---- the test kernel: our own freestanding AArch64 program wrapped as a Mach-O (no Apple files) ----
KERNEL_FLAGS := --target=aarch64-unknown-none-elf -O2 -ffreestanding -fno-builtin -fno-stack-protector -fpie -fvisibility=hidden \
                -fno-jump-tables -mbranch-protection=none -fno-asynchronous-unwind-tables -ffixed-x18 -nostdlib
$(H)/mkkernel: tests/mkkernel.c ../loader/tests/fixture.h
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 $(WARN) -I../loader/tests tests/mkkernel.c -o $@
$(A)/testkernel.elf: tests/testkernel.c tests/testkernel_cache.h tests/testkernel_p16k.h tests/testkernel.ld $(HDR)
	@mkdir -p $(A)
	$(TOOLS)/clang $(KERNEL_FLAGS) $(WARN) $(INC) -c tests/testkernel.c -o $(A)/testkernel.o
	$(LLD) -T tests/testkernel.ld -static -o $@ $(A)/testkernel.o
$(A)/testimage/kernel.kc: $(A)/testkernel.elf $(H)/mkkernel
	@mkdir -p $(A)/testimage $(A)/testdata
	$(H)/mkkernel $(A)/testkernel.elf $@ $(A)/testimage/os.img

check-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	@if [ -z "$(ARM64_NATIVE)$(QEMU)" ]; then echo "check-arm64: qemu-aarch64 not installed: skipped"; else \
	  rm -f $(A)/testdata/data.img; \
	  echo "check-arm64: booting the test kernel under $(or $(ARM64_RUN),this arm64 Linux kernel)"; \
	  timeout 30 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage --data $(A)/testdata --cpus 3 --ram 256M \
	     --display none --no-input --width 64 --height 64 2>&1 | tee $(A)/check.log; \
	  grep -q 'TESTKERNEL: all passed' $(A)/check.log && \
	  echo "check-arm64: ram=auto on a host of 3 GiB (ram-meminfo): the guest gets 1536 MiB" && \
	  printf 'MemTotal:        3145728 kB\nMemAvailable:    2097152 kB\n' > $(A)/meminfo-3g && rm -f $(A)/testdata/data.img && \
	  { timeout 30 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage --data $(A)/testdata --cpus 3 --set ram-meminfo=$(A)/meminfo-3g \
	     --display none --no-input --width 64 --height 64 > $(A)/ramauto.log 2>&1; \
	    grep -q 'ram=auto: host MemTotal 3072 MiB, MemAvailable 2048 MiB; the guest gets 1536 MiB' $(A)/ramauto.log && \
	    grep -q 'TESTKERNEL: all passed' $(A)/ramauto.log || { grep -E 'memory|FAIL|TESTKERNEL' $(A)/ramauto.log | tail -8; echo "check-arm64: ram=auto failed"; false; }; } && \
	  echo "check-arm64: a guest that keeps restarting: xnuhost starts again in place 8 times, then exit 3" && \
	  { XNUHOST_RUNNER="$(ARM64_RUN)" timeout 60 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage --data $(A)/testdata --cpus 1 --ram 256M \
	     --display none --no-input --width 64 --height 64 --boot-args testkernel-restart > $(A)/restart.log 2>&1; code=$$?; \
	    [ $$code = 3 ] && [ "$$(grep -c 'TESTKERNEL: restart' $(A)/restart.log)" = 9 ] || { tail -5 $(A)/restart.log; echo "check-arm64: restart: exit $$code"; false; }; }; fi

# xs_copy_state's aarch64 ldp/stp path (tests/stubcopy_checks.h), as a static arm64 program run under qemu-aarch64 (or natively on an arm64 Linux host).
$(A)/test_stubcopy: tests/test_stubcopy.c tests/stubcopy_checks.h $(HDR)
	@mkdir -p $(A)
	$(ANDROID_CC) -std=gnu11 -O2 $(WARN) $(INC) -static tests/test_stubcopy.c -o $@
check-stubcopy: $(A)/test_stubcopy
	@if [ -z "$(ARM64_NATIVE)$(QEMU)" ]; then echo "check-stubcopy: qemu-aarch64 not installed: skipped"; \
	else $(ARM64_RUN) $(A)/test_stubcopy; fi

# The overlay mode (an Android app's sandbox) on the test kernel, as an app starts it: xnuhost under the name `libxnuhost.so`, the audio helper
# beside it as `liboneiosaudio.so` (a stand-in: tests/audio_stub.c), the app's copy of the battery in <session>/power_supply. What it checks is in
# the log: the bridges the mode has and leaves off, the helper found beside the executable and started with the socket, the brightness and
# haptic files, the battery read from the app's copy, no wifi, and the test kernel's own verdict. check-arm64's remark about qemu applies.
$(A)/overlay/liboneiosaudio.so: tests/audio_stub.c ../bridges/audio/audio_proto.h
	@mkdir -p $(A)/overlay
	$(ANDROID_CC) -std=gnu11 -O2 $(WARN) -I../bridges/audio -static tests/audio_stub.c -o $@
check-overlay: $(A)/xnuhost $(A)/testimage/kernel.kc $(A)/overlay/liboneiosaudio.so tests/check-overlay.sh
	@if [ -z "$(ARM64_NATIVE)$(QEMU)" ] && [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ]; then echo "check-overlay: no qemu-aarch64 and no arm64 host: skipped"; \
	else bash tests/check-overlay.sh $(A) "$(ARM64_RUN)"; fi

# The refusal of a 2D-only build (gpu-renderer-check above), against a VIRGL that is not there; needs no NDK.
check-gpu-guard: tests/check-gpu-guard.sh
	@bash tests/check-gpu-guard.sh

# The trap path's costs (docs/booter.md 2.6a): the test kernel's benchmarks, then xnuhost's "perf:" report at the stop.
# BENCH_SET="--set spin-host=5 ..." tries other settings. Native on an arm64 Linux host; on an x86_64 PC under
# qemu-aarch64, where the times are qemu's (about 10x, no seccomp: `svc #0x80` rewritten by text_fixup): compare
# runs on the same host only. In the Mac's container: add -o build/android/xnuhost -o build/android/testkernel.elf.
bench-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	@rm -f $(A)/testdata/data.img
	timeout 120 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage --data $(A)/testdata --cpus 3 --ram 256M \
	   --display none --no-input --width 64 --height 64 --boot-args testkernel-bench$(BENCH_SCALE:%==%) $(BENCH_SET) 2>&1 | \
	   grep -E 'BENCH|perf:|TESTKERNEL: (all|FAIL)|hand-off'

# The parallel test (ported from upstream's babb0983): N threads of one task, one per vCPU, the same busy work at once; the
# speed-up for 1, 2, 4 and 8 threads. PAR_CPUS=8 vCPUs; PAR_SET="--set cpu-pin=2" pins vCPU i (and its thread) on host CPU i.
# It also checks the work: the target fails unless the run prints "PARALLEL: all passed", and when it times out.
PAR_CPUS ?= 8
parallel-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	@rm -f $(A)/testdata/data.img
	@timeout 300 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage --data $(A)/testdata --cpus $(PAR_CPUS) --ram 256M \
	   --display none --no-input --width 64 --height 64 --boot-args testkernel-parallel$(PAR_SCALE:%==%) $(PAR_SET) > $(A)/parallel.log 2>&1; code=$$?; \
	  grep -E 'PARALLEL|perf: [0-9.]+ s since|perf:   interrupt|TESTKERNEL: (all|FAIL)' $(A)/parallel.log; \
	  if [ $$code = 124 ]; then echo "parallel-arm64: timed out"; false; \
	  elif ! grep -q 'PARALLEL: all passed' $(A)/parallel.log; then tail -5 $(A)/parallel.log; echo "parallel-arm64: PARALLEL: all passed is missing (exit $$code)"; false; fi

# The run-window test: a signal lands on the vCPU between thread_run's last look at its line and its futex_wait (the test hook of
# XNUHOST_TEST_RUN_WINDOW), with the iOS thread looping. The run must end at once (an interrupt trap) and xnuhost's perf line must
# count no missed kick; with the signal handler's kick removed it counts one (the wait ran its whole 200 ms step).
runwindow-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	@mkdir -p $(A)/testdata-runwindow && rm -f $(A)/testdata-runwindow/data.img
	@XNUHOST_TEST_RUN_WINDOW=1 timeout 120 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage --data $(A)/testdata-runwindow --cpus 2 --ram 256M \
	   --display none --no-input --width 64 --height 64 --boot-args testkernel-runwindow > $(A)/runwindow.log 2>&1; code=$$?; \
	  grep -E 'RUNWINDOW|missed kicks' $(A)/runwindow.log | cut -c1-230; \
	  if [ $$code = 124 ]; then echo "runwindow-arm64: timed out"; false; \
	  elif ! grep -q 'RUNWINDOW: ok' $(A)/runwindow.log; then tail -5 $(A)/runwindow.log; echo "runwindow-arm64: RUNWINDOW: ok is missing (exit $$code)"; false; \
	  elif ! grep -q 'no kick sent): 0$$' $(A)/runwindow.log; then echo "runwindow-arm64: a futex step ran out with the line up and no kick sent (missed kicks is not 0)"; false; fi

# The CSSC islands end to end (src/x1_table.h): a task of the test kernel runs CSSC instructions with a table for its page (branches to
# islands, timer interrupts in them, all its memory unmapped now and then) and without (x1-islands=off: every one a SIGILL). Both must give
# what C does. Each run has a new data directory.
$(H)/mkx1table: tests/mkx1table.c tests/x1_islands_fixture.h src/x1.c src/x1_island.c src/depac_map.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 $(WARN) $(INC) tests/mkx1table.c src/x1.c src/x1_island.c src/depac_map.c -o $@
# Every island against the emulator it replaces, on the CPU (tools/x1/islandrun.c), and the scanner's proof on hand-made code.
$(A)/islandrun: tools/x1/islandrun.c src/x1.c src/x1_island.c $(HDR)
	@mkdir -p $(A)
	$(ANDROID_CC) -std=gnu11 -O2 $(WARN) $(INC) -static tools/x1/islandrun.c src/x1.c src/x1_island.c -o $@
$(H)/x1islands: tools/x1/x1islands.c src/x1.c src/x1_island.c src/x1_table.c src/depac_map.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O2 -g $(WARN) $(INC) tools/x1/x1islands.c src/x1.c src/x1_island.c src/x1_table.c src/depac_map.c -lpthread -o $@
x1-islandrun-arm64: $(A)/islandrun $(H)/x1islands
	$(H)/x1islands --self-test
	@if [ -z "$(ARM64_NATIVE)$(QEMU)" ]; then echo "x1-islandrun-arm64: qemu-aarch64 not installed: skipped"; else $(ARM64_RUN) $(A)/islandrun; fi
x1-islands-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc $(H)/mkx1table
	@if [ -z "$(ARM64_NATIVE)$(QEMU)" ]; then echo "x1-islands-arm64: qemu-aarch64 not installed: skipped"; else \
	  $(H)/mkx1table $(A)/test.x1islands || exit 1; for run in on:off on:on off:off; do i=$${run%:*}; d=$${run#*:}; data=$$(mktemp -d); \
	    QEMU_CPU=max timeout 300 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage --data $$data --cpus 3 --ram 256M \
	      --display none --no-input --width 64 --height 64 --set x1=on --set depac=$$d --set x1-table=$(A)/test.x1islands --set x1-islands=$$i \
	      --boot-args testkernel-x1-islands > $(A)/x1i-$$i-$$d.log 2>&1; code=$$?; \
	    echo "x1-islands-arm64: islands=$$i depac=$$d: exit $$code"; grep -E 'ISLANDS: |x1: |X1: |TESTKERNEL: (all|FAIL)|FAIL ' $(A)/x1i-$$i-$$d.log | cut -c1-260; \
	    [ $$code = 0 ] && grep -q 'X1: all passed' $(A)/x1i-$$i-$$d.log && grep -q "ISLANDS: $$i" $(A)/x1i-$$i-$$d.log || { tail -5 $(A)/x1i-$$i-$$d.log; exit 1; }; done; fi

# x1 end to end (src/x1.h): a task of the test kernel runs x1 instructions, rewritten, emulated by the stub's SIGILL handler, and
# mixed; with depac off (the host's keys sign) and on. Needs a CPU with PAC but without PAuth_LR and CSSC (qemu-user's max). On a
# CPU without PAC (the last run) depac is on by itself.
x1-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	@if [ -z "$(ARM64_NATIVE)$(QEMU)" ]; then echo "x1-arm64: qemu-aarch64 not installed: skipped"; else \
	  mkdir -p $(A)/testdata-x1; for run in off:max on:max on:cortex-a53; do d=$${run%:*}; cpu=$${run#*:}; rm -f $(A)/testdata-x1/data.img; \
	    QEMU_CPU=$$cpu timeout 120 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage --data $(A)/testdata-x1 --cpus 3 --ram 256M \
	      --display none --no-input --width 64 --height 64 --set x1=on --set depac=$$d --boot-args testkernel-x1 > $(A)/x1-$$d-$$cpu.log 2>&1; code=$$?; \
	    echo "x1-arm64: depac=$$d -cpu $$cpu: exit $$code"; grep -E 'X1: |TESTKERNEL: (all|FAIL)|FAIL ' $(A)/x1-$$d-$$cpu.log | cut -c1-200; \
	    [ $$code = 0 ] && grep -q 'X1: all passed' $(A)/x1-$$d-$$cpu.log || { tail -5 $(A)/x1-$$d-$$cpu.log; exit 1; }; done; fi

# The signal handlers' tests (2026-12-13): each boots one test of testkernel.c and wants its "ok" line.
#   kvaflush-arm64    the timer signal's frame walk while the kernel's range is flushed every 200 us, and given back in slices
#   trapunmap-arm64   the stub's handler while the trapping instruction's page is unmapped; an unasked task death
#   ldraa-arm64       depac on a CPU without PAC: the stub's load from a page not mapped yet (needs qemu)
define SIGTEST
	@mkdir -p $(A)/testdata-$(1) && rm -f $(A)/testdata-$(1)/data.img
	@$(2) timeout 120 $(3) $(A)/xnuhost --mode bench --image $(A)/testimage --data $(A)/testdata-$(1) --ram 256M \
	   --display none --no-input --width 64 --height 64 --boot-args testkernel-$(1) $(4) > $(A)/$(1).log 2>&1; code=$$?; \
	  grep -E '$(5):|TEST:|xnuhost !!|unasked' $(A)/$(1).log | head -12 | cut -c1-230; \
	  if [ $(1) = trapunmap ] && ! grep -q 'died unasked: exit code 9' $(A)/$(1).log; then echo "trapunmap-arm64: no line for the task's unasked death"; false; fi; \
	  if ! grep -q '$(5): ok' $(A)/$(1).log; then grep -v '^ *$$' $(A)/$(1).log | tail -4 | cut -c1-200; echo "$(1)-arm64: $(5): ok is missing (exit $$code)"; false; else echo "$(1)-arm64: passed"; fi
endef
kvaflush-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	$(call SIGTEST,kvaflush,XNUHOST_TEST_KVA_FLUSH=200,$(ARM64_RUN),--cpus 1,KVAFLUSH)
	$(call SIGTEST,kvaflush,XNUHOST_TEST_KVA_SLICE=200,$(ARM64_RUN),--cpus 1,KVAFLUSH)
	@mkdir -p $(A)/testdata-handlerfault && rm -f $(A)/testdata-handlerfault/data.img
	@XNUHOST_TEST_KVA_FLUSH=200 XNUHOST_TEST_HANDLER_FAULT=1 timeout 120 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage \
	   --data $(A)/testdata-handlerfault --cpus 1 --ram 256M --display none --no-input --width 64 --height 64 \
	   --boot-args testkernel-kvaflush > $(A)/handlerfault.log 2>&1; code=$$?; grep 'xnuhost !!' $(A)/handlerfault.log | head -6; \
	  grep -q 'fault inside the signal handler: stage, thread 0x0000000000000004' $(A)/handlerfault.log || \
	  { echo "kvaflush-arm64: a fault inside the handler left no line (exit $$code)"; false; }
trapunmap-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	$(call SIGTEST,trapunmap,,$(ARM64_RUN),--cpus 2 --set map-defer=0,TRAPUNMAP)
#   lostkick-arm64    the kick of a looping iOS thread is lost four times: the vCPU is reported as stalled and the kick sent again
lostkick-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	@mkdir -p $(A)/testdata-lostkick && rm -f $(A)/testdata-lostkick/data.img
	@XNUHOST_TEST_RUN_WINDOW=1 XNUHOST_TEST_LOST_KICKS=4 timeout 120 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage \
	   --data $(A)/testdata-lostkick --cpus 2 --ram 256M --display none --no-input --width 64 --height 64 \
	   --boot-args testkernel-runwindow > $(A)/lostkick.log 2>&1; code=$$?; grep -E '(stall|tasks):|RUNWINDOW' $(A)/lostkick.log | cut -c1-230; \
	  if grep -q 'RUNWINDOW: ok' $(A)/lostkick.log && grep -q 'stall: cpu0 has taken no interrupt' $(A)/lostkick.log && \
	     grep -q 'stall:   the iOS thread:' $(A)/lostkick.log && grep -q 'not answered in 1 s' $(A)/lostkick.log; \
	  then echo "lostkick-arm64: passed"; else echo "lostkick-arm64: FAIL (exit $$code)"; false; fi
# 16 KiB VM pages over 4 KiB table entries (tests/testkernel_p16k.h). FILL16_MOST: thousands of pages; this PC's vm.max_map_count is 1048576.
FILL16_MOST ?= 80
fill16-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	$(call SIGTEST,fill16,,$(ARM64_RUN),--cpus 2,FILL16)
costs16-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	@mkdir -p $(A)/testdata-costs16
	@timeout 300 $(ARM64_RUN) $(A)/xnuhost --mode bench --image $(A)/testimage --data $(A)/testdata-costs16 --cpus 1 --ram 256M --display none --no-input \
	   --width 64 --height 64 --boot-args testkernel-costs16 2>&1 | grep -E 'COSTS16'

ldraa-arm64: $(A)/xnuhost $(A)/testimage/kernel.kc
	@if [ -z "$(QEMU)" ]; then echo "ldraa-arm64: qemu-aarch64 not installed: skipped"; false; fi
	$(call SIGTEST,ldraa,,$(QEMU) -cpu cortex-a76,--cpus 1 --set depac=on,LDRAA)

# asoft-cache-file (src/cachefile.c): its table, on the host; then the whole of it with the test kernel, a made-up image and a made-up cache.
# (the fixup's own sources: a table is bound to what the text fixup changes)
FIXUP_SRC := src/insn.c src/x1.c src/x1_island.c src/x1_table.c src/depac.c src/depac_map.c
$(H)/test_cachefile: tests/test_cachefile.c src/cachefile.c src/imageset.c src/log.c $(FIXUP_SRC) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_cachefile.c src/cachefile.c src/imageset.c src/log.c $(FIXUP_SRC) ../loader/src/adt.c ../loader/src/boot.c -lpthread -o $@
$(H)/mkcacheset: tests/mkcacheset.c src/imageset.c src/log.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O2 $(WARN) $(INC) tests/mkcacheset.c src/imageset.c src/log.c ../loader/src/adt.c ../loader/src/boot.c -lpthread -o $@
# which pages of code the text fixup changes, for tools/cachefile/mkcachetab.py
$(H)/fixpages: tools/cachefile/fixpages.c $(FIXUP_SRC) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O2 $(WARN) $(INC) -D_GNU_SOURCE tools/cachefile/fixpages.c $(FIXUP_SRC) -o $@
check-cachefile: $(A)/xnuhost $(A)/testimage/kernel.kc $(H)/mkcacheset $(H)/test_cachefile $(H)/fixpages
	$(H)/test_cachefile
	sh tests/check-fixpages.sh $(H)/fixpages
	sh tests/check-cachefile.sh $(A)/xnuhost $(A)/testimage/kernel.kc $(H)/mkcacheset $(H)/fixpages $(ARM64_RUN)

# (runwindow-arm64 has its own data folder: make test -j runs it beside check-arm64, and two xnuhosts cannot share one.)
# The tests create devices and never free them: leak detection off, the other checks on.
test: $(H)/test_xnuhost $(H)/test_blk_flush $(H)/test_blk_flush_tsan $(H)/test_fold $(H)/test_foldview $(H)/test_display_mode $(H)/test_viewbench $(H)/test_input_socket $(H)/test_virtio_input $(H)/test_asoft_trackpad $(H)/test_asoft_osk $(H)/test_console_power $(H)/test_threads $(H)/test_mapbits $(H)/test_p16k $(H)/test_lifeline $(H)/test_gpuhost $(H)/test_pacing $(H)/test_vsynclock $(H)/test_imageset $(H)/test_blobcache $(H)/test_kva_limit $(H)/test_kva_slice $(TEST_DRM2KGSL) $(TEST_GPU_LEAKS) check-arm64 check-overlay check-gpu-guard check-stubcopy runwindow-arm64 x1-arm64 x1-islands-arm64 x1-islandrun-arm64 kvaflush-arm64 trapunmap-arm64 lostkick-arm64 check-cachefile
	ASAN_OPTIONS=detect_leaks=0 $(H)/test_xnuhost
	ASAN_OPTIONS=detect_leaks=0 $(H)/test_blk_flush
	setarch $$(uname -m) -R $(H)/test_blk_flush_tsan     # fixed addresses: TSan refuses some of the random ones
	ASAN_OPTIONS=detect_leaks=0 $(H)/test_display_mode
	$(H)/test_viewbench
	$(H)/test_input_socket
	$(H)/test_fold
	$(H)/test_foldview
	$(H)/test_virtio_input
	$(H)/test_asoft_trackpad
	$(H)/test_asoft_osk
	$(H)/test_console_power
	$(H)/test_threads
	$(H)/test_mapbits
	$(H)/test_p16k
	$(H)/test_lifeline
	$(H)/test_pacing
	$(H)/test_vsynclock
	$(H)/test_gpuhost
	$(if $(TEST_DRM2KGSL),ASAN_OPTIONS=detect_leaks=0 $(TEST_DRM2KGSL))
	$(H)/test_kva_limit
	$(H)/test_kva_slice
	$(H)/test_kva_slice measure
	$(if $(TEST_GPU_LEAKS),ASAN_OPTIONS=detect_leaks=1 $(TEST_GPU_LEAKS))
	ASAN_OPTIONS=detect_leaks=1 $(H)/test_blobcache
	ASAN_OPTIONS=detect_leaks=0 $(H)/test_imageset

clean:
	rm -rf build
.PHONY: all test check-cachefile check-arm64 check-overlay check-gpu-guard gpu-renderer-check bench-arm64 parallel-arm64 check-stubcopy lostkick-arm64 runwindow-arm64 x1-arm64 x1-islands-arm64 x1-islandrun-arm64 kvaflush-arm64 trapunmap-arm64 ldraa-arm64 fill16-arm64 costs16-arm64 clean
