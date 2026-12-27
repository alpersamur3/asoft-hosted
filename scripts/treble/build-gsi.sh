#!/bin/sh
# OneiOS Standalone Project Treble GSI builder and slot manager.
# Transforms an A/B device's inactive slot (_b) into a stripped, zero-Android-framework OneiOS GSI
# that boots directly into xnuhost over unmodified /vendor Treble HALs while leaving slot _a
# (LineageOS / Android) 100% untouched as a safe fallback.
#
#   scripts/treble/build-gsi.sh [--serial SER] [--reboot] install-slot-b
#   scripts/treble/build-gsi.sh [--serial SER] [--raw] export-img OUT.img
#   scripts/treble/build-gsi.sh transform-dir ROOTFS_DIR
#   scripts/treble/build-gsi.sh [--serial SER] [--reboot] switch-android
#   scripts/treble/build-gsi.sh [--serial SER] [--reboot] switch-ios
#   scripts/treble/build-gsi.sh [--serial SER] mark-good
#
# Safety contract (AGENTS.md / oneos/interface.md):
# - Never modifies slot _a (install-slot-b aborts unless ro.boot.slot_suffix == _a).
# - Verifies vbmeta_a AVB disabled flags (0x03 at byte 123) before mirroring partitions.
# - Never touches /sys/power, never grabs side keys, never auto-reboots unless --reboot is passed.
# - Never auto-marks slot _b successful during install so A/B rollback returns to slot _a on failure.
set -eu

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
RC_SRC=$SCRIPT_DIR/oneios-treble.rc
INIT_SRC=$SCRIPT_DIR/oneios-treble-init.sh

SERIAL=${ANDROID_SERIAL:-}
DO_REBOOT=0
RAW_ONLY=0

die() { echo "build-gsi: $*" >&2; exit 1; }

usage() {
	sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
}

adb_cmd() {
	if [ -n "$SERIAL" ]; then
		adb -s "$SERIAL" "$@"
	else
		adb "$@"
	fi
}

# Run a root shell snippet on the phone: uses direct root when `adb root` is active, else `su -c`.
# Redirect stdin from /dev/null on the `id -u` probe so `adb shell` does not consume the caller's heredoc.
root_sh() {
	if [ "$(adb_cmd shell id -u </dev/null | tr -d '\r')" = "0" ]; then
		adb_cmd shell sh -s
	else
		adb_cmd shell "su -c 'sh -s'"
	fi
}

# Idempotently set KEY=VALUE in a build.prop file, overwriting in place so inode permissions and
# SELinux xattrs on ext4 are preserved.
set_build_prop() {
	prop_file=$1
	prop_key=$2
	prop_val=$3
	prop_tmp="${prop_file}.oneios.tmp"

	if [ ! -f "$prop_file" ]; then
		: >"$prop_file"
		chmod 0644 "$prop_file"
		if command -v chcon >/dev/null 2>&1; then
			chcon u:object_r:system_file:s0 "$prop_file" 2>/dev/null || true
		fi
	fi

	found=0
	: >"$prop_tmp"
	while IFS= read -r line || [ -n "$line" ]; do
		case "$line" in
		"${prop_key}="*)
			if [ "$found" = "0" ]; then
				printf '%s=%s\n' "$prop_key" "$prop_val" >>"$prop_tmp"
				found=1
			fi
			;;
		*)
			printf '%s\n' "$line" >>"$prop_tmp"
			;;
		esac
	done <"$prop_file"
	if [ "$found" = "0" ]; then
		printf '%s=%s\n' "$prop_key" "$prop_val" >>"$prop_tmp"
	fi
	cat "$prop_tmp" >"$prop_file"
	rm -f "$prop_tmp"
}

# Shared rootfs transform: runs identically on a Linux host directory (`transform-dir`) and on a
# mounted system_b partition on the phone (`install-slot-b`).
transform_rootfs() {
	rootfs=$1
	[ -d "$rootfs" ] || die "transform-dir: directory not found: $rootfs"
	[ -f "$RC_SRC" ] || die "missing $RC_SRC"
	[ -f "$INIT_SRC" ] || die "missing $INIT_SRC"

	# Detect System-As-Root ($rootfs/system) vs direct /system tree.
	if [ -d "$rootfs/system/etc" ] || [ -f "$rootfs/system/build.prop" ] || [ -d "$rootfs/system/bin" ]; then
		sys=$rootfs/system
	elif [ -d "$rootfs/etc" ] && { [ -f "$rootfs/build.prop" ] || [ -d "$rootfs/bin" ]; }; then
		sys=$rootfs
	else
		die "transform-dir: $rootfs does not look like an Android system rootfs (expected system/etc or etc)"
	fi

	echo "build-gsi: transforming rootfs (sys=${sys})"

	removed_dirs=0
	removed_rcs=0
	removed_apex=0
	kept_apex=0

	# 1. Strip top-level LineageOS / Android UI / Java framework directories.
	for d in framework app priv-app media fonts; do
		if [ -e "$sys/$d" ] || [ -L "$sys/$d" ]; then
			rm -rf "$sys/$d"
			removed_dirs=$((removed_dirs + 1))
		fi
	done

	# 2. Strip /system/product UI & framework subdirs while keeping /system/product and
	#    /system/product/etc/security/adb_keys (so top-level /adb_keys symlink stays valid).
	if [ -d "$sys/product" ]; then
		for d in app priv-app framework overlay media fonts; do
			if [ -e "$sys/product/$d" ] || [ -L "$sys/product/$d" ]; then
				rm -rf "$sys/product/$d"
				removed_dirs=$((removed_dirs + 1))
			fi
		done
	fi

	# 3. Strip /system/system_ext UI & framework subdirs while keeping /system/system_ext,
	#    /system/system_ext/lib*, and /system/system_ext/etc/selinux.
	if [ -d "$sys/system_ext" ]; then
		for d in app priv-app framework overlay media; do
			if [ -e "$sys/system_ext/$d" ] || [ -L "$sys/system_ext/$d" ]; then
				rm -rf "$sys/system_ext/$d"
				removed_dirs=$((removed_dirs + 1))
			fi
		done
	fi

	# 4. Strip LineageOS / Android UI init .rc files while preserving core Treble services
	#    (apexd.rc, vold.rc, servicemanager.rc, audioserver.rc, lmkd.rc, credstore.rc,
	#    hw/init.rc, hw/init.usb.rc, hw/init.usb.configfs.rc, hw/init.environ.rc).
	for rc in \
		surfaceflinger.rc \
		bootanim.rc \
		gpuservice.rc \
		cameraserver.rc \
		mediaserver.rc \
		mediaextractor.rc \
		mediametrics.rc \
		installd.rc \
		artd.rc \
		odsign.rc \
		heapprofd.rc \
		traced.rc \
		traced_probes.rc \
		storaged.rc \
		wificond.rc \
		netd.rc \
		netbpfload.rc; do
		if [ -e "$sys/etc/init/$rc" ] || [ -L "$sys/etc/init/$rc" ]; then
			rm -f "$sys/etc/init/$rc"
			removed_rcs=$((removed_rcs + 1))
		fi
	done

	for f in "$sys/etc/init/hw"/init.zygote*.rc "$sys/etc/init/hw"/init.boringssl.zygote*.rc; do
		[ -e "$f" ] || [ -L "$f" ] || continue
		rm -f "$f"
		removed_rcs=$((removed_rcs + 1))
	done

	# 5. Strip bloated non-essential APEXes while ALWAYS preserving bootstrap & core Treble APEXes.
	if [ -d "$sys/apex" ]; then
		for entry in "$sys/apex"/*; do
			[ -e "$entry" ] || [ -L "$entry" ] || continue
			name=$(basename "$entry")
			case "$name" in
			com.android.runtime|com.android.runtime.*|\
			com.android.i18n|com.android.i18n.*|\
			com.android.tzdata|com.android.tzdata.*|\
			com.android.virt|com.android.virt.*|\
			com.android.adbd|com.android.adbd.*|\
			com.android.conscrypt|com.android.conscrypt.*|\
			com.android.resolv|com.android.resolv.*|\
			com.android.os.statsd|com.android.os.statsd.*|\
			com.android.media.swcodec|com.android.media.swcodec.*|\
			com.android.vndk|com.android.vndk.*|\
			com.android.apex.cts.shim|com.android.apex.cts.shim.*)
				kept_apex=$((kept_apex + 1))
				;;
			com.android.art|com.android.art.*|\
			com.android.adservices|com.android.adservices.*|\
			com.android.appsearch|com.android.appsearch.*|\
			com.android.bt|com.android.bt.*|\
			com.android.cellbroadcast|com.android.cellbroadcast.*|\
			com.android.extservices|com.android.extservices.*|\
			com.android.healthfitness|com.android.healthfitness.*|\
			com.android.mediaprovider|com.android.mediaprovider.*|\
			com.android.nfcservices|com.android.nfcservices.*|\
			com.android.ondevicepersonalization|com.android.ondevicepersonalization.*|\
			com.android.permission|com.android.permission.*|\
			com.android.scheduling|com.android.scheduling.*|\
			com.android.telephonycore|com.android.telephonycore.*|\
			com.android.tethering|com.android.tethering.*|\
			com.android.uwb|com.android.uwb.*|\
			com.android.webapp|com.android.webapp.*|\
			com.android.wifi|com.android.wifi.*|\
			com.android.devicelock|com.android.devicelock.*|\
			com.android.uprobestats|com.android.uprobestats.*|\
			com.android.profiling|com.android.profiling.*)
				rm -rf "$entry"
				removed_apex=$((removed_apex + 1))
				;;
			*)
				kept_apex=$((kept_apex + 1))
				;;
			esac
		done
	fi

	# 6. Patch /system/etc/init/hw/init.rc idempotently (pure POSIX BRE sed; overwrite in place to
	#    preserve inode permissions and SELinux xattrs). Keeps early_hal, hal, core, and
	#    `trigger zygote-start` intact (vendor init.qcom.usb.rc mounts configfs + USB gadget in
	#    `on zygote-start`), while removing ART/odsign/BPF barriers that would hang or reboot when
	#    odsign.rc, com.android.art, com.android.tethering, and netd.rc are stripped.
	init_rc=$sys/etc/init/hw/init.rc
	if [ -f "$init_rc" ]; then
		init_tmp="${init_rc}.oneios.tmp"
		sed \
			-e 's|^\([[:space:]]*\)\(import[[:space:]][[:space:]]*/system/etc/init/hw/init\.\${ro\.zygote}\.rc.*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(import[[:space:]][[:space:]]*/system/etc/init/hw/init\.boringssl\.\${ro\.zygote}\.rc.*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(trigger[[:space:]][[:space:]]*load-bpf-programs\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(trigger[[:space:]][[:space:]]*load-bpf-programs[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(exec_start[[:space:]][[:space:]]*derive_classpath\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(exec_start[[:space:]][[:space:]]*derive_classpath[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(load_exports[[:space:]][[:space:]]*/data/system/environ/classpath.*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(exec_start[[:space:]][[:space:]]*art_boot\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(exec_start[[:space:]][[:space:]]*art_boot[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(start[[:space:]][[:space:]]*odsign\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(start[[:space:]][[:space:]]*odsign[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(wait_for_prop[[:space:]][[:space:]]*odsign\.key\.done[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(wait_for_prop[[:space:]][[:space:]]*odsign\.verification\.done[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(start[[:space:]][[:space:]]*statsd\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(start[[:space:]][[:space:]]*zygote\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(start[[:space:]][[:space:]]*zygote[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(start[[:space:]][[:space:]]*zygote_secondary\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(start[[:space:]][[:space:]]*zygote_secondary[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(class_start[[:space:]][[:space:]]*main\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(class_start[[:space:]][[:space:]]*main[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(class_start[[:space:]][[:space:]]*late_start\)$|\1# [oneios-treble] \2|' \
			-e 's|^\([[:space:]]*\)\(class_start[[:space:]][[:space:]]*late_start[[:space:]].*\)$|\1# [oneios-treble] \2|' \
			"$init_rc" >"$init_tmp"
		cat "$init_tmp" >"$init_rc"
		rm -f "$init_tmp"
	fi

	# 7. Install OneiOS Treble init rc + entrypoint with proper modes and SELinux labels.
	mkdir -p "$sys/etc/init" "$sys/bin"
	cp "$RC_SRC" "$sys/etc/init/oneios-treble.rc"
	cp "$INIT_SRC" "$sys/bin/oneios-treble-init"
	chmod 0644 "$sys/etc/init/oneios-treble.rc"
	chmod 0755 "$sys/bin/oneios-treble-init"
	if [ "$(id -u)" = "0" ]; then
		chown 0:0 "$sys/etc/init/oneios-treble.rc" "$sys/bin/oneios-treble-init" 2>/dev/null || true
	fi
	if command -v chcon >/dev/null 2>&1; then
		chcon u:object_r:system_file:s0 "$sys/etc/init/oneios-treble.rc" "$sys/bin/oneios-treble-init" 2>/dev/null || true
	fi

	# 8. Update /system/build.prop idempotently.
	set_build_prop "$sys/build.prop" "ro.oneios.treble.standalone" "1"
	set_build_prop "$sys/build.prop" "ro.debuggable" "1"
	set_build_prop "$sys/build.prop" "service.adb.root" "1"
	set_build_prop "$sys/build.prop" "persist.sys.usb.config" "adb"

	echo "build-gsi: transform complete (removed_dirs=${removed_dirs}, removed_rcs=${removed_rcs}, removed_apex=${removed_apex}, kept_apex=${kept_apex})"
}

# Parse global options before the subcommand.
while [ $# -gt 0 ]; do
	case "$1" in
	--serial|-s) SERIAL=${2:?--serial needs a value}; shift 2 ;;
	--reboot) DO_REBOOT=1; shift ;;
	--raw) RAW_ONLY=1; shift ;;
	-h|--help) usage; exit 0 ;;
	*) break ;;
	esac
done

CMD=${1:-}
[ -n "$CMD" ] || { usage >&2; exit 2; }
shift

# Allow trailing flags after the subcommand too (except positional args for transform-dir/export-img).
POS1=""
while [ $# -gt 0 ]; do
	case "$1" in
	--serial|-s) SERIAL=${2:?--serial needs a value}; shift 2 ;;
	--reboot) DO_REBOOT=1; shift ;;
	--raw) RAW_ONLY=1; shift ;;
	-h|--help) usage; exit 0 ;;
	-*) die "unknown option: $1" ;;
	*)
		if [ -z "$POS1" ]; then
			POS1=$1
			shift
		else
			die "unexpected extra argument: $1"
		fi
		;;
	esac
done

case "$CMD" in
transform-dir)
	[ -n "$POS1" ] || die "usage: $0 transform-dir ROOTFS_DIR"
	transform_rootfs "$POS1"
	;;

install-slot-b)
	[ -f "$RC_SRC" ] || die "missing $RC_SRC"
	[ -f "$INIT_SRC" ] || die "missing $INIT_SRC"

	WORK=/data/local/tmp/oneios-gsi-work
	MNT=/data/local/tmp/oneios-gsi-mnt

	echo "build-gsi: pushing Treble GSI transform assets to device (${WORK})"
	adb_cmd shell "rm -rf '$WORK' && mkdir -p '$WORK'" </dev/null
	adb_cmd push "$0" "$WORK/build-gsi.sh" >/dev/null
	adb_cmd push "$RC_SRC" "$WORK/oneios-treble.rc" >/dev/null
	adb_cmd push "$INIT_SRC" "$WORK/oneios-treble-init.sh" >/dev/null

	root_sh <<EOF
set -eu
WORK="$WORK"
MNT="$MNT"

cleanup() {
	if grep -q " \${MNT} " /proc/mounts 2>/dev/null; then
		sync 2>/dev/null || true
		umount "\$MNT" 2>/dev/null || true
	fi
	rmdir "\$MNT" 2>/dev/null || true
	rm -rf "\$WORK" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

# 1. Safety guard: refuse unless actively running on slot _a so LineageOS on _a is never touched.
slot=\$(getprop ro.boot.slot_suffix 2>/dev/null | tr -d '\r')
if [ "\$slot" != "_a" ]; then
	echo "build-gsi: REFUSING install-slot-b: active slot is '\${slot}' (must be '_a' so slot _a stays untouched)" >&2
	exit 1
fi
echo "build-gsi: verified active slot is _a"

find_part() {
	name=\$1
	for dir in /dev/block/by-name /dev/block/bootdevice/by-name; do
		if [ -e "\$dir/\$name" ]; then
			echo "\$dir/\$name"
			return 0
		fi
	done
	return 1
}

read_hex_byte() {
	file=\$1
	off=\$2
	if command -v od >/dev/null 2>&1; then
		dd if="\$file" bs=1 skip="\$off" count=1 2>/dev/null | od -An -tx1 | tr -d ' \t\n\r'
	elif command -v xxd >/dev/null 2>&1; then
		dd if="\$file" bs=1 skip="\$off" count=1 2>/dev/null | xxd -p | tr -d ' \t\n\r'
	elif command -v hexdump >/dev/null 2>&1; then
		dd if="\$file" bs=1 skip="\$off" count=1 2>/dev/null | hexdump -ve '1/1 "%02x"' | tr -d ' \t\n\r'
	else
		echo "build-gsi: need od, xxd, or hexdump on device to inspect vbmeta_a" >&2
		return 1
	fi
}

boot_a=\$(find_part boot_a) || { echo "build-gsi: missing boot_a" >&2; exit 1; }
boot_b=\$(find_part boot_b) || { echo "build-gsi: missing boot_b" >&2; exit 1; }
vendor_a=\$(find_part vendor_a) || { echo "build-gsi: missing vendor_a" >&2; exit 1; }
vendor_b=\$(find_part vendor_b) || { echo "build-gsi: missing vendor_b" >&2; exit 1; }
dtbo_a=\$(find_part dtbo_a) || { echo "build-gsi: missing dtbo_a" >&2; exit 1; }
dtbo_b=\$(find_part dtbo_b) || { echo "build-gsi: missing dtbo_b" >&2; exit 1; }
vbmeta_a=\$(find_part vbmeta_a) || { echo "build-gsi: missing vbmeta_a" >&2; exit 1; }
vbmeta_b=\$(find_part vbmeta_b) || { echo "build-gsi: missing vbmeta_b" >&2; exit 1; }
system_a=\$(find_part system_a) || { echo "build-gsi: missing system_a" >&2; exit 1; }
system_b=\$(find_part system_b) || { echo "build-gsi: missing system_b" >&2; exit 1; }

# 2. Verify vbmeta_a has AVB magic "AVB0" and AVB disabled flags (0x03 at byte 123).
avb_magic=\$(dd if="\$vbmeta_a" bs=1 count=4 2>/dev/null || true)
if [ "\$avb_magic" != "AVB0" ]; then
	echo "build-gsi: vbmeta_a does not start with AVB0 magic (got '\$avb_magic')" >&2
	exit 1
fi
avb_flags=\$(read_hex_byte "\$vbmeta_a" 123)
if [ "\$avb_flags" != "03" ]; then
	echo "build-gsi: REFUSING mirror: vbmeta_a byte 123 is 0x\${avb_flags:-??}, expected 0x03 (AVB verity+verification disabled)" >&2
	exit 1
fi
echo "build-gsi: verified vbmeta_a AVB flags = 0x03 (disabled)"

# 3. Mirror boot_a, vendor_a, dtbo_a, vbmeta_a -> *_b.
for pair in \
	"\$boot_a:\$boot_b:boot" \
	"\$vendor_a:\$vendor_b:vendor" \
	"\$dtbo_a:\$dtbo_b:dtbo" \
	"\$vbmeta_a:\$vbmeta_b:vbmeta"; do
	src=\${pair%%:*}
	rest=\${pair#*:}
	dst=\${rest%%:*}
	label=\${rest#*:}
	echo "build-gsi: mirroring \${label}_a -> \${label}_b..."
	dd if="\$src" of="\$dst" bs=4194304 2>&1
done
sync

# 4. Ensure system_b is not mounted, then clone system_a -> system_b.
if grep -q " \${MNT} " /proc/mounts 2>/dev/null; then
	umount "\$MNT"
fi
real_sys_b=\$(readlink -f "\$system_b" 2>/dev/null || echo "\$system_b")
if grep -q "^\${real_sys_b} " /proc/mounts 2>/dev/null; then
	echo "build-gsi: REFUSING clone: system_b (\${real_sys_b}) is currently mounted" >&2
	exit 1
fi

echo "build-gsi: cloning system_a -> system_b (this may take a minute)..."
dd if="\$system_a" of="\$system_b" bs=4194304 2>&1
sync

run_e2fsck() {
	if ! command -v e2fsck >/dev/null 2>&1; then
		return 0
	fi
	rc=0
	e2fsck "\$@" || rc=\$?
	# e2fsck returns 0 (clean), 1 (errors corrected), 2 (corrected, reboot suggested); >=4 is fatal.
	if [ "\$rc" -ge 4 ]; then
		echo "build-gsi: e2fsck failed (rc=\$rc)" >&2
		exit "\$rc"
	fi
}

# Unshare deduplicated ext4 shared_blocks if present so rw mount succeeds.
if command -v tune2fs >/dev/null 2>&1 && command -v e2fsck >/dev/null 2>&1; then
	if tune2fs -l "\$system_b" 2>/dev/null | grep -q "shared_blocks"; then
		echo "build-gsi: system_b has ext4 shared_blocks; unsharing blocks for rw mount..."
		run_e2fsck -y -E unshare_blocks "\$system_b"
	fi
fi
run_e2fsck -fy "\$system_b"

# 5. Mount system_b rw, run the shared transform_rootfs, and report freed space.
mkdir -p "\$MNT"
mount -t ext4 -o rw "\$system_b" "\$MNT"

echo "=== system_b disk usage BEFORE strip ==="
df -h "\$MNT"

sh "\$WORK/build-gsi.sh" transform-dir "\$MNT"

echo "=== system_b disk usage AFTER strip ==="
df -h "\$MNT"

sync
umount "\$MNT"
rmdir "\$MNT"
run_e2fsck -fy "\$system_b"

# 6. Activate slot _b without marking it successful (A/B rollback safety net stays armed).
command -v bootctl >/dev/null 2>&1 || { echo "build-gsi: bootctl not found on device" >&2; exit 1; }
bootctl set-active-boot-slot 1
echo "build-gsi: slot _b is now active (unmarked, A/B rollback to slot _a remains armed)"
EOF

	if [ "$DO_REBOOT" = "1" ]; then
		echo "build-gsi: --reboot passed; rebooting device into slot _b..."
		adb_cmd reboot
	else
		echo "build-gsi: install-slot-b complete (not rebooted; pass --reboot or run 'adb reboot' to boot OneiOS on slot _b)"
		echo "build-gsi: after verifying boot on slot _b, run '$0 mark-good' (or '$0 switch-android' to return to slot _a)"
	fi
	;;

export-img)
	[ -n "$POS1" ] || die "usage: $0 [--serial SER] [--raw] export-img OUT.img"
	out_img=$POS1
	out_dir=$(dirname "$out_img")
	mkdir -p "$out_dir"

	sys_b_info=$(root_sh <<'EOF'
set -eu
for dir in /dev/block/by-name /dev/block/bootdevice/by-name; do
	if [ -e "$dir/system_b" ]; then
		p="$dir/system_b"
		sz=$(blockdev --getsize64 "$p")
		printf '%s %s\n' "$p" "$sz"
		exit 0
	fi
done
echo "build-gsi: system_b partition not found" >&2
exit 1
EOF
	)
	sys_b_dev=$(printf '%s\n' "$sys_b_info" | awk '{print $1}' | tr -d '\r')
	sys_b_size=$(printf '%s\n' "$sys_b_info" | awk '{print $2}' | tr -d '\r')
	[ -n "$sys_b_dev" ] && [ -n "$sys_b_size" ] || die "failed to resolve system_b device and size"

	raw_tmp="${out_img}.raw.tmp"
	rm -f "$raw_tmp"
	echo "build-gsi: pulling ${sys_b_dev} (${sys_b_size} bytes) from device..."
	if [ "$(adb_cmd shell id -u </dev/null | tr -d '\r')" = "0" ]; then
		adb_cmd exec-out "cat '$sys_b_dev'" >"$raw_tmp"
	else
		adb_cmd exec-out "su -c 'cat $sys_b_dev'" >"$raw_tmp"
	fi

	pulled_size=$(wc -c <"$raw_tmp" | tr -d ' ')
	if [ "$pulled_size" != "$sys_b_size" ]; then
		rm -f "$raw_tmp"
		die "short/corrupt pull of system_b (got ${pulled_size} bytes, expected ${sys_b_size})"
	fi

	if [ "$RAW_ONLY" = "0" ] && command -v img2simg >/dev/null 2>&1; then
		echo "build-gsi: converting raw image to Android sparse GSI (${out_img})..."
		img2simg "$raw_tmp" "$out_img"
		rm -f "$raw_tmp"
		final_size=$(wc -c <"$out_img" | tr -d ' ')
		echo "build-gsi: exported sparse GSI ${out_img} (${final_size} bytes; flash with: fastboot flash system_b ${out_img})"
	else
		mv -f "$raw_tmp" "$out_img"
		echo "build-gsi: exported raw GSI ${out_img} (${pulled_size} bytes; flash with: fastboot flash system_b ${out_img})"
	fi
	;;

switch-android)
	root_sh <<'EOF'
set -eu
command -v bootctl >/dev/null 2>&1 || { echo "build-gsi: bootctl not found on device" >&2; exit 1; }
bootctl set-active-boot-slot 0
cur=$(getprop ro.boot.slot_suffix 2>/dev/null | tr -d '\r')
echo "build-gsi: active boot slot set to 0 (_a / Android); current running slot is ${cur}"
EOF
	if [ "$DO_REBOOT" = "1" ]; then
		echo "build-gsi: --reboot passed; rebooting device into slot _a (Android)..."
		adb_cmd reboot
	else
		echo "build-gsi: not rebooted; run 'adb reboot' (or pass --reboot) to boot Android on slot _a"
	fi
	;;

switch-ios)
	root_sh <<'EOF'
set -eu
command -v bootctl >/dev/null 2>&1 || { echo "build-gsi: bootctl not found on device" >&2; exit 1; }
bootctl set-active-boot-slot 1
cur=$(getprop ro.boot.slot_suffix 2>/dev/null | tr -d '\r')
echo "build-gsi: active boot slot set to 1 (_b / OneiOS); current running slot is ${cur}"
EOF
	if [ "$DO_REBOOT" = "1" ]; then
		echo "build-gsi: --reboot passed; rebooting device into slot _b (OneiOS)..."
		adb_cmd reboot
	else
		echo "build-gsi: not rebooted; run 'adb reboot' (or pass --reboot) to boot OneiOS on slot _b"
	fi
	;;

mark-good)
	root_sh <<'EOF'
set -eu
command -v bootctl >/dev/null 2>&1 || { echo "build-gsi: bootctl not found on device" >&2; exit 1; }
cur=$(getprop ro.boot.slot_suffix 2>/dev/null | tr -d '\r')
standalone=$(getprop ro.oneios.treble.standalone 2>/dev/null | tr -d '\r')
bootctl mark-boot-successful
echo "build-gsi: marked current slot (${cur}, ro.oneios.treble.standalone=${standalone:-unset}) boot-successful"
EOF
	;;

*)
	die "unknown command: $CMD (expected install-slot-b, export-img, transform-dir, switch-android, switch-ios, or mark-good)"
	;;
esac
