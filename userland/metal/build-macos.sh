#!/bin/bash
# Build the Metal plug-in for macOS 27.2.1 (26B131) arm64e on Linux: NativeAdrenoMetal.bundle for WindowServer.
#
#   userland/metal/build-macos.sh            everything
#   userland/metal/build-macos.sh stage|turnip|plugin|finish   one step
#   userland/metal/build-macos.sh turniplib   Turnip alone after "turnip": stripped and signed into $OUT/turnip/
#
# The same pipeline as build.sh (Droid-VM-UniXNU's build-turnip-darwin.py, build-adreno-metal-bridge.py and
# build-adreno-metal-plugin.py from a staged copy, with shim/ in front of PATH), with three differences:
#   - the target is arm64e-apple-macos27.0, the SDK the MacOSX27.2.sdk of Apple's Command Line Tools 27.2 (no Xcode:
#     notes/handover-2026-11-30/macos-native.md 8.13), the stubs out/macos27-tbd (make-tbds.py on 26B131's cache);
#   - the plug-in class is macOS-DroidVM's overlay/metal/NativeAdrenoMetalPlugin.mm (IOGPU's +[IOGPUMetalDevice
#     registerAcceleratorService:] loads /Library/GPUBundles/<MetalPluginName>.bundle and takes NativeAdrenoMetalDevice),
#     not NativeMetal's iOS plug-in with its QuartzCore hooks; the frontend, the bridge and Turnip are the iOS 27 ones;
#   - no hooks file and no oneios-target (no shared cache addresses are patched on macOS).
# Output: out/userland-macos/NativeAdrenoMetal.bundle. Nothing here runs a GPU.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
HERE=$ROOT/userland/metal
export IOS_SDK=${MACOS_SDK:-/root/asoft-macos/clt/x/Library/Developer/CommandLineTools/SDKs/MacOSX27.2.sdk}
export IOS_TBD=${MACOS_TBD:-$ROOT/out/macos27-tbd}
export IOS_MIN=27.0 IOS_TARGET=arm64e-apple-macos27.0
# ios-clang++ runs "$IOS_CLANG++": a clang whose name takes ++ (out/macos-tools/bin/clang -> clang-23)
export IOS_CLANG=${IOS_CLANG:-$ROOT/out/macos-tools/bin/clang}
TOOLS=$ROOT/out/macos-tools/bin
mkdir -p "$TOOLS"
for t in llvm-ar llvm-objcopy llvm-as llvm-nm; do ln -sf "/usr/bin/$t-23" "$TOOLS/$t"; done
ln -sf /usr/bin/clang-23 "$TOOLS/clang"; ln -sf /usr/bin/clang++-23 "$TOOLS/clang++"
# meson 1.4+ (Mesa needs it; Ubuntu 24.04 has 1.3.2), mako and yaml: /root/asoft-macos/venv
export PATH="$HERE/shim:$TOOLS:${MACOS_VENV:-/root/asoft-macos/venv}/bin:$PATH"
. "$ROOT/scripts/ios/env.sh"
SDK_VERSION=$(sed -n 's/.*"Version" *: *"\([0-9.]*\)".*/\1/p' "$IOS_SDK/SDKSettings.json" | head -1)
W=${METAL_WORK:-$ROOT/out/metal-macos}
R=$W/root
EXT=$ROOT/external
BASE=$EXT/Droid-VM-UniXNU
OUT=${METAL_OUT:-$ROOT/out/userland-macos}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN)}
export CC_arm64e_apple_darwin=$IOS_DIR/ios-clang CXX_arm64e_apple_darwin=$IOS_DIR/ios-clang++
export AR_arm64e_apple_darwin=llvm-ar CARGO_TARGET_ARM64E_APPLE_DARWIN_LINKER=$IOS_DIR/ios-clang
export SDKROOT=$IOS_SDK
say() { echo "metal-macos: $*"; }

stage() {
  for d in Droid-VM-UniXNU NativeMetal NativeAdreno NativeMobileDisplay AdrenoPM4 metal2vulkan mesa-droidvm macOS-DroidVM; do
    [ -d "$EXT/$d" ] || { echo "metal-macos: no external/$d" >&2; exit 1; }
  done
  mkdir -p "$R/drivers" "$R/kits" "$R/.cache/gpu-reference" "$R/.cache/mesa-venv/bin" "$R/.cache/mesa-tools/bin" "$R/build"
  rsync -a --delete "$BASE/scripts/" "$R/scripts/"
  rsync -a --delete "$BASE/patches/" "$R/patches/"
  rsync -a --delete --exclude .git "$EXT/NativeMetal/" "$R/drivers/AdrenoMetal/"
  rsync -a --delete --exclude .git "$EXT/NativeAdreno/" "$R/drivers/Adreno740/"
  rsync -a --delete --exclude .git "$EXT/NativeMobileDisplay/" "$R/drivers/GopFramebuffer/"
  rsync -a --delete --exclude .git "$EXT/AdrenoPM4/" "$R/kits/AdrenoPM4/"
  ln -sf "$(command -v meson)" "$R/.cache/mesa-venv/bin/meson"
  if [ ! -d "$R/.cache/mesa-work/.git" ]; then
    git clone -q "$EXT/mesa-droidvm" "$R/.cache/mesa-work"
    python3 - "$R" <<'EOF'
import json, subprocess, sys
root = sys.argv[1]
for patch in json.load(open(root + '/scripts/data/adreno-compiler-inputs.json'))['patches']:
    subprocess.run(['git', '-C', root + '/.cache/mesa-work', 'apply', root + '/' + patch], check=True)
EOF
    say "Mesa $(git -C "$R/.cache/mesa-work" rev-parse --short HEAD) with the recorded patches"
  fi
  [ -d "$R/.cache/gpu-reference/metal2vulkan/.git" ] || git clone -q "$EXT/metal2vulkan" "$R/.cache/gpu-reference/metal2vulkan"
  # The macOS plug-in class in place of NativeMetal's iOS one; the base's plug-in script edits it no more (below).
  cp "$EXT/macOS-DroidVM/overlay/metal/NativeAdrenoMetalPlugin.mm" "$R/drivers/AdrenoMetal/NativeAdrenoMetalPluginMacOS.mm"
  local knows=0
  echo 'int x;' | "$IOS_DIR/ios-clang" -Werror -Wno-error=unused-but-set-global -x c -c - -o /dev/null 2>/dev/null && knows=1
  python3 - "$R" "$JOBS" "$knows" <<'EOF'
import sys
from pathlib import Path
root, jobs, knows = Path(sys.argv[1]), sys.argv[2], sys.argv[3] == '1'

def edit(path, pairs):
    text = (root / path).read_text()
    for old, new, why in pairs:
        if text.count(old) != 1:
            sys.exit(f'metal-macos: {path} no longer has exactly one {old!r}')
        text = text.replace(old, new)
        print(f'metal-macos: staged {path}: {why}')
    (root / path).write_text(text)

edit('scripts/build-turnip-darwin.py', [
    ("env.update(CC=find('clang'), CXX=find('clang++'), CFLAGS='', CXXFLAGS='', CPPFLAGS='', LDFLAGS='')",
     "env.update(CC='clang', CXX='clang++', CFLAGS='', CXXFLAGS='', CPPFLAGS='', LDFLAGS='')",
     "meson's build-machine compiler is the host's clang"),
    ("'-j6'", "'-j%s'" % jobs, 'ninja jobs'),
    ("triple = 'arm64e-apple-ios27.0' if", "triple = 'arm64e-apple-macos27.0' if", 'target macOS 27.0'),
])
edit('scripts/build-adreno-metal-bridge.py', [
    ('timeout=1800)', 'timeout=10800)', 'a longer limit for the fat-LTO Rust build'),
    ("'ios27': 'arm64e-apple-ios'", "'ios27': 'arm64e-apple-darwin'", 'Rust target arm64e-apple-darwin'),
    ("MACOSX_DEPLOYMENT_TARGET='14.0'", "MACOSX_DEPLOYMENT_TARGET='27.0'", 'macOS deployment target 27.0'),
])
edit('scripts/build-adreno-metal-plugin.py', [
    ("subprocess.run(['python3', ROOT / 'scripts/gen-turnip-replay.py'], check=True)\n", '',
     'no TurnipReplay.h (recorded on a Mac)'),
    ("'-target', 'arm64e-apple-ios27.0' if IOS27", "'-target', 'arm64e-apple-macos27.0' if IOS27", 'target macOS 27.0'),
    ("plugin = (ROOT / 'drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm').read_text()\nfor original, replacement in PLUGIN_REPLACED:",
     "plugin = (ROOT / 'drivers/AdrenoMetal/NativeAdrenoMetalPluginMacOS.mm').read_text()\nfor original, replacement in []:",
     "the plug-in is macOS-DroidVM's macOS class; the iOS plug-in's replacements do not apply"),
    ("'-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface', '-o', exe]",
     "'-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface', '-framework', 'IOKit', "
     "'-framework', 'CoreFoundation', '-F', str(__import__('os').environ['IOS_TBD'] + '/System/Library/PrivateFrameworks'), "
     "'-framework', 'IOGPU', '-lc++', '-o', exe]",
     'the macOS class links IOKit, CoreFoundation and the private IOGPU (its superclass IOGPUMetalDevice)'),
    ("    MinimumOSVersion='27.0' if IOS27 else '17.0'), fmt=plistlib.FMT_XML))",
     "    CFBundleSupportedPlatforms=['MacOSX'], LSMinimumSystemVersion='27.0'), fmt=plistlib.FMT_XML))",
     'a macOS bundle: LSMinimumSystemVersion, MacOSX platform'),
] + ([
    ("'-Wall', '-Wextra', '-Werror',", "'-Wall', '-Wextra', '-Werror', '-Wno-error=unused-but-set-global',",
     "clang 23's -Wunused-but-set-global is not an error"),
] if knows else []))
# The probe daemon after the bundle is the iPad's launchd probe: the macOS build stops once the bundle is signed and checked.
p = root / 'scripts/build-adreno-metal-plugin.py'
text = p.read_text()
anchor = "# The logging grants let it read the whole unified log for the export (NativeOsLogExport.mm)."
if text.count(anchor) != 1:
    sys.exit('metal-macos: build-adreno-metal-plugin.py has no probe daemon anchor')
text = text[:text.index(anchor)] + "print('PASS: macOS Metal plugin bundle', bundle, cdhash)\nraise SystemExit(0)\n" + text[text.index(anchor):]
p.write_text(text)
print('metal-macos: staged build-adreno-metal-plugin.py: stops after the bundle (no iPad probe daemon)')
# The accelerator by class. Turnip's virtio-gpu backend (patches/mesa/turnip-darwin-virtgpu.patch) and two of the frontend's
# own connections (the display hold and the surface sync, open type 0x4149) look for the iOS class IOAcceleratorES; the
# macOS AGXAccelerator subclasses IOAccelerator, so Turnip's board probe found nothing and it fell back to the KGSL proxy
# (open type 0x4147, refused by DroidVMGpu.cpp): WindowServer had no Metal device and aborted every 30 s (PC d8 and S25
# rootless, 2026-12-01). The backend now takes TU_DARWIN_SERVICE as the KGSL one does (the macOS plug-in sets
# AGXAccelerator), the frontend looks for AGXAccelerator.
# The recorded patch list gains userland/metal/macos-patches/turnip-darwin-virtgpu-service.patch (build-turnip-darwin.py's
# identity check reverses every recorded patch, so the edit has to be one of them); applied once to Mesa's tree.
import json, shutil, subprocess
service = 'patches/mesa/turnip-darwin-virtgpu-service.patch'
shutil.copyfile(root.parent.parent.parent / 'userland/metal/macos-patches/turnip-darwin-virtgpu-service.patch', root / service)
pins_path = root / 'scripts/data/adreno-compiler-inputs.json'
pins = json.loads(pins_path.read_text())
if service not in pins['patches']:
    pins['patches'].append(service)
    pins_path.write_text(json.dumps(pins, indent=2) + '\n')
mesa = root / '.cache/mesa-work'
if subprocess.run(['git', 'apply', '--check', '--reverse', str(root / service)], cwd=mesa, capture_output=True).returncode:
    subprocess.run(['git', 'apply', str(root / service)], cwd=mesa, check=True)
    print('metal-macos: staged Mesa: turnip-darwin-virtgpu-service.patch applied (the accelerator by TU_DARWIN_SERVICE)')
# The spiller's next-use distances as sparse sets (macos-patches/ir3-spill-sparse-next-use.patch): the dense arrays made
# the Aerial wallpaper's two big pipelines take about 3 minutes each on the S25 (notes/MACOS-SETUP-ON-PHONE.md).
# Recorded and applied like the patch above. It changes the compiler's source, so the pipeline cache's identity
# (build-turnip-darwin.py's tu-build-id) changes with it: a Data store compiles its pipelines once more.
spill = 'patches/mesa/ir3-spill-sparse-next-use.patch'
shutil.copyfile(root.parent.parent.parent / 'userland/metal/macos-patches/ir3-spill-sparse-next-use.patch', root / spill)
pins = json.loads(pins_path.read_text())
if spill not in pins['patches']:
    pins['patches'].append(spill)
    pins_path.write_text(json.dumps(pins, indent=2) + '\n')
if subprocess.run(['git', 'apply', '--check', '--reverse', str(root / spill)], cwd=mesa, capture_output=True).returncode:
    subprocess.run(['git', 'apply', str(root / spill)], cwd=mesa, check=True)
    print('metal-macos: staged Mesa: ir3-spill-sparse-next-use.patch applied (sparse next-use distances in the spiller)')
frontend = root / 'drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm'
text = frontend.read_text()
old = 'matching("IOAcceleratorES")'
if text.count(old) != 2:
    sys.exit('metal-macos: NativeBridgeMetalFrontend.mm no longer has its two IOAcceleratorES lookups')
frontend.write_text(text.replace(old, 'matching("AGXAccelerator")'))
print('metal-macos: staged NativeBridgeMetalFrontend.mm: the display hold and the surface sync open AGXAccelerator')
# The frontend's supportsFamily: caller block collides with the one the base's script inserts (as build.sh).
frontend = root / 'drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm'
text = frontend.read_text()
begin, end = 'static BOOL (*gFamilyAnswer)(id,SEL,NSInteger);\n', 'static void installAnswers(Class cls) {\n'
if text.count(begin) == 1 and text.count(end) == 1 and text.index(begin) < text.index(end):
    frontend.write_text(text[:text.index(begin)] + text[text.index(end):])
    print('metal-macos: staged NativeBridgeMetalFrontend.mm: its supportsFamily: caller block removed')
EOF
}

turnip() { (cd "$R" && python3 scripts/build-turnip-darwin.py --target ios27); }
plugin() { (cd "$R" && python3 scripts/build-adreno-metal-plugin.py --target ios27); }

# Turnip alone, for a change in Mesa only: the library stripped and signed as build-adreno-metal-plugin.py does it,
# into $OUT/turnip/. The bundle has no seal, so the plug-in's own signature does not change with the library; the
# library's CDHash (cdhash.txt) replaces the old one in the image's overlay/userland/owner-trust.json.
turniplib() {
  local built=${TURNIP_BUILT:-$R/build/mesa-tu-ios27/src/freedreno/vulkan/libvulkan_freedreno.dylib} lib=$OUT/turnip/libvulkan_freedreno.dylib
  [ -f "$built" ] || { echo "metal-macos: no built Turnip in $built" >&2; exit 1; }
  mkdir -p "$OUT/turnip"; cp "$built" "$lib"
  strip -x "$lib"
  codesign --force --sign - --pagesize 4096 --identifier org.blu-sharky.turnip "$lib"
  codesign --display --verbose=4 "$lib" 2>&1 | grep -E '^(CDHash|Page size)=' | tee "$OUT/turnip/cdhash.txt"
  grep -q '^Page size=4096$' "$OUT/turnip/cdhash.txt" || { echo "metal-macos: the signature must use 4 KiB pages" >&2; exit 1; }
  "$IOS_DIR/macho-check.py" --platform macos "$lib" | tee "$OUT/turnip/check.txt"
  say "library $lib ($(sha256sum < "$lib" | cut -c1-16))"
}

finish() {
  local built=$R/build/adreno-metal-plugin27/NativeAdrenoMetal.bundle bundle=$OUT/NativeAdrenoMetal.bundle
  [ -f "$built/NativeAdrenoMetal" ] && [ -f "$built/libvulkan_freedreno.dylib" ] || { echo "metal-macos: no built bundle in $built" >&2; exit 1; }
  mkdir -p "$OUT"; rm -rf "$bundle"; cp -r "$built" "$bundle"
  "$IOS_DIR/macho-check.py" --platform macos --local "$bundle/libvulkan_freedreno.dylib" "$bundle/NativeAdrenoMetal" "$bundle/libvulkan_freedreno.dylib" | tee "$OUT/NativeAdrenoMetal.check.txt"
  say "bundle $bundle"
}

say "SDK $SDK_VERSION ($IOS_SDK); stubs $IOS_TBD; target $IOS_TARGET; clang $($IOS_CLANG --version | head -1)"
case "${1:-all}" in
  stage) stage ;; turnip) turnip ;; plugin) plugin ;; finish) finish ;;
  turniplib) turniplib ;;
  all) stage; turnip; plugin; finish ;;
  *) sed -n '2,6p' "$0"; exit 2 ;;
esac
