# Host bridges of OneiOS (docs/hardware.md).
#   make            build/android/libonebridges.a (linked into xnuhost) and build/android/oneios-audio,
#                   build/android/bridgectl (the on-phone test tool)
#   make test       unit tests on the build host (no phone, no Apple files), with ASan and UBSan
#   make test-binder the Bluetooth HAL clients (HIDL and AIDL) against fake HALs, and the Wi-Fi supplicant client against a fake
#                   supplicant, on a real binder driver (a binderfs mounted in a user namespace:
#                   CONFIG_ANDROID_BINDERFS, no root); skipped without it
include $(dir $(lastword $(MAKEFILE_LIST)))../host.mk
ANDROID_CC ?= $(TOOLS)/aarch64-linux-android30-clang
ANDROID_AR ?= $(TOOLS)/llvm-ar
# where the Android test binaries run: an arm64 Linux host as it is, else this PC's qemu-aarch64 (or its binfmt entry)
QEMU ?= $(shell command -v qemu-aarch64 2>/dev/null)
ARM64_NATIVE := $(if $(filter Linux,$(HOST_OS)),$(filter aarch64 arm64,$(HOST_ARCH)))
ARM64_RUN := $(if $(ARM64_NATIVE),,$(QEMU))
XNUHOST := ../xnuhost
WARN := -Wall -Wextra -Werror
INC := -Iinclude -I../../drivers/bridge -I../../drivers/net -I$(XNUHOST)/src -I$(XNUHOST)/include
CFLAGS ?= -O2 -g
WIFI := wifi/frames wifi/station wifi/wlan wifi/sim wifi/aidl_parcel wifi/aidl_binder wifi/supplicant
QMI := qmi/qmi_core qmi/qmi_msgs qmi/qmi_sim qmi/qmi_actions qmi/netcfg qmi/sms_pdu qmi/modem_state
QMUXP := qmi/qmux_proxy
BBAND := baseband/baseband baseband/sim baseband/celldata baseband/callaudio
CORE := cpu/topology port/port publish/publish haptics/haptic net/net bt/hci bt/hci_sim bt/hidl_parcel bt/hci_hidl bt/hci_aidl audio/backend brightness/brightness battery/battery thermal/thermal thermal/hostcap $(WIFI) $(QMI)
DEVICES := devices/bridge_dev devices/virtio_net devices/virtio_snd user/user_net
# wifi=user (user/user_net.c): user-mode NAT with libslirp. The NDK build of libslirp + glib is made by user/deps/build-deps.sh into SLIRP
# (default /root/asoft-rootless/slirp-deps/prefix); without it user_net.c compiles to a stub that says so (BR_NO_SLIRP) and xnuhost has no
# wifi=user. The host test of the device tests (test_bridges) never links libslirp: its own test of this is test_user_net.
SLIRP ?= /root/asoft-rootless/slirp-deps/prefix
SLIRP_HAVE := $(wildcard $(SLIRP)/lib/libslirp.a)
HDR := $(wildcard include/bridges/*.h baseband/*.h qmi/*.h bt/*.h audio/*.h brightness/*.h battery/*.h thermal/*.h wifi/*.h ../../drivers/bridge/*.h ../../drivers/net/*.h $(XNUHOST)/src/xnuhost.h)
A := build/android
H := build/host
$(A)/user/user_net.o: CFLAGS += $(if $(SLIRP_HAVE),-I$(SLIRP)/include/slirp -DBR_SLIRP_RESOLV_SETTER,-DBR_NO_SLIRP)
$(A)/user/user_net.o: $(SLIRP_HAVE)

all: $(A)/libonebridges.a $(A)/oneios-audio $(A)/liboneiosaudio.so $(A)/bridgectl $(A)/wifictl $(A)/qmictl $(A)/qmuxctl brightctl batteryctl thermalctl
brightctl:
	$(MAKE) -C brightness NDK="$(NDK)"
batteryctl:
	$(MAKE) -C battery NDK="$(NDK)"
thermalctl:
	$(MAKE) -C thermal NDK="$(NDK)"

$(A)/%.o: %.c $(HDR)
	@mkdir -p $(dir $@)
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) $(WARN) $(INC) -c $< -o $@
$(A)/libonebridges.a: $(CORE:%=$(A)/%.o) $(QMUXP:%=$(A)/%.o) $(BBAND:%=$(A)/%.o) $(DEVICES:%=$(A)/%.o)
	@rm -f $@
	$(ANDROID_AR) rcs $@ $^
# The AAudio helper: dynamic (libaaudio.so is a system library), everything else of it static.
$(A)/oneios-audio: audio/aaudio_helper.c audio/audio_proto.h
	@mkdir -p $(A)
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) $(WARN) -Iaudio audio/aaudio_helper.c -laaudio -o $@
# The same program for the overlay mode, named for an app's native library folder (the only place an app may execute from: the APK's
# jniLibs/arm64-v8a/liboneiosaudio.so, started by xnuhost from beside its own libxnuhost.so), stripped. An ELF executable under a lib*.so name.
$(A)/liboneiosaudio.so: $(A)/oneios-audio
	$(TOOLS)/llvm-strip -o $@ $<
$(A)/bridgectl: tools/bridgectl.c $(CORE:%=$(A)/%.o)
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) $(WARN) $(INC) -static tools/bridgectl.c $(CORE:%=$(A)/%.o) -lm -o $@
# wifictl: the Wi-Fi bridge without xnuhost (status and scan read only; join takes wlan0 as a session does).
$(A)/wifictl: tools/wifictl.c $(CORE:%=$(A)/%.o) devices/virtio_net.c
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) $(WARN) $(INC) -static tools/wifictl.c $(CORE:%=$(A)/%.o) -lm -o $@

# qmictl: the modem over QMI on QRTR (read-only GETs are safe beside One UI; see tools/qmictl.c).
$(A)/qmictl: tools/qmictl.c $(QMI:%=$(A)/%.o)
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) $(WARN) $(INC) -static tools/qmictl.c $(QMI:%=$(A)/%.o) -o $@

# qmuxctl: the QMUX proxy against the real modem (selftest = read-only requests; see tools/qmuxctl.c).
$(A)/qmuxctl: tools/qmuxctl.c $(QMI:%=$(A)/%.o) $(QMUXP:%=$(A)/%.o)
	$(ANDROID_CC) -std=gnu11 $(CFLAGS) $(WARN) $(INC) -static tools/qmuxctl.c $(QMI:%=$(A)/%.o) $(QMUXP:%=$(A)/%.o) -o $@

$(H)/test_qmux: tests/test_qmux.c $(QMI:%=%.c) $(QMUXP:%=%.c) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_qmux.c $(QMI:%=%.c) $(QMUXP:%=%.c) -lpthread -o $@

$(H)/test_qmi: tests/test_qmi.c $(QMI:%=%.c) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_qmi.c $(QMI:%=%.c) -lpthread -o $@

$(H)/test_sms: tests/test_sms.c qmi/sms_pdu.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_sms.c qmi/sms_pdu.c -o $@

$(H)/test_bridges: tests/test_bridges.c $(CORE:%=%.c) $(QMUXP:%=%.c) $(BBAND:%=%.c) $(DEVICES:%=%.c) $(XNUHOST)/src/virtio.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -DBR_NO_SLIRP -fsanitize=address,undefined tests/test_bridges.c $(CORE:%=%.c) $(QMUXP:%=%.c) $(BBAND:%=%.c) $(DEVICES:%=%.c) $(XNUHOST)/src/virtio.c -lpthread -o $@

# wifi=user's own host test: this PC's libslirp (libslirp-dev) behind the real user_net.c and station, with a guest made of frames. The
# libslirp on the PC is an unpatched 4.x (no slirp_set_resolv_conf): the DNS file is not exercised here, the NAT path is.
SLIRP_PC_CFLAGS := $(shell pkg-config --cflags slirp 2>/dev/null)
SLIRP_PC_LIBS := $(shell pkg-config --libs slirp 2>/dev/null)
USER_TEST := tests/test_user_net.c user/user_net.c wifi/station.c wifi/frames.c net/net.c cpu/topology.c
$(H)/test_user_net: $(USER_TEST) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) $(SLIRP_PC_CFLAGS) -fsanitize=address,undefined $(USER_TEST) $(SLIRP_PC_LIBS) -lpthread -o $@
# The same test with the NDK build of libslirp and glib (patched: the DNS file is settable), static in bionic, run where arm64 runs (an arm64 host,
# or this PC's qemu-aarch64 binfmt entry): the library xnuhost links is the one that is tested, DHCP, ARP, UDP, TCP and DNS forwarding included.
$(A)/test_user_net: $(USER_TEST) $(HDR) $(SLIRP_HAVE)
	@mkdir -p $(A)
	$(ANDROID_CC) -std=gnu11 -O1 -g $(WARN) $(INC) -I$(SLIRP)/include/slirp -DBR_SLIRP_RESOLV_SETTER -static $(USER_TEST) -L$(SLIRP)/lib -lslirp -lglib-2.0 -lintl -lpcre2-8 -lm -o $@
check-user-net: $(A)/test_user_net
	@if [ -z "$(ARM64_NATIVE)" ] && [ ! -e /proc/sys/fs/binfmt_misc/qemu-aarch64 ] && [ -z "$(QEMU)" ]; then echo "check-user-net: no arm64 host and no qemu-aarch64: skipped"; else $(ARM64_RUN) $(A)/test_user_net; fi

# The port file's reader and store, and the sites that read it through a fake sysfs of their own (tests/test_port.c).
$(H)/test_port: tests/test_port.c port/port.c cpu/topology.c $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined tests/test_port.c port/port.c cpu/topology.c -lpthread -o $@

# The Wi-Fi bridge's pure parts: frames, the station against a fake radio, the AIDL parcels, the join's plan.
WIFI_TEST := tests/test_wifi.c wifi/frames.c wifi/station.c wifi/sim.c wifi/aidl_parcel.c wifi/aidl_binder.c wifi/supplicant.c cpu/topology.c port/port.c
$(H)/test_wifi: $(WIFI_TEST) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined $(WIFI_TEST) -lpthread -o $@

BINDER_TEST := tests/test_hidl_binder.c bt/hci.c bt/hidl_parcel.c bt/hci_hidl.c cpu/topology.c port/port.c
$(H)/test_hidl_binder: $(BINDER_TEST) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined $(BINDER_TEST) -lpthread -o $@
# The supplicant client against a fake service manager and supplicant (tests/test_aidl_binder.c), both ends on aidl.h.
AIDL_TEST := tests/test_aidl_binder.c wifi/aidl_parcel.c wifi/aidl_binder.c wifi/supplicant.c cpu/topology.c port/port.c
$(H)/test_aidl_binder: $(AIDL_TEST) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined $(AIDL_TEST) -lpthread -o $@
# The AIDL Bluetooth HAL client against a fake servicemanager and IBluetoothHci (tests/test_bt_aidl.c), both ends on aidl.h.
BT_AIDL_TEST := tests/test_bt_aidl.c bt/hci.c bt/hci_aidl.c wifi/aidl_parcel.c wifi/aidl_binder.c cpu/topology.c port/port.c
$(H)/test_bt_aidl: $(BT_AIDL_TEST) $(HDR)
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) $(INC) -fsanitize=address,undefined $(BT_AIDL_TEST) -lpthread -o $@
# The AAudio helper against a fake AAudio (tests/fake/aaudio): its ring, drift steering, stop; real time, about 20 s.
$(H)/test_audio_helper: tests/test_audio_helper.c audio/aaudio_helper.c audio/audio_proto.h tests/fake/aaudio/AAudio.h
	@mkdir -p $(H)
	$(CC) -std=gnu11 -O1 -g $(WARN) -Itests/fake -Iaudio -fsanitize=address,undefined tests/test_audio_helper.c -ldl -lpthread -lm -o $@

# The binderfs is mounted on build/host/binderfs inside the namespace only; it goes with the namespace.
test-binder: $(H)/test_hidl_binder $(H)/test_aidl_binder $(H)/test_bt_aidl
	@if ! grep -qw binder /proc/filesystems; then echo "test-binder: skipped (no binderfs in this kernel)"; exit 0; fi; \
	mkdir -p $(H)/binderfs; \
	unshare -Urm sh -c 'mount -t binder binder "$$1" && ASAN_OPTIONS=detect_leaks=0 ONEIOS_HWBINDER="$$1/hwbinder" "$$2" && ASAN_OPTIONS=detect_leaks=0 ONEIOS_BINDER="$$1/binder" "$$3" && ASAN_OPTIONS=detect_leaks=0 ONEIOS_BINDER="$$1/binder" "$$4"' sh $(H)/binderfs $(H)/test_hidl_binder $(H)/test_aidl_binder $(H)/test_bt_aidl

test: $(H)/test_bridges $(H)/test_port $(H)/test_wifi $(H)/test_qmi $(H)/test_qmux $(H)/test_sms $(H)/test_audio_helper $(if $(SLIRP_PC_LIBS),$(H)/test_user_net) test-binder check-user-net
	ASAN_OPTIONS=detect_leaks=0 $(H)/test_bridges   # the devices live as long as xnuhost: the transport has no destroy
	$(if $(SLIRP_PC_LIBS),ASAN_OPTIONS=detect_leaks=0 $(H)/test_user_net,@echo "test_user_net: skipped (no libslirp-dev on this PC)")
	$(H)/test_port
	$(H)/test_wifi
	$(H)/test_qmi
	$(H)/test_qmux
	$(H)/test_sms
	$(MAKE) -C brightness test
	$(MAKE) -C battery test
	$(MAKE) -C thermal test
	ASAN_OPTIONS=detect_leaks=0 $(H)/test_audio_helper   # the fake streams are kept for the checks

clean:
	rm -rf build
.PHONY: all test test-binder check-user-net clean brightctl batteryctl thermalctl
