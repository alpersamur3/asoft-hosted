# Changes to two of the pinned references

The hosted macOS kernel changes two references under `external/` in place. Nothing applies these patches: after
`scripts/setup/get-references.sh` has checked the pins out, apply them by hand.

    git -C external/UniXNU-droidvm apply "$PWD/kernel/patches/external/UniXNU-droidvm.patch"
    git -C external/NativeMobileDisplay apply "$PWD/kernel/patches/external/NativeMobileDisplay.patch"

| patch | against | files |
|---|---|---|
| `UniXNU-droidvm.patch` | f9121cdc629d64cbd148980cdeef1f069c7f0068 (kernel/pins.sh) | `package/DroidVMVirtioGpu.cpp`, `package/DroidVMVirtioGpuDisplay.cpp` |
| `NativeMobileDisplay.patch` | ed08bd437b93772d4c41d74633af12446918f18a (scripts/setup/get-references.sh) | `NativeLegacyDisplay.cpp`, `ASoftwarePlacement.h` (new) |

What they add:

- The monitor: a second display on virtio-gpu scanout 1, with xnuhost's display event (the configuration interrupt) for a
  monitor that is plugged in or pulled.
- A swap that does not cover the display (Displays' "Use as: Mirror"): the picture is composed into a frame of the
  display's size with black around it (`ASoftwarePlacement.h`).

Both were built only into the macOS kernel (profile `macos-27.2.1-26B131`). The files are shared with the iOS kernel's
display archive, which has not been built with them.
