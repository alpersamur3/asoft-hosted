# Sources of ASoftware iOS for Android 0.2.0

Each file the app carries or downloads, and where its source is. The branches of this repository named `0.2.0/...` each hold
one commit with the whole tree that part was built from; the workflow and editor files of OneiOS were left out, and folder names of the
build machine were replaced in a few build records. The notices of all parts are in [NOTICES-0.2.0.txt](NOTICES-0.2.0.txt).

| what | in | source |
|---|---|---|
| the engine (`libxnuhost.so`) and its helpers | the APK | `0.2.0/engine` (81666134da) |
| the engine of 0.2.1, everything else as in 0.2.0 | the APK of 0.2.1 | `0.2.1/engine` (17c25ec) |
| the engine of 0.2.3, everything else as in 0.2.0 | the APK of 0.2.3 | `0.2.3/engine` (297a498) |
| the engine of 0.2.4 | the APK of 0.2.4 | `0.2.4/engine` (79c1abd) |
| iOS 27's kernel, with reims-vgpu's kernel driver | `hosted27-kernel-kit-24A446-exectext-stamp.tar.gz` | `0.2.0/kernel-ios27` (9cabaaa8c5) |
| macOS's kernel | `hostedmac-kernel-kit-26B131-vm16k-sound-exectext-stamp.tar.gz` | `0.2.0/kernel-macos` (ec9cfe3287) |
| the kernel of iOS 16 and iOS 7 | `hosted16-kernel-kit-20H392-vm16k-exectext.tar.gz` | `0.2.0/kernel-ios16` (3c3657e702) |
| watchOS's kernel | `hostedwatch-kernel-kit-24S118-vm16k-exectext.tar.gz` | `0.2.0/kernel-watchos` (3685f8000f) |
| the iPhone Duo's kernel | `hostedduo-kernel-kit-24C69.tar.gz` | `0.2.0/kernel-duo` (4290e5d869) |
| the iPhone Duo's kernel of 0.2.4; the rest of that kit is the 0.2.0 kit's | `hostedduo-kernel-kit-24C69-smooth.tar.gz` | `0.2.4/kernel-duo` (7988bd96df) |
| visionOS's kernel | `hostedvision-kernel-kit-24N120.tar.gz` | `0.2.0/kernel-visionos` (24469a63cd) |
| iOS 27's Metal plug-in | `hosted27-gpu-addon-24A446-previews.bin` | recipe `0.2.0/metal-ios27` (8395e5a7c8); metal2vulkan `0.2.0/ios27-macos` (d3a4b927); reims-vgpu `asoft/g1-bundle-020` (e9bf3880) |
| iOS 27's App Store service, sapd | the same | `sapd/` here, with Unicorn 2.1.4 |
| the iPhone Duo's Metal plug-in | in its kernel kit | recipe `0.2.0/metal-duo` (754e27112f); metal2vulkan `0.2.0/ios27-macos` (d3a4b927) with the two patches in the recipe's `userland/metal/rt/patches` |
| the iPhone Duo's camera plug-in (`H9ISP.mediacapture`) | in its kernel kit | `0.2.0/kernel-duo`: `userland/camera` |
| the iPhone Duo's tables (`device/`) | in its kernel kit | offsets, hashes and settings, made from the system's own files by the tools in `0.2.0/engine` and the app's repository |
| macOS's Metal plug-in | in macOS's kernel kit | recipe `0.2.0/metal-macos` (bb809cd833); metal2vulkan `0.2.0/ios27-macos` (d3a4b927) |
| iOS 16's Metal plug-in | `hosted16-gpu-addon-20H392.bin` | recipe `0.2.0/metal-ios16` (e720f26652); metal2vulkan `0.2.0/ios16` (c3facb0e) |
| watchOS's Metal plug-in | `hostedwatch-gpu-addon-24S118.bin` | recipe `0.2.0/metal-watchos` (d27aefe222); metal2vulkan `0.2.0/watchos` (eae4831f) |
| visionOS's Metal plug-in | `hostedvision-gpu-addon-24N120.tar.gz` | recipe `0.2.0/metal-visionos` (70b6951efc), how it was built in `userland/metal/vision/release-k68`; metal2vulkan `0.2.0/visionos` (9fac7e19) |
| iOS 7's OpenGL ES library and shim (`slots/`) | `hosted7-kit-11D257.tar.gz` | `0.2.0/ios7` (0bed136821): `userland/gl7`, `userland/shim7` |
| the GPU process of a phone without Adreno | the APK | `gpu-host/` here (0.2.4 added `src/crash.rs`; before it, commit 78be305); metal2vulkan `asoft/g1-host-m2v` (5441206c) |
| the Metal-to-Vulkan layer of such a phone | `hosted27-vulkan-layer.so` | reims-vgpu `asoft/g1-vk13` (faa6ccaf); metal2vulkan `asoft/vk13-on-idroid` (9c9c8d1e) |

metal2vulkan and reims-vgpu are the branches of <https://github.com/alpersamur3/metal2vulkan> and
<https://github.com/alpersamur3/reims-vgpu>. The recipes fetch the other sources by commit: Droid-VM's Mesa, UniXNU, NativeMetal,
NativeAdreno and NativeMobileDisplay, and UniXNU's AdrenoPM4. Our change to NativeMetal is in every one of these Metal plug-ins and is
in `nativemetal/` here.

What the kernels are linked with that is Apple's and closed is not here and is not in the kits: each phone joins it from the IPSW it
downloaded. The Metal plug-ins are built with the headers of Apple's macOS SDK and link stubs made from each system's own
libraries; neither is published. The kernels were made by compiling the changed files again and linking on top of an earlier build
(README.md, "The kernel"); a build from a clean clone is untested. visionOS's plug-in was checked on 2026-12-26: the staged sources
made from these branches are the ones it was built from. The iPhone Duo's metal2vulkan and NativeMetal were checked on 2026-12-27: the
commits and patches named here give the files it was built from.
