#!/usr/bin/env python3
"""Tests of userland/metal/ios16/stage-ios16.py against the pinned sources (external/, or ONEIOS_METAL_EXT).

  python3 userland/metal/ios16/test_stage_ios16.py

Skipped (exit 0, one line) when the pinned Droid-VM-UniXNU and NativeMetal are not there.
"""
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
EXT = Path(os.environ.get('ONEIOS_METAL_EXT') or HERE.parents[2] / 'external')
HAVE = (EXT / 'Droid-VM-UniXNU/scripts/build-adreno-metal-plugin.py').is_file() and (EXT / 'NativeMetal/NativeAdrenoMetalPlugin.mm').is_file()
STAGE = HERE / 'stage-ios16.py'


def staged_tree():
    root = Path(tempfile.mkdtemp(prefix='ios16-stage-'))
    (root / 'scripts').mkdir()
    for n in ('build-turnip-darwin.py', 'build-adreno-metal-plugin.py'):
        shutil.copy(EXT / 'Droid-VM-UniXNU/scripts' / n, root / 'scripts' / n)
    (root / 'drivers/AdrenoMetal').mkdir(parents=True)
    for n in ('NativeAdrenoMetalPlugin.mm', 'NativeBridgeMetalFrontend.mm'):
        shutil.copy(EXT / 'NativeMetal' / n, root / 'drivers/AdrenoMetal' / n)
    return root


def compiled_addresses():
    spec = importlib.util.spec_from_file_location('s', STAGE)
    src = STAGE.read_text()
    ns = {'re': re}
    exec(src[src.index('def compiled_addresses'):src.index('plugin_text = ')], ns)
    return ns['compiled_addresses']


@unittest.skipUnless(HAVE, 'the pinned sources are not in ' + str(EXT))
class Stage(unittest.TestCase):
    def run_stage(self, root):
        return subprocess.run([sys.executable, str(STAGE), str(root)], capture_output=True, text=True)

    def test_the_pinned_plugin_compiles_ios17_addresses_for_arm64(self):
        # the reason for the guard: without it the arm64 build holds iPadOS 17.7's QuartzCore addresses
        text = (EXT / 'NativeMetal/NativeAdrenoMetalPlugin.mm').read_text()
        found = compiled_addresses()(text)
        for a in ('0x1f491ae10', '0x1ed7abf10', '0x1f4919dc0', '0x1f4919c20', '0x189651efc'):
            self.assertIn(a, found)

    def test_staged_plugin_has_no_shared_cache_address_in_compiled_code(self):
        root = staged_tree()
        try:
            r = self.run_stage(root)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            text = (root / 'drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm').read_text()
            self.assertEqual(compiled_addresses()(text), [])
            # the guarded block is there, with its empty replacement
            self.assertIn('#if !defined(ONEIOS_IOS16)', text)
            self.assertIn('static void reportDisplayState(Gpu &) {}', text)
            # the arm64e block is untouched
            self.assertIn('#if defined(__arm64e__)', text)
        finally:
            shutil.rmtree(root)

    def test_scripts_follow_the_target(self):
        root = staged_tree()
        try:
            self.assertEqual(self.run_stage(root).returncode, 0)
            plugin = (root / 'scripts/build-adreno-metal-plugin.py').read_text()
            self.assertIn("'-DONEIOS_IOS16=1'", plugin)
            self.assertIn("2 if ARM64E else 0", plugin)
            self.assertIn("if IOS27 and ARM64E:", plugin)
            self.assertNotIn("\nif IOS27:\n    objcopy", plugin)
            self.assertIn("os.environ.get('IOS_TARGET'", (root / 'scripts/build-turnip-darwin.py').read_text())
            front = (root / 'drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm').read_text()
            self.assertNotIn('MTLLanguageVersion3_1', front)
            # the pipeline library: off by default (nil), Metal's own method with ASOFT_PIPELINE_LIBRARY=1
            self.assertIn('getenv("ASOFT_PIPELINE_LIBRARY")', front)
            self.assertIn('no pipeline library on this GPU', front)
            self.assertIn('class_getInstanceVariable(base,"_pipelineLibraryBuilder")', front)
        finally:
            shutil.rmtree(root)

    def test_three_lane_function_constants_have_a_size(self):
        # iOS 16's QuartzCore declares fc_color_opcodes0/1 as UChar3 (MTLDataType 51); the pinned constantBytes refused every 3-lane type
        # ("constant type 51 is not qualified") and backboardd aborted. Every type of the table, scalar to 4-lane, has a size, and the
        # sizes are the bridge's (packed lanes).
        root = staged_tree()
        try:
            pinned = (root / 'drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm').read_text()
            self.assertNotIn('case 51:', pinned)
            self.assertEqual(self.run_stage(root).returncode, 0)
            front = (root / 'drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm').read_text()
            body = front[front.index('static uint64_t constantBytes('):]
            body = body[:body.index('\n}\n')]
            sizes = {}
            for cases, size in re.findall(r'((?:case \d+:)+)return (\d+);', body):
                for t in re.findall(r'case (\d+):', cases):
                    sizes[int(t)] = int(size)
            families = {3: 4, 16: 2, 29: 4, 33: 4, 37: 2, 41: 2, 45: 1, 49: 1, 53: 1, 81: 8, 85: 8}   # first type of a family: lane bytes
            for first, lane in families.items():
                for lanes in (1, 2, 3, 4):
                    self.assertEqual(sizes.get(first + lanes - 1), lane * lanes, (first, lanes))
            self.assertEqual(sizes[51], 3)
            self.assertNotIn(0, [v for v in sizes.values()])
        finally:
            shutil.rmtree(root)

    def test_an_edit_that_does_not_fit_fails(self):
        # the edits are exact: a second run on the staged tree has nothing to edit and says so
        root = staged_tree()
        try:
            self.assertEqual(self.run_stage(root).returncode, 0)
            r = self.run_stage(root)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn('not 1', r.stdout + r.stderr)
        finally:
            shutil.rmtree(root)

    def test_the_other_recipes_do_not_read_ios16_files(self):
        # iOS 27 (userland/metal/build.sh) and watchOS (userland/metal/watch/build.sh) never name this folder, nor its hooks file
        base = HERE.parent
        for f in [base / 'build.sh', base / 'watch/build.sh', base / 'watch/stage-watch.py']:
            if f.is_file():
                t = f.read_text()
                self.assertNotIn('ios16', t, f)
                self.assertNotIn('20H392', t, f)


if __name__ == '__main__':
    if not HAVE:
        print('test_stage_ios16: skipped, no pinned sources in', EXT)
        sys.exit(0)
    unittest.main()
