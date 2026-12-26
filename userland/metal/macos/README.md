# The Mac's Metal plug-in on metal2vulkan-rt

The same Metal stack iOS 27 uses (`oneios-tool build guest metal`: the frontend, the bridge on metal2vulkan-rt at
`RT_PIN`, Turnip with the OneiOS Mesa patches), built for macOS 27 (`arm64e-apple-macos27.0`) with the Mac's plug-in
class from macOS-DroidVM (`overlay/metal/NativeAdrenoMetalPlugin.mm`).

    userland/metal/macos/build.sh [stage|turnip|bridge|plugin|finish|addon|all]

| step | what it does |
| --- | --- |
| `stage` | `oneios-tool ios metal-stage-edit --rt` on a fresh work root, then `stage-macos.py`: the Mac's class in place of the iOS one, the macOS link line and Info.plist, `AGXAccelerator` as the service the frontend looks up, the Mesa patches of `mesa-patches/`, and `MacRtSwitches.inc` appended to the class |
| `turnip` | Turnip for macOS from the staged Mesa |
| `bridge` | the rt bridge (`userland/metal/rt/bridge`) for `arm64e-apple-darwin` |
| `plugin` | compiles and links `NativeAdrenoMetal`, signs the bundle |
| `finish` | `macho-check.py --platform macos` on both Mach-O files, `record.py` writes `NativeAdrenoMetal.build.json` |
| `addon` | `addon.py`: the GPU add-on in use (`kernel.kc.gpuaddon`) with the new bundle, and its trust list |

`all` is `stage` to `finish`. The compiling steps take the machine's build lock (`/root/asoft-build.lock`); set
`BUILD_LOCK` to another file when the caller already holds it.

## What it needs (environment)

`METAL_WORK`, `METAL_OUT`, `ONEIOS_METAL_EXT` (the externals: NativeMetal, Droid-VM-UniXNU, NativeAdreno,
NativeMobileDisplay, AdrenoPM4, mesa-droidvm), `MACOS_DROIDVM` (the Mac's class), `MACOS_TBD` (the macOS 27 link
stubs), `ONEIOS_TOOL`, `M2V_SRC` (metal2vulkan at `RT_PIN`), `M2V_RT_WORK`, `RT_LOCK` (the bridge's Cargo.lock), and for
`addon`: `MACOS_ADDON`, `MACOS_TRUST`.

## Mesa patches of the Mac (`mesa-patches/`, applied after OneiOS's own)

- `0001-turnip-darwin-virtgpu-service.patch`: the IOKit service Turnip opens is named by `TU_DARWIN_SERVICE` (the Mac's
  is `AGXAccelerator`).
- `0002-ir3-spill-sparse-next-use.patch`: the spiller's next-use distances as sparse per-block sets instead of two
  dense blocks x definitions tables. Same register allocation (checked value by value against the dense code, listings
  identical); on a 1092-block / 255,732-definition shader the next-use step goes from 2.3 s and 2.1 GiB to 0.03 s and
  7 MiB. Not Mac-specific: it applies to every guest's Turnip.

## Not here yet

- The two translator patches of macOS-DroidVM for video wallpaper frames (`patches/metal2vulkan-macos/0001`, `0002`:
  two-plane YCbCr planes only / codes in place) do not apply to the rt tree (its texture code is laid out differently).
  The 2026-12-01 build on the legacy bridge did not have them either.
- `MacRtSwitches.inc` takes iOS's values for the render server and a client; they are not measured on a Mac.
