# Native XNU Kernel + Project Treble VM Acceleration (`/dev/kvm` Primary, `/dev/gunyah` Workaround)

> **Status: Host-tested only — not yet booted on a phone.**
> **Galaxy S24 Ultra default is unchanged:** `vm-backend=xnuhost` remains the default, `oneios-tool build image PROFILE`
> without `--vm-backend` is byte-for-byte unchanged, and `kernel/build-hosted.sh` / `oneios_hosted_defconfig` are
> untouched. `xnuhost`'s `switches:` log line is byte-for-byte unchanged (`line: false` on all VM backend switches).

This document describes OneiOS's opt-in **native-EL1 virtio XNU + Project Treble VM acceleration** path for unlocked
Android devices:

- **Primary generic path (most unlocked Android phones):** a single **non-hosted, native-EL1 virtio XNU kernel**
  (`kernel/build-native-vm.sh`, `oneios_defconfig`, **without** `CONFIG_XNU_HOSTED=y`) running under **`/dev/kvm`
  (`--hypervisor kvm`, `vm-backend=kvm` or `auto`)** — **no Gunyah and no out-of-tree Qualcomm `.ko` modules needed** —
  bridged to standard Android vendor HALs via **Project Treble (`hw-backend=auto|treble`)**.
- **Qualcomm / Samsung unlocked workaround:** the same native-EL1 virtio XNU kernel + Format 1 image set running under
  **`/dev/gunyah` (`--hypervisor gunyah`, `vm-backend=gunyah` or `auto`)** on unlocked Snapdragon devices where Qualcomm
  exposes Gunyah instead of `/dev/kvm` (with `gunyah_host_share` and 2 MiB hugepage/CMA tradeoffs).
- **Locked-bootloader / temp-root Galaxy S24 Ultra default:** hosted **`xnuhost`** (`vm-backend=xnuhost`, untouched
  default; stock locked S24 Ultra firmware refuses unsigned Gunyah VMs with `VM_AUTH_IMAGE` error 6).

---

## 1. Execution paths compared

In OneiOS's standard hosted mode (`vm-backend=xnuhost`, see [architecture.md](architecture.md) and [booter.md](booter.md)),
XNU runs as an ordinary Linux process on One UI's kernel:

- Every iOS system call and Mach trap is intercepted via seccomp in a task process and handed to a vCPU thread (~**70 µs**
  per syscall round trip).
- Every hosted page fault / pmap update crosses the `task_map` / userfaultfd boundary (~**30 µs** per page fault).
- That is roughly **20–30× slower** than hardware EL1 execution on an iPhone for trap-heavy and fault-heavy workloads
  (app launch, `dyld`, `SpringBoard` transitions, CoreAnimation IPC).

Under a hardware hypervisor (**KVM** on most unlocked Android devices, or **Gunyah** on unlocked Snapdragon devices
without KVM), a single native-EL1 virtio XNU kernel runs directly in EL1 with hardware Stage-1 and Stage-2 MMU
translation:

- iOS syscalls, Mach traps, and page faults stay inside guest EL1/EL0 hardware exception paths — no seccomp trap relay,
  no per-iOS-task Linux process, and no `XNU_HOSTED` pmap/userfaultfd layer.
- Guest devices reuse the Droid-VM virtio-mmio stack (`virtio-gpu`, `virtio-blk`, `virtio-input`, `virtio-snd`,
  `virtio-net`, `virtio-media`), bridged on the Android host through **Project Treble** interfaces (`hw-backend=auto|treble`).

| Path | Target devices | Kernel build | Hypervisor / runner | Host HAL bridge | `vm-backend` | Status |
|---|---|---|---|---|---|---|
| **Primary native VM (`/dev/kvm`)** | Most unlocked Android phones (AOSP / MediaTek / Exynos / Pixel / KVM-enabled Snapdragon) | `kernel/build-native-vm.sh` (`oneios_defconfig`, no `CONFIG_XNU_HOSTED=y`) | `/dev/kvm` via `crosvm` (`--hypervisor kvm`, no Gunyah needed) | Project Treble (`hw-backend=auto\|treble`) | `kvm` or `auto` | **Host-tested only — not yet booted on a phone** |
| **Qualcomm / Samsung unlocked workaround (`/dev/gunyah`)** | Unlocked / permissive Snapdragon devices exposing `/dev/gunyah` instead of `/dev/kvm` | `kernel/build-native-vm.sh` (`oneios_defconfig`, no `CONFIG_XNU_HOSTED=y`) | `/dev/gunyah` via `crosvm` (`--hypervisor gunyah`) + out-of-tree GPL-2.0 `.ko` modules | Project Treble (`hw-backend=auto\|treble`) | `gunyah` or `auto` | **Host-tested only — not yet booted on a phone** |
| **Locked-bootloader / temp-root default (`xnuhost`)** | Galaxy S24 Ultra (`SM-S928*`, locked bootloader, KernelSU) and any host without `/dev/kvm` or unsigned Gunyah | `kernel/build-hosted.sh` (`oneios_hosted_defconfig`, `CONFIG_XNU_HOSTED=y`) | Hosted Linux process (`bin/xnuhost`, no hypervisor) | `samsung` (S24 Ultra default) or `treble` | `xnuhost` (**default**) | Active S24 Ultra default |

---

## 2. Primary generic path: `/dev/kvm` + Project Treble (most unlocked Android phones)

On most unlocked Android phones (with kernel KVM enabled and `/dev/kvm` accessible to root), **no Gunyah and no
out-of-tree Qualcomm kernel modules are needed**:

1. **Hypervisor:** `/dev/kvm` driven by `crosvm` with `--hypervisor kvm` (or `--hypervisor auto`, which prefers KVM
   before Gunyah).
2. **Kernel:** the non-hosted, native-EL1 virtio XNU kernel built by `kernel/build-native-vm.sh` (`oneios_defconfig`,
   without `CONFIG_XNU_HOSTED=y`), prelinked into `kernel.kc`.
3. **Image set:** standard Format 1 image set ([image-format.md](image-format.md)) built with
   `oneios-tool build image PROFILE --vm-backend kvm --kernel-kc FILE` (or `--vm-backend auto`), which checks that the
   kernel is not a hosted `oneios_hosted_defconfig` build and writes `vm-backend=kvm` (or `auto`) + `hw-backend=auto`
   into `overlay/userland/xnuhost.conf`.
4. **Host bridges:** Project Treble standard interfaces (`hw-backend=auto|treble`: AIDL HALs via `servicemanager`,
   capability-discovered evdev, standard sysfs classes; see [architecture.md](architecture.md) and [hardware.md](hardware.md) 7e).

---

## 3. Galaxy S24 Ultra (`SM8650`) locked-bootloader reality

Although stock Galaxy S24 Ultra (`SM-S928B`, SM8650, GKI 6.1) exposes `/dev/gunyah` (`gunyah_loader`, `gh_rm_drv`), a
real probe recorded in [agents.md](agents.md) (2026-11-10, `tools/gunyah/README.md` survey) proved that unsigned guest
VMs cannot start on locked S24 Ultra firmware:

- **QTVM image authentication refusal:** attempting to launch in the OEM QTVM slot (`vmid 49`, `pas-id 34`) fails in
  Qualcomm's Resource Manager with **`VM_AUTH_IMAGE` (`0x5600000a`), error 6** — unsigned guest images are rejected by
  firmware policy.
- **Non-QTVM `VM_START` and LEND refusals:** non-QTVM `VM_START` calls are refused, and a memory-LEND launch path
  panicked and reset the device.
- **SM8650 GKI 6.1 kernel bugs:** stock SM8650 6.1 kernels also hit `gunyah_kvcalloc` and SCM VMID allocation bugs that
  require out-of-tree kernel fixes on unlocked kernels.

Because OneiOS's home target is a locked-bootloader Galaxy S24 Ultra running One UI beside iOS, **`xnuhost` remains the
unconditional default (`vm-backend=xnuhost`)**.

---

## 4. Qualcomm / Samsung unlocked workaround (`/dev/gunyah` prerequisites and tradeoffs)

On an unlocked or permissive Snapdragon device where Qualcomm exposes `/dev/gunyah` instead of `/dev/kvm` (for example,
an unlocked SM8750 device or a custom-kernel SM8650 build where unsigned Gunyah guests are permitted), running
`vm-backend=gunyah` (`--hypervisor gunyah`) requires:

1. **Hypervisor device:** `/dev/gunyah` present and accessible to root with unsigned guest launch permitted by firmware.
2. **`crosvm` binary:** an arm64 Android `crosvm` built with Gunyah + Droid-VM virtio-gpu (`drm2kgsl`) support, either
   auto-discovered on the host or pointed to explicitly via `gunyah-crosvm=/path/to/crosvm`.
3. **Out-of-tree GPL-2.0 host kernel modules (supplied separately by the device owner):**
   - `gunyah_host_share` (Gunyah host memory sharing),
   - `gunyah_kvcalloc` (SM8650 large-table allocation workaround),
   - `gh_unmovable` (unmovable Gunyah CMA/guest pages),
   - `udmabuf` (on GKI 6.1 kernels that do not build `CONFIG_UDMABUF=y` in; stock S24 Ultra already has `/dev/udmabuf`).
   - **Licensing boundary:** these kernel modules are GPL-2.0 (see [references.md](references.md), `Droid-VM/gunyah_host_mod`)
     and are **never** bundled in OneiOS's MIT runtime package. `oneios-tool package` explicitly refuses any `*.ko`
     (including `*.ko.gz`, `*.ko.xz`, `*.ko.zst`) placed in a runtime staging directory.
4. **2 MiB hugepage / CMA pool vs One UI way-back cost:**
   - Gunyah requires contiguous guest memory backed by 2 MiB hugepages / CMA (`gunyah-mem-mib`).
   - Reserving a large hugepage pool removes that RAM from Android's reclaimable pool while active. `gunyah-mem-mib=0`
     (auto) bounds guest memory by available hugepages minus `ram-session-reserve` so One UI's return path (`surfaceflinger`,
     the composer, the fork's watcher, and `zygote` restart) keeps the headroom it needs.
   - As with `xnuhost`, the way back to One UI must always work: no grabbing side keys (`event0`, `event2`, `event4`),
     no realtime threads, stay in the session cgroup/namespace, and keep `ram-session-reserve` intact.

---

## 5. Building the native VM XNU kernel and Format 1 image set

### Step 1: Native-EL1 virtio XNU kernel (`kernel/build-native-vm.sh`)

`kernel/build-native-vm.sh` builds the non-hosted, native-EL1 virtio XNU kernel (`KERNEL_DEFCONFIG=oneios_defconfig`,
**without** `CONFIG_XNU_HOSTED=y`) into its own isolated output tree (`out/kernel-native-vm/`, never clobbering
`out/kernel/` or `out/kernel-hosted*`). It never touches `kernel/build-hosted.sh` or `oneios_hosted_defconfig`.

```sh
# Dry-run preflight: check host tools, verify oneios_defconfig has no CONFIG_XNU_HOSTED=y,
# and report external/UniXNU-droidvm Gunyah vCPU compat patch availability (builds nothing)
kernel/build-native-vm.sh --check

# Build the native-EL1 virtio XNU kernel in tmux
scripts/bg.sh kernel-native-vm kernel/build-native-vm.sh
# -> out/kernel-native-vm/builds/<build id>/{xnu.macho, xnu.macho.build.json, series.txt}
# -> linked as out/kernel-native-vm/current
```

Prelink the resulting `xnu.macho` into a native VM `kernel.kc` before building the image set (see [building.md](building.md)
section 3 and [kernel/prelink/README.md](../kernel/prelink/README.md)).

### Step 2: Format 1 image set with `--vm-backend` (`oneios-tool build image`)

`oneios-tool build image` supports `--vm-backend xnuhost|auto|kvm|gunyah` (default `xnuhost`, 100% unchanged when omitted):

```sh
P='profiles/ios-27.0.1-iPhone18,2.toml'

# Primary unlocked generic path (/dev/kvm + Project Treble hw-backend=auto)
scripts/bg.sh image oneios-tool build image "$P" --repo . --no-fetch \
  --vm-backend kvm \
  --kernel-kc out/kernel-native-vm/24A446/kernel.kc

# Auto-detect native VM backend (/dev/kvm, then /dev/gunyah, else xnuhost)
scripts/bg.sh image oneios-tool build image "$P" --repo . --no-fetch \
  --vm-backend auto \
  --kernel-kc out/kernel-native-vm/24A446/kernel.kc

# Unlocked Snapdragon Gunyah workaround (/dev/gunyah + Project Treble hw-backend=auto)
scripts/bg.sh image oneios-tool build image "$P" --repo . --no-fetch \
  --vm-backend gunyah \
  --kernel-kc out/kernel-native-vm/24A446/kernel.kc
```

When `--vm-backend` is `auto`, `kvm`, or `gunyah`:

- **Hosted-kernel mismatch guard:** the Rust builder inspects the sibling build record (`<kernel_dir>/xnu.macho.build.json`,
  `${kernel%.kc}.build.json`, or `${kernel}.build.json` and its `inputs.kernel.path` record if present). If the record
  is a hosted `oneios_hosted_defconfig` / `CONFIG_XNU_HOSTED=y` build, it refuses with a clear error pointing to
  `kernel/build-native-vm.sh`. Pass `--allow-hosted-kernel` only as an explicit testing escape hatch.
- **Session config in overlay:** the builder writes `vm-backend=<val>` and `hw-backend=auto` into
  `overlay/userland/xnuhost.conf` (safely preserving any other lines a hook wrote). Because `overlay/userland/xnuhost.conf`
  is excluded from `manifest.json` hashing ([image-format.md](image-format.md) section 3), it can still be overridden at
  runtime by `/data/local/tmp/oneios/config/xnuhost.conf` via `oneios-tool phone conf set`.

---

## 6. Switches (`xnuhost.conf` / `--set`)

All VM backend switches are registered in [runtime/switches/src/lib.rs](../runtime/switches/src/lib.rs) and validated by
[runtime/xnuhost/src/config.rs](../runtime/xnuhost/src/config.rs). Every switch has `line: false`, so `xnuhost`'s
`switches:` log line is unchanged at defaults and when modified.

| Key | Values | Default | Meaning | Phone |
|---|---|---|---|---|
| `vm-backend` | `xnuhost\|auto\|kvm\|gunyah` | `xnuhost` | `xnuhost`: hosted XNU process (default, required on locked S24 Ultra). `kvm`: primary native-EL1 VM path on unlocked Android phones via `/dev/kvm` + Project Treble (no Gunyah needed). `gunyah`: Qualcomm/Samsung unlocked workaround via `/dev/gunyah`. `auto`: probe `/dev/kvm` then `/dev/gunyah`, falling back to `xnuhost`. | Host-tested only (not booted) |
| `gunyah-mem-mib` | `0..=65536` | `0` | Guest RAM in MiB for the VM runner (`0` = auto-sized minus `ram-session-reserve`; bounded by available 2 MiB hugepages on Gunyah). | Host-tested only (not booted) |
| `gunyah-vcpus` | `0..=8` | `0` | Guest vCPU count for the VM runner (`0` = auto from host CPU topology). | Host-tested only (not booted) |
| `gunyah-crosvm` | path (< 512 bytes) | `""` (empty) | Optional explicit path to the `crosvm` binary; empty auto-discovers. | Host-tested only (not booted) |
| `gunyah-force` | `0\|1` | `0` | `1`: bypass host probe safety gates for experimental unlocked-kernel testing (may panic or reset a locked device). `0`: respect probe verdict. | Host-tested only (not booted) |

Example fragment in `<stage>/config/xnuhost.conf` (or `overlay/userland/xnuhost.conf` written by `oneios-tool build image --vm-backend`):

```text
# Primary unlocked generic device (/dev/kvm + Project Treble)
vm-backend=kvm
hw-backend=auto

# Or Qualcomm/Samsung unlocked Gunyah workaround:
# vm-backend=gunyah
# hw-backend=auto
# gunyah-mem-mib=4096
# gunyah-vcpus=6
# gunyah-crosvm=/data/local/tmp/crosvm
# gunyah-force=0
```

---

## 7. Commands

### Probing and dry-run checks

```sh
# Read-only host capability probe via bridgectl (checks /dev/kvm, /dev/gunyah, hugepages, modules, crosvm)
bridgectl gunyah
bridgectl gunyah --json

# Standalone VM runner probe, preflight check, and dry-run command preview (starts no VM)
oneios-gunyah probe --json
oneios-gunyah check --hypervisor kvm      # primary unlocked generic path (/dev/kvm)
oneios-gunyah check --hypervisor gunyah   # unlocked Snapdragon workaround (/dev/gunyah)
oneios-gunyah check --hypervisor auto
oneios-gunyah --hypervisor kvm --dry-run
```

### Building `bin/oneios-gunyah`

See [building.md](building.md) section 4 for toolchain prerequisites (NDK 28.2, `aarch64-linux-android`):

```sh
# Full runtime build including static bin/oneios-gunyah (requires runtime/gunyah/Cargo.toml)
runtime/build.sh --with-gunyah out/stage
# Equivalent environment toggle:
WITH_GUNYAH=1 runtime/build.sh out/stage

# Build only static bin/oneios-gunyah (no external/virglrenderer required; default output out/gunyah)
runtime/build.sh gunyah
runtime/build.sh gunyah out/stage-gunyah
```

When `runtime/gunyah/Cargo.toml` is present, `runtime/build.sh STAGE` builds and stages static `bin/oneios-gunyah`
automatically; when it is absent, standard `runtime/build.sh STAGE` is unchanged and `--with-gunyah` / `gunyah` fails
clearly with exit 1.

### Packaging with `--with-gunyah`

See [releases.md](releases.md) for manifest and verification rules:

```sh
# Standard package (no gunyah_runner field when bin/oneios-gunyah is absent)
oneios-tool build package 0.1.0-dev

# Package requiring bin/oneios-gunyah (fails if not staged; records "gunyah_runner": "bin/oneios-gunyah")
oneios-tool build package --with-gunyah 0.1.0-dev

# Package with a prebuilt arm64 oneios-gunyah binary
GUNYAH_BIN=out/gunyah/bin/oneios-gunyah oneios-tool build package --with-gunyah 0.1.0-dev
```

When `bin/oneios-gunyah` is staged and executable, `oneios-tool package manifest` includes it in `files` (`0755`) and
adds `"gunyah_runner": "bin/oneios-gunyah"` to `runtime.json`. When absent, `"gunyah_runner"` is omitted so existing
manifests remain byte-for-byte backward-compatible. Standard `scripts/release/release.sh` defaults are untouched.

---

## 8. Verification status

- **Host-tested only — not yet booted on a phone.**
- Verified on the build host:
  - Native VM kernel preflight and image-builder `--vm-backend` flag validation, hosted-kernel build-record refusal,
    `--allow-hosted-kernel` escape hatch, and `overlay/userland/xnuhost.conf` emission
    (`bash scripts/image/test-vm-backend.sh` and `kernel/build-native-vm.sh --check`).
  - Switch catalog + `xnuhost` config parsing, validation, error messages, precedence, and unchanged `switches:` line
    (`cargo test -p oneios-switches -p xnuhost --lib`).
  - `oneios-package` manifest emission with/without `bin/oneios-gunyah` and `.ko` kernel-module refusal
    (`cargo test -p oneios-package`).
  - `oneios-tool build package --with-gunyah` staging, `gunyah_runner` manifest field, default-absent manifest check, and `.ko`
    refusal (`runtime/package/test.sh`).
  - Static repository invariants (`.github/scripts/check-tracked-files.sh && .github/scripts/check-invariants.sh`).
