#!/usr/bin/env python3
"""What an iOS 16.7 build (iPhone10,3 20H392, plain arm64) changes in the staged copy of the kernel base's build scripts and of
the pinned plug-in sources (userland/metal/ios16/build.sh, after `oneios-tool ios metal-stage-edit --rt`). Each edit says what
it is and fails when the text it edits is not there exactly once.

  stage-ios16.py STAGED_ROOT

Nothing of the iOS 27 or watchOS recipe is edited: these are edits of the staged copy under METAL_WORK only, and the iOS 27
(userland/metal/build.sh) and watchOS (userland/metal/watch/build.sh) staged files are not read by this script.

What differs from an iOS 27 / watchOS build and why:
- the compiler target comes from IOS_TARGET (arm64-apple-ios16.0), in the two scripts that hard-code arm64e-apple-ios27.0;
- no pointer authentication: the PAC renames of the Rust bridge, RustPacBoundary.c and scripts/rust-pac-rewrite.py are for arm64e
  only, and the Mach-O check expects subtype 0 (arm64) instead of 2 (arm64e);
- the plug-in's bundle says MinimumOSVersion from IOS_MIN;
- every compile gets -DONEIOS_IOS16=1 (the frontend's _MTLDevice size check is already relaxed by `ios metal-stage-edit`: iOS 16.7's
  _MTLDevice has 528 bytes of instance, iPadOS 17.7's 536, read from Metal's class_ro in the 20H392 cache);
- NativeBridgeMetalFrontend.mm: the default language version of a source compile is Metal 3.0 (NoNameBuilder/OneiOS 6ac6f9f4, MIT);
- NativeAdrenoMetalPlugin.mm: the code that reads or writes fixed addresses of iPadOS 17.7's (21H461) QuartzCore
  (patchFramebufferBranch, sampleDisplay, markSample, reportDisplayState with 0x1f491ae10 and the other addresses) is not
  compiled with ONEIOS_IOS16, and reportDisplayState is an empty function; the staged text is then checked for a shared cache
  address in code that is compiled.
"""
import re
import sys
from pathlib import Path

root = Path(sys.argv[1])


def edit(path, pairs):
    p = root / path
    text = p.read_text()
    for old, new, why in pairs:
        if text.count(old) != 1:
            sys.exit(f'ios16-metal: {path} has {text.count(old)} of {old!r}, not 1')
        text = text.replace(old, new)
        print(f'ios16-metal: staged {path}: {why}')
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
     'the plug-in and the probe daemon are compiled for IOS_TARGET'),
    ("link_extra, PAC_RENAMES = [], {",
     "ARM64E = 'arm64e' in __import__('os').environ.get('IOS_TARGET', 'arm64e')\n"
     "link_extra, PAC_RENAMES = [], {",
     'ARM64E: whether the target has pointer authentication'),
    ("if IOS27:\n    objcopy = ",
     "if IOS27 and ARM64E:\n    objcopy = ",
     'the PAC renames of the Rust bridge and RustPacBoundary are for arm64e only'),
    ("if IOS27:\n    subprocess.run(['python3', ROOT / 'scripts/rust-pac-rewrite.py'",
     "if IOS27 and ARM64E:\n    subprocess.run(['python3', ROOT / 'scripts/rust-pac-rewrite.py'",
     'rust-pac-rewrite.py is for arm64e only'),
    ("'-fstack-protector-strong']",
     "'-fstack-protector-strong', '-DONEIOS_IOS16=1', '-Wno-error=unguarded-availability-new']",
     'ONEIOS_IOS16 for every compile; the SDK is macOS 27.2 and the frontend names newer Metal types (MTLCommandQueueDescriptor, iOS 18): availability warnings stay warnings'),
    ("MinimumOSVersion='27.0' if IOS27 else '17.0')",
     "MinimumOSVersion=__import__('os').environ.get('IOS_MIN', '27.0') if IOS27 else '17.0')",
     'the bundle names the deployment target of IOS_MIN'),
    ("== (0xfeedfacf, 0x100000c, 2 if IOS27 else 0)",
     "== (0xfeedfacf, 0x100000c, 2 if ARM64E else 0)",
     'the Mach-O check expects ARM64 (subtype 0) when the target is not arm64e'),
])

# ---- the frontend: the default Metal language version of a source compile
# The default of compileArguments (no languageVersion in the options) is Metal 3.1, which iOS 16's Metal does not have (3.0 is its
# newest). The same one-line change as NoNameBuilder's 6ac6f9f4 for the iPhone X 16.5 guest (lastksmg's commit in
# github.com/NoNameBuilder/OneiOS, branch ios16-s25; the repository's licence is MIT, Copyright (c) 2026 akshaynexus and OneiOS
# contributors): "Use iOS 16 Metal language version for plugin".
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ("(NSUInteger)MTLLanguageVersion3_1",
     "(NSUInteger)MTLLanguageVersion3_0",
     'the default Metal language version of a source compile is 3.0, the newest iOS 16 has (NoNameBuilder/OneiOS 6ac6f9f4, lastksmg, MIT)'),
])

# ---- the pipeline library (QuartzCore's MetalContext, 20H392)
# What 20H392's own code does (read from the cache's QuartzCore and Metal; userland/metal/ios16/PIPELINE-LIBRARY.txt):
# - QuartzCore's context init asks the device for newPipelineLibraryWithFilePath:error: (kept at context+0xc58), sends it setLabel:
#   and setDisableRunTimeCompilation:YES when it is not nil. The draw path returns at once while context+0xc58 is nil, else asks it
#   newRenderPipelineStateWithName:options:reflection:error: (options 0) and goes on to its own pipeline creation when the answer is
#   nil (it only logs localizedDescription).
# - Metal's _MTLDevice newPipelineLibraryWithFilePath:error: hands the device's _pipelineLibraryBuilder (an ivar) to a C builder;
#   _MTLPipelineLibrary newRenderPipelineStateWithName: builds a render pipeline descriptor of that name from the library data, sets
#   descriptor.pipelineLibrary = self and sends the device newRenderPipelineStateWithDescriptor:options:reflection:error:;
#   setDisableRunTimeCompilation: stores the flag and forwards it to the library's two caches.
# So both selectors are Apple's own methods of the library object and are reached only when the device returns one. The frontend
# answers nil (it holds no Apple GPU binaries), which QuartzCore skips whole. With ASOFT_PIPELINE_LIBRARY=1 in the process
# environment the device answers what Metal's own _MTLDevice method answers (only when the device's _pipelineLibraryBuilder is set;
# nil with an error else), so the two selectors run as Apple wrote them and the descriptor reaches our
# newRenderPipelineStateWithDescriptor:. Off by default.
OLD_PL = (' if(error)*error=nbError([NSString stringWithFormat:@"no pipeline library on this GPU: %@",path.lastPathComponent]);\n'
          ' return nil;\n}\n')
NEW_PL = (' if(getenv("ASOFT_PIPELINE_LIBRARY") && !strcmp(getenv("ASOFT_PIPELINE_LIBRARY"),"1")) {\n'
          '  Class base=objc_getClass("_MTLDevice");Ivar builder=base?class_getInstanceVariable(base,"_pipelineLibraryBuilder"):nullptr;\n'
          '  Method own=base?class_getInstanceMethod(base,@selector(newPipelineLibraryWithFilePath:error:)):nullptr;\n'
          '  if(builder && own && *(void **)((char *)(__bridge void *)self+ivar_getOffset(builder))) {\n'
          '   id library=nil;\n'
          '   @try {library=((id (*)(id,SEL,NSString *,NSError **))method_getImplementation(own))(self,@selector(newPipelineLibraryWithFilePath:error:),path,error);}\n'
          '   @catch(NSException *e) {NBLOG(@"native-metal: pipeline library %@: %@",path.lastPathComponent,e.reason);library=nil;}\n'
          '   if(library)return library;\n'
          '   if(error && !*error)*error=nbError([NSString stringWithFormat:@"the pipeline library %@ was refused",path.lastPathComponent]);\n'
          '   return nil;\n'
          '  }\n'
          ' }\n'
          ' if(error)*error=nbError([NSString stringWithFormat:@"no pipeline library on this GPU: %@",path.lastPathComponent]);\n'
          ' return nil;\n}\n')
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    (OLD_PL, NEW_PL, "newPipelineLibraryWithFilePath:error: answers Metal's own library object with ASOFT_PIPELINE_LIBRARY=1 (its newRenderPipelineStateWithName: and setDisableRunTimeCompilation: are Apple's)"),
])

# ---- function constants of three lanes (uchar3, QuartzCore's fc_color_opcodes0/1)
# The frontend's constantBytes() gave the byte size of a function constant by its MTLDataType and left out every three-lane vector
# ("3-wide vectors are not qualified"): newFunctionWithName:constantValues:error: answered nil with "constant type 51 is not
# qualified" and the caller aborted. 51 is MTLDataTypeUChar3 (Metal's MTLDataType.h: UChar 49, UChar2 50, UChar3 51, UChar4 52).
# iOS 16.7's QuartzCore.metallib declares fc_color_opcodes0 (index 58) and fc_color_opcodes1 (59) of fixed_frag_lph_cph and
# fixed_frag_lph_cpf as UChar3; iOS 27's QuartzCore declares the same two as UChar4 (4-lane, a type constantBytes knew), so only
# iOS 16's backboardd hit it (11 aborts in 10 minutes on the S25, "Metal failed to specialize fragment function").
# A three-lane constant is its three lanes packed (the translator's FunctionConstantValue wants exactly lanes * lane bytes, and
# the bridge's own constant_bytes already gives the same sizes). The caller's value is padded to four lanes or packed: its first
# three lanes are the constant either way, so three lanes are read from the pointer.
edit('drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm', [
    ("scalars and 2/4-wide vectors; 3-wide vectors are not qualified)",
     "scalars and 2/3/4-wide vectors, a 3-wide one packed: its first three lanes)",
     'the comment of constantBytes'),
    ("  case 3:case 29:case 33:return 4;\n",
     "  case 5:case 31:case 35:return 12;\n  case 18:case 39:case 43:return 6;\n  case 47:case 51:case 55:return 3;\n  case 83:case 87:return 24;\n"
     "  case 3:case 29:case 33:return 4;\n",
     'constantBytes answers a three-lane vector (float3 12, half3/short3/ushort3 6, char3/uchar3/bool3 3, long3/ulong3 24)'),
])

# ---- the plug-in: iPadOS 17.7's QuartzCore addresses are not compiled for iOS 16
PLUGIN = 'drivers/AdrenoMetal/NativeAdrenoMetalPlugin.mm'
begin = "static unsigned patchFramebufferBranch(uintptr_t slide) {\n"
end = "        markSample(gpu, now, 0xA000);\n    } @catch (NSException *) {}\n}\n"
edit(PLUGIN, [
    ("static bool readTask(uintptr_t address, void *out, size_t size) {",
     "[[maybe_unused]] static bool readTask(uintptr_t address, void *out, size_t size) {",
     'readTask is only used by code that iOS 16 does not compile'),
    ("static bool writeTask(uintptr_t address, const void *data, size_t size) {",
     "[[maybe_unused]] static bool writeTask(uintptr_t address, const void *data, size_t size) {",
     'writeTask is only used by code that iOS 16 does not compile'),
    (begin,
     "#if !defined(ONEIOS_IOS16)\n// OneiOS (userland/metal/ios16/stage-ios16.py): everything up to the #else reads or writes fixed addresses of iPadOS 17.7's (21H461)\n"
     "// QuartzCore (0x1f491ae10, 0x1ed7abf10, 0x1f4919dc0, 0x1f4919c20, 0x189651efc, 0x184461928); iOS 16.7's is another image. Not compiled for iOS 16.\n" + begin,
     'patchFramebufferBranch, sampleDisplay, markSample and reportDisplayState are left out of the iOS 16 build'),
    (end,
     end + "#else\nstatic void reportDisplayState(Gpu &) {}   // OneiOS: no fixed QuartzCore addresses on iOS 16 (userland/metal/ios16/stage-ios16.py)\n#endif\n",
     'reportDisplayState is an empty function on iOS 16'),
])


def compiled_addresses(text):
    """The shared cache addresses (0x1xxxxxxxx) that are in code a build with ONEIOS_IOS16 and no __arm64e__ compiles: the text
    with the blocks of `#if defined(__arm64e__)` and `#if !defined(ONEIOS_IOS16)` (up to their #else) taken out, and the comments."""
    out, stack = [], []   # (special?, kept?)
    for line in text.split('\n'):
        s = line.strip()
        if re.match(r'#\s*if', s):
            stack.append((True, False) if s in ('#if defined(__arm64e__)', '#if !defined(ONEIOS_IOS16)') else (False, True))
            continue
        if re.match(r'#\s*else\b', s):
            special, kept = stack[-1]
            if special:
                stack[-1] = (True, True)
            continue
        if re.match(r'#\s*endif\b', s):
            stack.pop()
            continue
        if all(kept for _, kept in stack):
            out.append(re.sub(r'//.*$', '', line))
    return sorted(set(re.findall(r'0x1[0-9a-f]{8}\b', '\n'.join(out))))


plugin_text = (root / PLUGIN).read_text()
left = compiled_addresses(plugin_text)
if left:
    sys.exit('ios16-metal: shared cache addresses in code that iOS 16 compiles: ' + ' '.join(left))
print(f'ios16-metal: staged {PLUGIN}: no shared cache address is in code that iOS 16 compiles')
