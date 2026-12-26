# kernel/patches/oneios-hosted/keystore: the AppleKeyStore service in software

Owner: q5-keystore (job Q5 of the board's queue of 2026-11-11). With `0022-keystore.patch`.

**The default software backend is not a security boundary.** Its class keys are derived from a constant in
`OneiOSKeyStore.cpp`. Whoever can read the Data store (`data/data.img`) can unwrap keys it wrapped, and no file on the Data volume
is encrypted by the guest. The store is protected by what One UI gives the file (the phone's own file-based
encryption of `/data`), nothing more. There is no passcode, no lock and no Secure Enclave. It exists so that iOS's
daemons find the service they expect and the keychain can store items.

`OneiOSKeyStoreTEE.inc` adds opt-in new writes through an Android KeyMint key and can still read legacy software
wraps. The kernel validates the class and both buffer lengths before each call. An authenticated unwrap error is
returned to the caller. The guest's Data file protection still comes from One UI. See the
[KeyMint build and test notes](../../../../docs/keystore-tee.md) for the experimental prerequisites.

## Why

The S24 Ultra has no Secure Enclave, and the collection's `com.apple.driver.AppleSEPKeyStore` (the real
`AppleKeyStore` class, a SEP client) is left out of `kernel.kc` (`oneios-tool prelink roots`, `FORCE_OUT` in `tools/oneios-tool/crates/oneios-prelink/src/roots.rs`). Without a
service of that name, launchd logged `failed to find AppleKeyStore service` and its keybag boot task
`MKB_INIT: FATAL KEYBAG ERROR: failed to load system bag`.

**AppleSEPKeyStore must stay out of the roots.** This service registers a class named `AppleKeyStore`; with the
original in the collection the name is taken, `oneios_keystore_start` says so and starts nothing. Nothing in the
collection's closure links against the original kext (`kernel.kc.prelink.json` "closure"), so nothing else changes
in the prelink.

## What it is

| Piece | From | What |
|---|---|---|
| `AppleKeyStore` (IOService on IOResources) and `AppleKeyStoreUserClient` | UniXNU's **AppleKeyStoreState**, `NativeKeyStoreEvents.cpp`, BSD-2-Clause-Patent, at the kernel base's submodule commit (`external/Droid-VM-UniXNU/drivers/AppleKeyStoreState`, 42ff83e), compiled with hosted dispatch and logging edits | The matching class MobileKeyBag's event registration looks for, and the answers to libaks's state queries |
| `OneiOSKeyStore.cpp` | here, after Droid-VM's `package/KeyStoreProbe.cpp` and `KeyStoreWrap.inc` | the start, the class keys, wrap and unwrap, migration replies, and selector logging |
| `oneios-tool kernel gen keystore` | `tools/oneios-tool/crates/oneios-kernel/src/build_oneios_keystore.rs` (was `build-oneios-keystore.py` here), after `kernel gen aes` | `build/oneios-keystore/liboneioskeystore.a` in the kernel build tree |
| `0022-keystore.patch` | here | `oneios_keystore_start()` called from `oneios_board_late_start` (`osfmk/arm64/oneios_host.c`); `owner-dataprotect` on by default (`bsd/vfs/kpi_vfs.c`) |

Unlike the software AES, the two classes subclass `IOService` and `IOUserClient` of the kernel itself: no binding to
an original class of the collection is generated, and nothing depends on the kernelcache's addresses.

What the guest gets:

- **A system keybag that is always loaded, with no passcode.** `aks_get_system` (selector 14) answers handle 0;
  keybagd needs no `systembag.kb`, and `/private/var/keybags` stays empty (`docs/userland.md`, tweak `keybag`).
  The lock state (selector 7) is "unlocked since boot"; the device state (17, 35) is the DER set libaks parses,
  with `sls` = 3 (MobileKeyBag's "no passcode set", Droid-VM's iPadOS 27 value; boot argument `oneios-aks-sls=N`
  for another). Selectors 0, 4, 5, 8, 9, 12, 13, 26, 27, 32, 55, 100, 101 and 115 succeed with no output.
- **Additional iOS 27 selectors and async wake-port leak fix** (`OneiOSKeyStoreSelectors.inc`, ported from
  `brunostjohn/ios-on-switch-lmao` `AKSSelectors.h` / `NativeKeyStoreEvents.cpp`, `BSD-2-Clause-Patent`, commit
  `9f681c3358`): `aks_get_bag_uuid` (23) returns a stable 16-byte per-device RFC 9562 v8 UUID for handle 0
  (derived via SHA-256 from `/arm-io/data-store`'s `oneios,volume-uuid` + `oneios,sha256`, falling back to `kRoot`)
  and `0xe00002f0` (`kAksNotFound`) for other handles; `aks_get_configuration` (31) and `aks_memento_get_state`
  (139) answer `0xe00002f0`; `aks_generation` (40) returns `[0]` when a scalar output is requested;
  `aks_notify_state_set` (102) / `aks_notify_state_is_set` (103) latch and read the first-unlock notification flag;
  `aks_se_support_in_rm_is_set` (107) answers `[0]`. On any successful async call
  (`rc == kIOReturnSuccess && args->asyncWakePort != MACH_PORT_NULL`), the staged user client calls
  `releaseAsyncReference64(args->asyncReference)` so the transferred wake-port send right is not leaked. Host unit
  test: `keystore/tests/selectors.cpp` (run by `kernel/tests/host.sh`; host-tested only, not phone-booted).
- **Class keys.** One 256-bit key per protection class (a class is the low five bits of the number libaks passes:
  A to D are 1 to 4, the keychain's classes 6 to 12), made at start as AES-256 of a label and the class number under
  the constant root key. The same on every boot and every phone: keys wrapped on one start unwrap on the next.
- **Wrap and unwrap** (`aks_wrap_key` selector 10, `aks_unwrap_key` selector 11; scalars in: keybag handle and
  class; the key in and out as structures; for 10 the class as the scalar out). AES key wrap with padding
  (RFC 5649) under the class's key, in software through the kernel's `libkern/crypto/aes.h` (corecrypto). Keys of
  1 to 512 bytes; a wrapped key is the key rounded up to 8 bytes plus 8, the size a real one has (40 bytes for a
  32-byte key). Unwrapping with another class, or changed bytes, fails with `0xe00002bc`. The start runs a test
  (wrap, unwrap, wrong class, changed byte, three lengths) and starts nothing if it fails.
- **Data migration queries** (24B156). `aks_stash_load` (34) takes two scalars (bag handle and flags) and
  returns one scalar, zero. Libaks converts that scalar to a boolean for whether a stash was loaded. The
  hosted system bag is already available and there is no stash. `aks_get_internal_info_for_key` (93) takes
  one bag-handle scalar and an optional 18-byte key identifier. It returns zero bytes, including when the
  caller supplies an out-of-line output buffer. The software service has no SEP key metadata.
- **The Data volume's protection classes** (UniXNU's `owner-dataprotect`, `ipados27-bringup.patch`, already in the
  board series): the Data volume is an unencrypted APFS volume, where APFS keeps no class. The class a caller sets
  on a file or folder is kept in the extended attribute `com.unixnu.dataprotect-class`, and a file without one reads
  as class D. `0022` turns this on without a boot argument (`owner-dataprotect=0` turns it off).
- Every other selector fails with `0xe00002c7`, as UniXNU's does. The log records each selector's first success, first error, and first unsupported reply with the
  calling process (`oneios-keystore: selector N from NAME: 0x...`). The first unsupported reply also logs
  scalar input count and values, structure input size, scalar output count and structure output size.
  Selectors 256 and higher share the existing rate limit.

Boot arguments: `oneios-keystore=0` (no service: the old failure), `oneios-aks-sls=N`, `owner-dataprotect=0`. None is
needed; xnuhost's default boot arguments are unchanged.

Not provided: keybags other than the system one (backup, escrow, per-user), passcode change, the reference-key
operations (`aks_ref_key_*`: selectors that reach the Secure Enclave's own keys, used for attestation and some
`SecKey` items), per-file keys in the kernel (the Data volume is unencrypted, APFS asks for none), any in-kernel
caller of the original kext's exported functions (none is in the collection's closure).

## Build

`kernel/build-hosted.sh` adds `oneios-tool kernel gen keystore` to the board's archives of the build's device
repository, before the GPU's, and adds `-Wl,-force_load,{tree}/build/oneios-keystore/liboneioskeystore.a` to the
hosted defconfig's `CONFIG_XNU_EXTRA_LD_ARCHIVES`. `kernel/lib/stage.sh` checks out the component's submodule. The
component's static initializer is taken out of `__mod_init_func` and run by `oneios_keystore_start` inside a module
load, as for NativeAES. `oneios_keystore_start` is weak in `oneios_host.c`: a kernel linked without the archive
starts none.

## Tested

The original bridge was tested on the PC on 2026-11-11. The 2026-12-04 phone baseline shows it starting and
refusing datamigrator selectors 93 and 34. The added replies pass `kernel/tests/host.sh` on the build laptop
(scalar and structure arguments, inline and out-of-line empty replies, malformed requests). The changed
archive and 24B156 kernel built with `HOSTED_OUT=airfix ONEIOS_CRYPTO=original kernel/build-hosted.sh`.
On the 2026-12-04 S24 Ultra upgrade boot, both replies returned success to datamigrator and iOS
reported `Keybag loaded successfully`. See the [migration timings and proof lines](../../../../docs/migration-24b156-2026-12-04.md).

- The key wrap, on the host once (not a committed test): `wrapKey` and `unwrapKey` as they are in
  `OneiOSKeyStore.cpp`, compiled against OpenSSL's AES, give the bytes of OpenSSL's `aes-256-wrap-pad` for every
  key length from 1 to 512, unwrap them, and refuse a changed byte.
- In the guest (`qemu-aarch64 -cpu cortex-a710`, 8 vCPUs, 4 GiB, `docs/building.md` section 5): the service
  starts, its start test passes, launchd finds it and the keybag boot task ends with `DONE MKB_INIT`. Called and
  answered: 0 and 14 (keybagd), 7 and 35 (powerd), 17 (backboardd), 10 and 11 (securityd wraps and unwraps).
  Called and **not answered**: 107 (keybagd). Not checked: a keychain item read back after a restart, the
  protection-class attribute on a file. The log lines and the boots: `kernel/patches/oneios-hosted/README.md`,
  "0022-keystore".
