#!/bin/sh
# OneiOS Standalone Project Treble boot entrypoint (/system/bin/oneios-treble-init).
# Started by /system/etc/init/oneios-treble.rc after post-fs-data has mounted /data.
# Runs xnuhost directly over unmodified /vendor Treble HALs with zero Android framework.
#
# Safety contract (AGENTS.md / oneos/interface.md):
# - Never touches /sys/power, never grabs side keys, never reboots.
# - Never auto-marks slot _b successful (bootloader auto-rolls back to slot _a on failure
#   until the host explicitly runs `scripts/treble/build-gsi.sh mark-good`).
# - Always keeps adbd running so root ADB debugging/recovery works even if staging is missing.
set -eu

STAGE=/data/local/tmp/oneios
LOG_DIR=$STAGE/logs
SESSION_DIR=$STAGE/session
CONF_DIR=$STAGE/config
INIT_LOG=$LOG_DIR/treble-init.log
XNUHOST_LOG=$LOG_DIR/xnuhost.log
XNUHOST_BIN=$STAGE/runtime/bin/xnuhost
IMAGE_MANIFEST=$STAGE/image/manifest.json
CONF_FILE=$CONF_DIR/xnuhost.conf
A64_TABLE=$CONF_DIR/a64-patch-table.bin

mkdir -p "$LOG_DIR" "$SESSION_DIR" "$CONF_DIR" 2>/dev/null || true

log_line() {
	ts=$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo "boot")
	printf '[%s] oneios-treble: %s\n' "$ts" "$*" >>"$INIT_LOG" 2>/dev/null || true
}

klog() {
	log_line "$*"
	if [ -w /dev/kmsg ]; then
		printf '<6>oneios-treble: %s\n' "$*" >/dev/kmsg 2>/dev/null || true
	fi
}

slot=$(getprop ro.boot.slot_suffix 2>/dev/null || echo "unknown")
klog "init starting (slot=${slot})"

# Ensure adb_root, adbd, and USB configfs UDC are active so root ADB is always reachable
# without system_server's UsbDeviceManager.
setprop ro.oneios.treble.standalone 1 2>/dev/null || true
setprop persist.sys.usb.config adb 2>/dev/null || true
setprop service.adb.root 1 2>/dev/null || true
stop vendor.usbgadget-hal 2>/dev/null || true
start adb_root 2>/dev/null || true
setprop sys.usb.configfs 1 2>/dev/null || true
setprop sys.usb.config adb 2>/dev/null || true
start adbd 2>/dev/null || true
usb_cfgfs=$(getprop sys.usb.configfs 2>/dev/null || true)
usb_ctrl=$(getprop sys.usb.controller 2>/dev/null || true)
if [ -z "$usb_ctrl" ]; then
	for u in /sys/class/udc/*; do
		[ -e "$u" ] || continue
		usb_ctrl=$(basename "$u")
		setprop sys.usb.controller "$usb_ctrl" 2>/dev/null || true
		break
	done
fi
usb_ffs=$(getprop sys.usb.ffs.ready 2>/dev/null || true)
usb_udc=$(cat /config/usb_gadget/g1/UDC 2>/dev/null || true)
if [ -z "$usb_udc" ] && [ -n "$usb_ctrl" ] && [ -d /config/usb_gadget/g1/functions/ffs.adb ]; then
	echo 0x18d1 >/config/usb_gadget/g1/idVendor 2>/dev/null || true
	echo 0x4e11 >/config/usb_gadget/g1/idProduct 2>/dev/null || true
	echo adb >/config/usb_gadget/g1/configs/b.1/strings/0x409/configuration 2>/dev/null || true
	if [ ! -e /config/usb_gadget/g1/configs/b.1/f1 ] && [ ! -e /config/usb_gadget/g1/configs/b.1/function0 ]; then
		ln -s /config/usb_gadget/g1/functions/ffs.adb /config/usb_gadget/g1/configs/b.1/f1 2>/dev/null || true
	fi
	if [ ! -e /config/usb_gadget/g1/os_desc/b.1 ]; then
		ln -s /config/usb_gadget/g1/configs/b.1 /config/usb_gadget/g1/os_desc/b.1 2>/dev/null || true
	fi
	echo "$usb_ctrl" >/config/usb_gadget/g1/UDC 2>/dev/null || true
	setprop sys.usb.state adb 2>/dev/null || true
	usb_udc=$(cat /config/usb_gadget/g1/UDC 2>/dev/null || true)
fi
klog "adbd ensured active (configfs=${usb_cfgfs:-?} ctrl=${usb_ctrl:-?} ffs_ready=${usb_ffs:-?} udc=${usb_udc:-empty})"

# Guard against duplicate invocation if already running.
if [ -r "$SESSION_DIR/xnuhost.pid" ]; then
	old_pid=$(cat "$SESSION_DIR/xnuhost.pid" 2>/dev/null || true)
	if [ -n "$old_pid" ] && kill -0 "$old_pid" 2>/dev/null; then
		if tr '\0' ' ' <"/proc/$old_pid/cmdline" 2>/dev/null | grep -q xnuhost; then
			klog "xnuhost already running (pid=${old_pid}); exiting duplicate init"
			exit 0
		fi
	fi
fi

# post-fs-data has already mounted /data before `on boot` runs; verify staged payload directly.
if [ ! -x "$XNUHOST_BIN" ] || [ ! -f "$IMAGE_MANIFEST" ]; then
	klog "staged OneiOS payload incomplete (xnuhost=${XNUHOST_BIN} manifest=${IMAGE_MANIFEST}); leaving adbd up"
	exit 0
fi

# Stop any running vendor HWC composer so /dev/dri/card0 DRM master is free for xnuhost.
for svc in \
	vendor.hwcomposer-2-4 \
	vendor.hwcomposer-2-3 \
	vendor.hwcomposer-2-2 \
	vendor.hwcomposer-2-1 \
	vendor.qti.hardware.display.composer; do
	stop "$svc" 2>/dev/null || true
done

dyn_hwc=$(getprop 2>/dev/null | sed -n 's/^\[init\.svc\.\([^]]*composer[^]]*\)\]: \[\(running\|restarting\)\]/\1/p' || true)
for svc in $dyn_hwc; do
	klog "stopping vendor composer service: ${svc}"
	stop "$svc" 2>/dev/null || true
done

# Unblank backlight and ensure visible (>= 25% -> 50%) brightness before KMS modeset.
# Never touches /sys/power.
for bl_dir in /sys/class/backlight/* /sys/class/leds/lcd-backlight; do
	[ -d "$bl_dir" ] || continue
	if [ -w "$bl_dir/bl_power" ]; then
		bl_pwr=$(cat "$bl_dir/bl_power" 2>/dev/null || true)
		if [ -n "$bl_pwr" ] && [ "$bl_pwr" != "0" ]; then
			echo 0 >"$bl_dir/bl_power" 2>/dev/null || true
			log_line "unblanked ${bl_dir}/bl_power (was ${bl_pwr})"
		fi
	fi
	[ -w "$bl_dir/brightness" ] && [ -r "$bl_dir/max_brightness" ] || continue
	bl_max=$(cat "$bl_dir/max_brightness" 2>/dev/null || true)
	bl_cur=$(cat "$bl_dir/brightness" 2>/dev/null || true)
	case "$bl_max" in ''|*[!0-9]*|0) continue ;; esac
	case "$bl_cur" in ''|*[!0-9]*) bl_cur=0 ;; esac
	bl_min=$((bl_max / 4))
	bl_boot=$((bl_max / 2))
	[ "$bl_boot" -ge 1 ] || bl_boot=1
	if [ "$bl_cur" -lt "$bl_min" ]; then
		echo "$bl_boot" >"$bl_dir/brightness" 2>/dev/null || true
		log_line "bumped ${bl_dir}/brightness from ${bl_cur} to ${bl_boot} (max=${bl_max})"
	fi
done

# Unlock full CPU clocks (performance governor) and disable Qualcomm core_ctl isolation.
for p in /sys/devices/system/cpu/cpufreq/policy*; do
	[ -w "$p/scaling_governor" ] || continue
	echo performance >"$p/scaling_governor" 2>/dev/null || true
done

for c in /sys/devices/system/cpu/cpu*/core_ctl; do
	[ -w "$c/min_cpus" ] && [ -r "$c/max_cpus" ] || continue
	max_cpus=$(cat "$c/max_cpus" 2>/dev/null || true)
	[ -n "$max_cpus" ] && echo "$max_cpus" >"$c/min_cpus" 2>/dev/null || true
done

# Unlock full KGSL GPU clocks (no caps of ours on the GPU).
if [ -d /sys/class/kgsl/kgsl-3d0 ]; then
	for pair in \
		"/sys/class/kgsl/kgsl-3d0/devfreq/governor:performance" \
		"/sys/class/kgsl/kgsl-3d0/min_pwrlevel:0" \
		"/sys/class/kgsl/kgsl-3d0/max_pwrlevel:0"; do
		node=${pair%%:*}
		want=${pair#*:}
		[ -w "$node" ] || continue
		echo "$want" >"$node" 2>/dev/null || true
	done
fi

# Drop page cache and compact zram so MemAvailable is maximized before xnuhost mlocks guest RAM.
sync 2>/dev/null || true
echo 3 >/proc/sys/vm/drop_caches 2>/dev/null || true
if [ -w /sys/block/zram0/compact ]; then
	echo 1 >/sys/block/zram0/compact 2>/dev/null || true
fi

ncpu=$(nproc 2>/dev/null || grep -c '^processor' /proc/cpuinfo 2>/dev/null || echo 8)
case "$ncpu" in ''|*[!0-9]*|0) ncpu=8 ;; esac

rm -f "$SESSION_DIR/xnuhost.pid" "$SESSION_DIR/ready"
if [ -f "$XNUHOST_LOG" ]; then
	mv -f "$XNUHOST_LOG" "$LOG_DIR/xnuhost.prev.log" 2>/dev/null || true
fi

set -- \
	--image "$STAGE/image" \
	--data "$STAGE/data" \
	--session "$SESSION_DIR" \
	--runtime "$STAGE/runtime" \
	--display drm \
	--cpus "$ncpu" \
	--mode takeover \
	--set ram-session-reserve=256M

# Pass staged a64-patch-table.bin via xnuhost's `a64-table` key unless xnuhost.conf sets it.
if [ -f "$A64_TABLE" ]; then
	if ! [ -f "$CONF_FILE" ] || ! grep -Eq '^[[:space:]]*a64-table[[:space:]]*=' "$CONF_FILE"; then
		set -- "$@" --set "a64-table=$A64_TABLE"
	fi
fi

if [ -f "$CONF_FILE" ]; then
	set -- "$@" --config "$CONF_FILE"
fi

klog "launching xnuhost (cpus=${ncpu}, display=drm, mode=takeover, log=${XNUHOST_LOG})"
log_line "argv: $XNUHOST_BIN $*"

if "$XNUHOST_BIN" "$@" </dev/null >"$XNUHOST_LOG" 2>&1; then
	rc=0
else
	rc=$?
fi

klog "xnuhost exited (rc=${rc}); adbd remains active for diagnostics"
exit "$rc"
