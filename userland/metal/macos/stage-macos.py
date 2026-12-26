#!/usr/bin/env python3
"""What a macOS build changes in the staged copy of the kernel base's build scripts and of NativeMetal
(userland/metal/macos/build.sh, after `oneios-tool ios metal-stage-edit --rt`). Each edit says what it is and fails when
the text it edits is not there exactly once.

  stage-macos.py STAGED_ROOT MESA_PATCHES_DIR MACOS_PLUGIN_CLASS

The iOS recipe is not edited: these are edits of the staged copy under METAL_WORK only. The target triple the two scripts
hard-code (arm64e-apple-ios27.0) is read from IOS_TARGET instead (scripts/ios/env.sh: arm64e-apple-macos27.0 for the Mac).
"""
import json
import shutil
import sys
from pathlib import Path

root, mine, plugin_class = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])


def edit(path, pairs):
    p = root / path
    text = p.read_text()
    for old, new, why in pairs:
        if text.count(old) != 1:
            sys.exit(f'macos-metal: {path} has {text.count(old)} of {old!r}, not 1')
        text = text.replace(old, new)
        print(f'macos-metal: staged {path}: {why}')
    p.write_text(text)


TRIPLE = "os.environ.get('IOS_TARGET', 'arm64e-apple-ios27.0')"
edit('scripts/build-turnip-darwin.py', [
    ("triple = 'arm64e-apple-ios27.0' if args.target == 'ios27' else 'arm64-apple-ios17.0'",
     f"triple = {TRIPLE} if args.target == 'ios27' else 'arm64-apple-ios17.0'",
     'the Mesa cross file takes the clang target from IOS_TARGET'),
])

# The plug-in class. IOGPU's +[IOGPUMetalDevice registerAcceleratorService:] loads /Library/GPUBundles/<MetalPluginName>.bundle
# and takes NativeAdrenoMetalDevice: macOS-DroidVM's class, a subclass of IOGPUMetalDevice. NativeMetal's iOS class (QuartzCore
# hooks by shared cache address, the files OneiOS appends to it) stays in the staged tree, edited by the stage edit, and is
# not compiled.
shutil.copyfile(plugin_class, root / 'drivers/AdrenoMetal/NativeAdrenoMetalPluginMacOS.mm')
print(f'macos-metal: staged drivers/AdrenoMetal/NativeAdrenoMetalPluginMacOS.mm: {plugin_class}')
edit('scripts/build-adreno-metal-plugin.py', [
    ("'arm64e-apple-ios27.0' if IOS27 else 'arm64-apple-ios17.0'",
     "__import__('os').environ.get('IOS_TARGET', 'arm64e-apple-ios27.0') if IOS27 else 'arm64-apple-ios17.0'",
     'the plug-in and RustPacBoundary are compiled for IOS_TARGET'),
    ("plugin = (ROOT / 'drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm').read_text()\nfor original, replacement in PLUGIN_REPLACED:",
     "plugin = (ROOT / 'drivers/AdrenoMetal/NativeAdrenoMetalPluginMacOS.mm').read_text()\nfor original, replacement in []:",
     "the plug-in is macOS-DroidVM's macOS class; the iOS class's replacements do not apply"),
    ("'-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface', '-o', exe]",
     "'-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface', '-framework', 'IOKit', "
     "'-framework', 'CoreFoundation', '-F', str(__import__('os').environ['IOS_TBD'] + '/System/Library/PrivateFrameworks'), "
     "'-framework', 'IOGPU', '-lc++', '-o', exe]",
     'the macOS class links IOKit, CoreFoundation and the private IOGPU (its superclass IOGPUMetalDevice)'),
    ("    MinimumOSVersion='27.0' if IOS27 else '17.0'), fmt=plistlib.FMT_XML))",
     "    CFBundleSupportedPlatforms=['MacOSX'], LSMinimumSystemVersion='27.0'), fmt=plistlib.FMT_XML))",
     'a macOS bundle: LSMinimumSystemVersion, MacOSX platform'),
])
# The probe daemon after the bundle is the iPad's launchd probe: the macOS build stops once the bundle is signed and checked.
p = root / 'scripts/build-adreno-metal-plugin.py'
text = p.read_text()
anchor = '# The logging grants let it read the whole unified log for the export (NativeOsLogExport.mm).'
if text.count(anchor) != 1:
    sys.exit('macos-metal: build-adreno-metal-plugin.py has no probe daemon anchor')
text = text[:text.index(anchor)] + "print('PASS: macOS Metal plugin bundle', bundle, cdhash)\nraise SystemExit(0)\n" + text[text.index(anchor):]
p.write_text(text)
print('macos-metal: staged scripts/build-adreno-metal-plugin.py: stops after the bundle (no iPad probe daemon)')

# The Mac's own Mesa patches (MESA_PATCHES_DIR/*.patch, in name order) are recorded in the pins' list after the others: the
# Turnip script refuses a Mesa tree that the recorded patches do not reconstruct (scripts/mesa_patch_identity.py).
pins_path = root / 'scripts/data/adreno-compiler-inputs.json'
pins = json.loads(pins_path.read_text())
for patch in sorted(mine.glob('*.patch')):
    entry = 'patches/mesa/' + patch.name
    (root / 'patches/mesa').mkdir(parents=True, exist_ok=True)
    shutil.copy(patch, root / entry)
    if entry not in pins['patches']:
        pins['patches'].append(entry)
        print(f'macos-metal: staged scripts/data/adreno-compiler-inputs.json: patch {entry} recorded')
pins_path.write_text(json.dumps(pins, indent=2) + '\n')

# The accelerator by class. Turnip's virtio-gpu backend and two of the frontend's own connections (the display hold and the
# surface sync, open type 0x4149) look for the iOS class IOAcceleratorES; the macOS AGXAccelerator subclasses IOAccelerator.
# Turnip takes TU_DARWIN_SERVICE (mesa-patches/0001; the macOS class sets AGXAccelerator), the frontend looks for
# AGXAccelerator.
frontend = root / 'drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm'
text = frontend.read_text()
old = 'matching("IOAcceleratorES")'
if text.count(old) != 2:
    sys.exit(f'macos-metal: NativeBridgeMetalFrontend.mm has {text.count(old)} IOAcceleratorES lookups, not 2')
frontend.write_text(text.replace(old, 'matching("AGXAccelerator")'))
print('macos-metal: staged NativeBridgeMetalFrontend.mm: the display hold and the surface sync open AGXAccelerator')
