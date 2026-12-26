# How visionOS kit 68 of NativeAdrenoMetal.gpuaddon was built (sha256 60e662f6b46f004029636dadc2563242b1e3b6f802f8a776d5fbb678b7dc3151).
# The bridge and Turnip are the ones built for kit 66 (same sources, same Cargo.lock); kit 68 built stage, plugin, finish and addon again.
# A record with this machine's folders replaced by variables; source it, set the folders, then run
#     bash userland/metal/vision/build.sh stage turnip bridge plugin finish addon   (one step per call)
#
# Sources beside this repository (commits):
#   ONEIOS_METAL_EXT/Droid-VM-UniXNU      github.com/Droid-VM/UniXNU                 62d0b11773ec17561fb409ed6e4c5adfa29ff45b
#   ONEIOS_METAL_EXT/NativeMetal          github.com/Droid-VM/NativeMetal            b0d6a07a3da3e23486593aff235904177e94a3ff plus our one commit
#   ONEIOS_METAL_EXT/NativeAdreno         github.com/Droid-VM/NativeAdreno           627836d507ef08037fff2f9b12e9274ba7b2a4f3
#   ONEIOS_METAL_EXT/NativeMobileDisplay  github.com/Droid-VM/NativeMobileDisplay    ed08bd437b93772d4c41d74633af12446918f18a
#   ONEIOS_METAL_EXT/AdrenoPM4            github.com/UniXNU/AdrenoPM4                282606b528b2595bc4274ea7490b62b323f35a5f
#   ONEIOS_METAL_EXT/mesa-droidvm         github.com/Droid-VM/mesa                   cecc0e96d7193c72356a31abb0cc589e4fc0415e
#   M2V_SRC                               metal2vulkan                               9fac7e19bbc5bae0fe62786b67168f1fed55351f
#
# Before the bridge step: copy release-k68/Cargo.lock to $M2V_RT_WORK/bridge/Cargo.lock (build.sh writes Cargo.toml itself).
# Tools: Ubuntu clang 23.1.6, cctools-port ld64-956.6, rustc of nightly-2026-11-03 with rust-src (1.101.0-nightly 1c3a65069,
# build-std; the "rustc 1.98.0" line of the build record is the default toolchain, not the one the bridge was built with),
# MacOSX27.2.sdk from Apple's Command Line Tools (not included), link stubs made by xros-stubs.sh from the guest's own
# dyld shared cache, uuid E42E5045-A7DB-3F71-AB70-A27E186047CB (not included), oneios-tool built from tools/oneios-tool here.
export METAL_WORK=${METAL_WORK:?} METAL_OUT=${METAL_OUT:?} XROS_TBD=${XROS_TBD:?} M2V_SRC=${M2V_SRC:?}
export M2V_RT_WORK=${M2V_RT_WORK:?} ONEIOS_METAL_EXT=${ONEIOS_METAL_EXT:?}
export METAL_MIN_FREE_MB=400
