#!/usr/bin/env python3
"""What a watch build changes in the staged copy of the kernel base's build scripts (userland/metal/watch/build.sh, after
`oneios-tool ios metal-stage-edit`). Each edit says what it is and fails when the line it edits is not there exactly once.

  stage-watch.py STAGED_ROOT [MESA_PATCHES_DIR]

The iOS recipe is not edited: these are edits of the staged copy under METAL_WORK only. The target triple the two scripts
hard-code (arm64e-apple-ios27.0) is read from IOS_TARGET instead (scripts/ios/env.sh: arm64e-apple-watchos27.0 for a watch);
without IOS_TARGET they keep it.
"""
import sys
from pathlib import Path

root = Path(sys.argv[1])
mine = Path(sys.argv[2]) if len(sys.argv) > 2 else None
repo = Path(sys.argv[3]) if len(sys.argv) > 3 else None


def edit(path, pairs):
    p = root / path
    text = p.read_text()
    for old, new, why in pairs:
        if text.count(old) != 1:
            sys.exit(f'watch-metal: {path} has {text.count(old)} of {old!r}, not 1')
        text = text.replace(old, new)
        print(f'watch-metal: staged {path}: {why}')
    p.write_text(text)


TRIPLE = "os.environ.get('IOS_TARGET', 'arm64e-apple-ios27.0')"
edit('scripts/build-turnip-darwin.py', [
    ("triple = 'arm64e-apple-ios27.0' if args.target == 'ios27' else 'arm64-apple-ios17.0'",
     f"triple = {TRIPLE} if args.target == 'ios27' else 'arm64-apple-ios17.0'",
     'the Mesa cross file takes the clang target from IOS_TARGET'),
])
edit('scripts/build-adreno-metal-plugin.py', [
    ("'arm64e-apple-ios27.0' if IOS27 else 'arm64-apple-ios17.0'",
     "__import__('os').environ.get('IOS_TARGET', 'arm64e-apple-ios27.0') if IOS27 else 'arm64-apple-ios17.0'",
     'the plug-in, RustPacBoundary and the probe daemon are compiled for IOS_TARGET'),
])

# The watch's own Mesa patches (MESA_PATCHES_DIR/*.patch, in name order) are recorded in the pins' list after the others: the
# Turnip script refuses a Mesa tree that the recorded patches do not reconstruct (scripts/mesa_patch_identity.py).
if mine and mine.is_dir():
    import json, shutil
    pins_path = root / 'scripts/data/adreno-compiler-inputs.json'
    pins = json.loads(pins_path.read_text())
    for patch in sorted(mine.glob('*.patch')):
        entry = 'patches/mesa/' + patch.name
        (root / 'patches/mesa').mkdir(parents=True, exist_ok=True)
        shutil.copy(patch, root / entry)
        if entry not in pins['patches']:
            pins['patches'].append(entry)
            print(f'watch-metal: staged scripts/data/adreno-compiler-inputs.json: patch {entry} recorded')
    pins_path.write_text(json.dumps(pins, indent=2) + '\n')

# The macOS SDK's headers mark thread_suspend, thread_get_state and thread_resume unavailable on watchOS; libsystem_kernel in
# the watch's cache exports them (macho-check verifies it at the end of the build). The two files that call them (the
# frontend's crash-stack sampler, NativeTurnipSmoke.h) get a header that gives them names without the availability attribute.
header = root / 'drivers/AdrenoMetal/WatchThreadApi.h'
header.write_text(
    '// OneiOS (userland/metal/watch/stage-watch.py): the mach thread calls the macOS SDK marks unavailable on watchOS.\n'
    '#pragma once\n#include <TargetConditionals.h>\n#include <mach/mach.h>\n#if TARGET_OS_WATCH\n'
    'extern "C" kern_return_t nb_thread_suspend(thread_act_t) __asm("_thread_suspend");\n'
    'extern "C" kern_return_t nb_thread_get_state(thread_act_t, thread_flavor_t, thread_state_t, mach_msg_type_number_t *) __asm("_thread_get_state");\n'
    'extern "C" kern_return_t nb_thread_resume(thread_act_t) __asm("_thread_resume");\n'
    '#define thread_suspend nb_thread_suspend\n#define thread_get_state nb_thread_get_state\n#define thread_resume nb_thread_resume\n#endif\n')
for name in ('NativeBridgeMetalFrontend.mm', 'NativeTurnipSmoke.h'):
    path = root / 'drivers/AdrenoMetal' / name
    text = path.read_text()
    inc = '#include <mach/mach.h>\n'
    if text.count(inc) != 1:
        sys.exit(f'watch-metal: {name}: #include <mach/mach.h> is not there exactly once')
    path.write_text(text.replace(inc, inc + '#include "WatchThreadApi.h"\n'))
    print(f'watch-metal: staged {name}: thread_suspend/get_state/resume through WatchThreadApi.h')

# A tree with userland/metal/ShaderCacheRow.inc has its stage edit (oneios-ios metal.rs, pool_row_edits) declare and call
# asoft_shcache_row_start next to the command pool row's start. The oneios-tool binary at hand may be an older one: make the
# same three edits here, once.
if repo and (repo / 'userland/metal/ShaderCacheRow.inc').is_file():
    pl = root / 'drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm'
    text = pl.read_text()
    if 'asoft_shcache_row_start(gpu->port)' not in text:
        for old, new in (
            ('extern "C" void oneios_gpu_pool_row_start(unsigned port);   // CommandPoolRow.inc (OneiOS)\n',
             'extern "C" void oneios_gpu_pool_row_start(unsigned port);   // CommandPoolRow.inc (OneiOS)\nextern "C" void asoft_shcache_row_start(unsigned port);   // ShaderCacheRow.inc (ASoftware)\n'),
            ('        oneios_gpu_pool_row_start(gpu->port);\n', '        oneios_gpu_pool_row_start(gpu->port);\n        asoft_shcache_row_start(gpu->port);\n'),
            ('        oneios_gpu_pool_row_start(port);\n', '        oneios_gpu_pool_row_start(port);\n        asoft_shcache_row_start(port);\n'),
        ):
            if text.count(old) != 1:
                sys.exit(f'watch-metal: NativeAdrenoMetalPlugin.mm has {text.count(old)} of {old!r}, not 1')
            text = text.replace(old, new)
        pl.write_text(text)
        print('watch-metal: staged NativeAdrenoMetalPlugin.mm: the shader cache row start declared and called (as the newer stage edit does)')

# The plug-in's own text: its failure rows name the Turnip build's last start-up step (WatchVirtgpu.inc's watchTurnipNote), and the
# place where the device is made says once when the constructor's TU_DARWIN_VIRTGPU chose the route (watchRouteNote). Both functions
# are defined at the end of the file (the include is appended there); their declarations go before the first use.
WATCH_EDITS = (
    ('snprintf(text, sizeof text, "PUB no device: %.40s", nmb_last_error());',
     'snprintf(text, sizeof text, "PUB %.22s | %.30s", watchTurnipNote(), nmb_last_error());'),
    # the client's failure rows go through clientFailure: its "no-device" and "no-cachedir" rows get the note in front of the reason
    # (the call's own line stays as it is: the plug-in script anchors on it)
    ('static void clientFailure(unsigned port, const char *step, const char *detail) {\n    if (Gpu *gpu = makeGpu(port)) {\n',
     'static void clientFailure(unsigned port, const char *step, const char *detail) {\n    if (Gpu *gpu = makeGpu(port)) {\n'
     '        std::string watchMerged;\n'
     '        if (!strncmp(step, "no-", 3)) {watchMerged = std::string(watchTurnipNote()) + " | " + (detail ? detail : ""); detail = watchMerged.c_str();}\n'),
    ('        gpu->mark(0x6802);\n', '        gpu->mark(0x6802);\n        watchRouteNote(gpu->port);\n'),
    ('    if (device) {\n        gClientPort = port;\n', '    if (device) {\n        watchRouteNote(port);\n        gClientPort = port;\n'),
)
# An anchor that a staged build script also edits (scripts/*.py name its first line as a literal) must not be changed here: that script
# would fail at its plug-in step, after the long compiles. Checked for every edit before any is made.
scripts = {p.name: p.read_text() for p in (root / 'scripts').glob('*.py')}
for old, _ in WATCH_EDITS:
    lines = [l for l in old.split('\n') if l.strip()]
    line = lines[0].strip() if len(lines) == 1 else old.replace('\n', '\\n')   # a script holds a multi-line anchor with \n escapes
    clash = [name for name, body in scripts.items() if line in body]
    if clash:
        sys.exit(f'watch-metal: the plug-in text {line!r} is also an anchor of {", ".join(clash)}: do not edit it here')
pl = root / 'drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm'
text = pl.read_text()
for old, new in WATCH_EDITS:
    if text.count(old) != 1:
        sys.exit(f'watch-metal: NativeAdrenoMetalPlugin.mm has {text.count(old)} of {old!r}, not 1')
    text = text.replace(old, new)
head, sep, rest = text.partition('\n\n')           # the hook defines come first, then the file's own text
text = head + '\n\nstatic const char *watchTurnipNote();   // WatchVirtgpu.inc\nstatic void watchRouteNote(unsigned port);\n\n' + rest
pl.write_text(text)
print("watch-metal: staged NativeAdrenoMetalPlugin.mm: the failure rows carry the Turnip build's last start-up step, and the route note")
