# Metal guest build

The OneiOS-owned Metal orchestration is in `oneios-tool build guest metal`; the pinned Mesa and
metal2vulkan build systems remain external implementation details. The default bridge is
**metal2vulkan-rt**. Legacy `624bab3` is available only through the existing explicit `--no-metal-rt`
fallback and is never selected silently.

```sh
oneios-tool build guest metal                         # stage, Turnip + RT bridge, plugin, checks, addon
oneios-tool build guest metal --component stage
oneios-tool build guest metal --component turnip,plugin
oneios-tool build guest metal --component finish,addon
oneios-tool build guest metal-rt check                # host m2v-rt-check + abi_smoke
oneios-tool build guest metal-rt test                 # explicit RT unit tests
oneios-tool build guest metal-rt ios --out OUT.a      # arm64e static bridge
```

`--build 24A446|24B156`, `--out DIR`, `--work DIR`, and `--external DIR` select the target and paths.
`JOBS=N` or top-level `--jobs N` bounds the work. Turnip and the RT iOS bridge compile independently and
split the same budget; camera-style object/fixture parallelism uses the same control. A normal component
build does **not** run test suites.

The staged source keeps the existing patch-list checksums and resets a work tree when a patch or its list
changes. Turnip's cross-file inputs are recorded so SDK/toolchain changes cause a fresh Meson setup. The
finish step verifies both Mach-O files against the guest stubs (SDK stubs only when guest stubs are
unavailable), writes `NativeAdrenoMetal.build.json` and `NativeAdrenoMetal.runtime`, and creates the
NGPUADD2 addon with CDHashes. Target/runtime marker mismatches are errors.

`build guest all` uses this RT path and also requires camera, the complete sapd kit, and the local
FairPlay/CoreFP materials unless `--no-camera`, `--no-sapd`, or `--no-fairplay` is explicit. Kernel and
image FairPlay wiring remain in their own build commands. `scripts/release/release.sh` continues to control
publication policy; this module never publishes a legacy addon.

The old `userland/metal/build.sh` and `userland/metal/rt/build.sh` entry points are compatibility
launchers only; they contain no build orchestration. See `rt/README.md` for the RT patches, runtime
capabilities, host evidence, and phone-boot evidence.
