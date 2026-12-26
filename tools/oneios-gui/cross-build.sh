#!/bin/sh
# Build OneiOS Studio (oneios-gui) for Linux, Windows and macOS from one Linux machine, all targets at once.
#   tools/oneios-gui/cross-build.sh [VERSION] [linux] [windows] [macos]      (no target names: all three)
# Output: out/gui-release/VERSION/ (VERSION defaults to the crate's version):
#   oneios-gui-VERSION-linux-x86_64.tar.zst        x86_64-unknown-linux-gnu, built natively
#   oneios-gui-VERSION-windows-x86_64.zip          x86_64-pc-windows-gnu, linked with MinGW-w64 (x86_64-w64-mingw32-gcc)
#   oneios-gui-VERSION-macos-universal.tar.zst     aarch64- and x86_64-apple-darwin, merged with lipo
#   SHA256SUMS
# Each target has its own CARGO_TARGET_DIR (tools/oneios-gui/target-<name>), so the builds run in parallel; logs are
# out/gui-release/VERSION/logs/<target>.log. The script exits non-zero if any target fails.
# macOS needs, as the macos_helios300 cross builds use:
#   ONEIOS_MACOS_SDK  a MacOSX.sdk with .tbd stubs (default: xtool's, ~/.config/swiftpm/swift-sdks/darwin.artifactbundle/
#                     .../MacOSX26.5.sdk; `xtool sdk` installs it). It stays on this machine: never in git or a release.
#   ONEIOS_CCTOOLS    a cctools-port folder with x86_64-apple-darwin17-ld (ld64, all architectures) and -lipo
#                     (default ~/.local/share/helios300-cross/cctools)
#   clang >= 18 on PATH; rustup targets aarch64-apple-darwin and x86_64-apple-darwin.
#   ONEIOS_MACOS_MIN  deployment target (default 11.0)
# Windows needs x86_64-w64-mingw32-gcc and the rustup target x86_64-pc-windows-gnu. Nothing here is signed or notarized:
# macOS asks the user to allow the binary (right-click, Open) the first time.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
MANIFEST=$HERE/Cargo.toml
die() { echo "cross-build: $*" >&2; exit 1; }

VERSION=$(sed -n 's/^version = "\(.*\)"/\1/p' "$MANIFEST" | head -1)
TARGETS=
for a in "$@"; do
	case "$a" in
	linux|windows|macos) TARGETS="$TARGETS $a" ;;
	[0-9]*) VERSION=$a ;;
	*) die "unknown argument $a (VERSION, linux, windows, macos)" ;;
	esac
done
[ -n "$TARGETS" ] || TARGETS="linux windows macos"
OUT=$ROOT/out/gui-release/$VERSION
mkdir -p "$OUT/logs"

SDK=${ONEIOS_MACOS_SDK:-$HOME/.config/swiftpm/swift-sdks/darwin.artifactbundle/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX26.5.sdk}
CCTOOLS=${ONEIOS_CCTOOLS:-$HOME/.local/share/helios300-cross/cctools}
MIN=${ONEIOS_MACOS_MIN:-11.0}
LD64=$CCTOOLS/bin/x86_64-apple-darwin17-ld
LIPO=$CCTOOLS/bin/x86_64-apple-darwin17-lipo

# Check every target's tools before starting any build.
for t in $TARGETS; do
	case "$t" in
	windows)
		command -v x86_64-w64-mingw32-gcc >/dev/null || die "windows: x86_64-w64-mingw32-gcc not on PATH (MinGW-w64)"
		rustup target list --installed | grep -qx x86_64-pc-windows-gnu ||
			die "windows: rustup target add x86_64-pc-windows-gnu" ;;
	macos)
		[ -f "$SDK/usr/lib/libSystem.B.tbd" ] || die "macos: no macOS SDK at $SDK (set ONEIOS_MACOS_SDK; xtool sdk)"
		[ -x "$LD64" ] && [ -x "$LIPO" ] || die "macos: no ld64/lipo in $CCTOOLS/bin (set ONEIOS_CCTOOLS)"
		command -v clang >/dev/null || die "macos: clang not on PATH"
		for r in aarch64-apple-darwin x86_64-apple-darwin; do
			rustup target list --installed | grep -qx "$r" || die "macos: rustup target add $r"
		done ;;
	esac
done

# clang driver wrappers for the two Apple targets: the SDK, Apple's ld64, its version for the driver's flags.
WRAP=$OUT/wrap
mkdir -p "$WRAP"
if echo "$TARGETS" | grep -q macos; then
	LDV=$("$LD64" -v 2>&1 | sed -n 's/.*PROJECT:ld64-\([0-9.]*\).*/\1/p' | head -1)
	for arch in aarch64 x86_64; do
		carch=$arch
		[ "$arch" = aarch64 ] && carch=arm64
		cat >"$WRAP/$arch-apple-darwin-cc" <<EOF
#!/bin/sh
LD_LIBRARY_PATH="$CCTOOLS/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}" exec clang -target $carch-apple-macos$MIN -isysroot "$SDK" --ld-path="$LD64" -mlinker-version=${LDV:-711} -Qunused-arguments "\$@"
EOF
		chmod +x "$WRAP/$arch-apple-darwin-cc"
	done
fi

build() { # NAME RUST_TARGET [env...]
	name=$1 target=$2
	shift 2
	env "$@" CARGO_TARGET_DIR="$HERE/target-$name" \
		cargo build --release --locked --manifest-path "$MANIFEST" --target "$target"
}

run_linux() { build linux x86_64-unknown-linux-gnu; }
run_windows() {
	build windows x86_64-pc-windows-gnu \
		CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=x86_64-w64-mingw32-gcc CC_x86_64_pc_windows_gnu=x86_64-w64-mingw32-gcc
}
run_macos() {
	for arch in aarch64 x86_64; do
		t=$arch-apple-darwin
		T=$(echo "$t" | tr 'a-z-' 'A-Z_')
		build "macos-$arch" "$t" "CARGO_TARGET_${T}_LINKER=$WRAP/$t-cc" "CC_$(echo "$t" | tr - _)=$WRAP/$t-cc" \
			SDKROOT="$SDK" MACOSX_DEPLOYMENT_TARGET="$MIN" &
		pids="${pids:-} $!"
	done
	ok=0
	for p in $pids; do wait "$p" || ok=1; done
	[ "$ok" = 0 ] || return 1
	LD_LIBRARY_PATH="$CCTOOLS/lib" "$LIPO" -create -output "$OUT/stage-macos/oneios-gui" \
		"$HERE/target-macos-aarch64/aarch64-apple-darwin/release/oneios-gui" \
		"$HERE/target-macos-x86_64/x86_64-apple-darwin/release/oneios-gui"
}

PIDS=
for t in $TARGETS; do
	rm -rf "$OUT/stage-$t"
	mkdir -p "$OUT/stage-$t"
	echo "cross-build: $t started (log $OUT/logs/$t.log)"
	("run_$t" >"$OUT/logs/$t.log" 2>&1 && echo "EXIT=0" >>"$OUT/logs/$t.log" ||
		{ echo "EXIT=1" >>"$OUT/logs/$t.log"; exit 1; }) &
	PIDS="$PIDS $!:$t"
done
FAIL=
for pt in $PIDS; do
	wait "${pt%%:*}" || FAIL="$FAIL ${pt#*:}"
done
[ -z "$FAIL" ] || die "failed:$FAIL (logs in $OUT/logs/)"

cd "$OUT"
for t in $TARGETS; do
	case "$t" in
	linux)
		cp "$HERE/target-linux/x86_64-unknown-linux-gnu/release/oneios-gui" stage-linux/
		tar -C stage-linux -c oneios-gui | zstd -q -19 -f -o "oneios-gui-$VERSION-linux-x86_64.tar.zst" ;;
	windows)
		cp "$HERE/target-windows/x86_64-pc-windows-gnu/release/oneios-gui.exe" stage-windows/
		rm -f "oneios-gui-$VERSION-windows-x86_64.zip"
		(cd stage-windows && zip -q -9 "../oneios-gui-$VERSION-windows-x86_64.zip" oneios-gui.exe) ;;
	macos)
		tar -C stage-macos -c oneios-gui | zstd -q -19 -f -o "oneios-gui-$VERSION-macos-universal.tar.zst" ;;
	esac
done
sha256sum oneios-gui-"$VERSION"-* >SHA256SUMS
cat SHA256SUMS
echo "cross-build: done in $OUT"
