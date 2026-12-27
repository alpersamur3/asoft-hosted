# kernel/patches/oneios-hosted/keystore: the AppleKeyStore service in software

Owner: q5-keystore (job Q5 of the board's queue of 2026-11-11). With `0022-keystore.patch`.

**This is not a security boundary.** The class keys are derived from a constant in `OneiOSKeyStore.cpp`. Whoever
can read the Data store (`data/data.img`) can unwrap every key this service wrapped, and no file on the Data volume
is encrypted by the guest. The store is protected by what One UI gives the file (the phone's own file-based
encryption of `/data`), nothing more. There is no Secure Enclave. The passcode a guest can have ("A passcode" below) does not
change any of this. It exists so that iOS's
daemons find the service they expect and the keychain can store items.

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
| `AppleKeyStore` (IOService on IOResources) and `AppleKeyStoreUserClient` | UniXNU's **AppleKeyStoreState**, `NativeKeyStoreEvents.cpp`, BSD-2-Clause-Patent, at the kernel base's submodule commit (`external/Droid-VM-UniXNU/drivers/AppleKeyStoreState`, 42ff83e), compiled with a few lines added | The matching class MobileKeyBag's event registration looks for, and the answers to libaks's state queries |
| `OneiOSKeyStore.cpp` | here, after Droid-VM's `package/KeyStoreProbe.cpp` and `KeyStoreWrap.inc` | the start, the class keys, wrap and unwrap, the hooks the component calls, the log lines |
| `AsoftPasscode.h`, `AsoftPasscode.cpp`, `AsoftCredentialManager.inc` | here | the passcode: its state, record and crypto (no IOKit, host-tested); the selectors, the file and the boot arguments; `AppleCredentialManager` |
| `oneios-tool kernel gen keystore` | `tools/oneios-tool/crates/oneios-kernel/src/build_oneios_keystore.rs` (was `build-oneios-keystore.py` here), after `kernel gen aes` | `build/oneios-keystore/liboneioskeystore.a` in the kernel build tree |
| `0022-keystore.patch` | here | `oneios_keystore_start()` called from `oneios_board_late_start` (`osfmk/arm64/oneios_host.c`); `owner-dataprotect` on by default (`bsd/vfs/kpi_vfs.c`) |

Unlike the software AES, the two classes subclass `IOService` and `IOUserClient` of the kernel itself: no binding to
an original class of the collection is generated, and nothing depends on the kernelcache's addresses.

What the guest gets:

- **A system keybag that is always loaded, with no passcode** (until one is set, where that is on: "A passcode"). `aks_get_system` (selector 14) answers handle 0;
  keybagd needs no `systembag.kb`, and `/private/var/keybags` stays empty (`docs/userland.md`, tweak `keybag`).
  The lock state (selector 7) is "unlocked since boot"; the device state (17, 35) is the DER set libaks parses,
  with `sls` = 3 (MobileKeyBag's "no passcode set", Droid-VM's iPadOS 27 value; boot argument `oneios-aks-sls=N`
  for another). Selectors 0, 4, 5, 9, 12, 13, 26, 27, 55, 101 and 102 succeed with no output.
- **Class keys.** One 256-bit key per protection class (a class is the low five bits of the number libaks passes:
  A to D are 1 to 4, the keychain's classes 6 to 12), made at start as AES-256 of a label and the class number under
  the constant root key. The same on every boot and every phone: keys wrapped on one start unwrap on the next.
- **Wrap and unwrap** (`aks_wrap_key` selector 10, `aks_unwrap_key` selector 11; scalars in: keybag handle and
  class; the key in and out as structures; for 10 the class as the scalar out). AES key wrap with padding
  (RFC 5649) under the class's key, in software through the kernel's `libkern/crypto/aes.h` (corecrypto). Keys of
  1 to 512 bytes; a wrapped key is the key rounded up to 8 bytes plus 8, the size a real one has (40 bytes for a
  32-byte key). Unwrapping with another class, or changed bytes, fails with `0xe00002bc`. The start runs a test
  (wrap, unwrap, wrong class, changed byte, three lengths) and starts nothing if it fails.
- **The Data volume's protection classes** (UniXNU's `owner-dataprotect`, `ipados27-bringup.patch`, already in the
  board series): the Data volume is an unencrypted APFS volume, where APFS keeps no class. The class a caller sets
  on a file or folder is kept in the extended attribute `com.unixnu.dataprotect-class`, and a file without one reads
  as class D. `0022` turns this on without a boot argument (`owner-dataprotect=0` turns it off).
- **The keybag configuration** (`aks_get_configuration`, selector 31, MobileKeyBag's `MKBGetDeviceConfigurations`):
  the DER set libaks parses with one entry, `gp` (GracePeriod) = `0x7fffffff`, which `MKBScreenLockEnabled` reads
  as "no screen lock" (macOS's "Require password after the display is turned off: Never"). Unanswered, it took the
  screen lock as on: macOS locked at each display sleep and again at the next boot (run J, 2026-12-03). Boot
  arguments `asoft-aks-grace=SECONDS` (another grace period) and `asoft-aks-config=0` (refused, as before).
- Every other selector fails with `0xe00002c7`, as UniXNU's does. Each selector is logged once when first called
  and once when it first fails, with the calling process (`oneios-keystore: selector N from NAME: 0x...`), so the
  boot log names what the guest asks for that is not answered.

Boot arguments: `oneios-keystore=0` (no service: the old failure), `oneios-aks-sls=N`, `asoft-aks-grace=N`,
`asoft-aks-config=0`, `owner-dataprotect=0`, `asoft-passcode=0|1`, `asoft-passcode-reset=1`. None is
needed; xnuhost's default boot arguments are unchanged.

Not provided: keybags other than the system one (backup, escrow, per-user), the reference-key
operations (`aks_ref_key_*`: selectors that reach the Secure Enclave's own keys, used for attestation and some
`SecKey` items), per-file keys in the kernel (the Data volume is unencrypted, APFS asks for none), any in-kernel
caller of the original kext's exported functions (none is in the collection's closure).

## A passcode (the iPhone Duo guest, 2026-12-23)

iOS's own passcode: set, change and remove in Settings, lock and unlock on the lock screen, the retry waits, and "before
first unlock" after a restart. It is on in a guest whose device tree says `iPhone19,4`, or with the boot argument
`asoft-passcode=1`; `asoft-passcode=0` turns it off. In every other guest, and in the Duo until a passcode is set, each
selector gets the answer described above: `asoft_aks_method` declines and the component answers. The one difference in a
Duo without a passcode is that the service `AppleCredentialManager` exists.

### What it protects, and what it does not

**It keeps people out of the user interface, not out of the data.** The guest does not encrypt its Data volume. Whoever
can read `data.img` reads the files, and can unwrap the keychain's keys, because the class keys come from a constant and
not from the passcode. Whoever can write it can delete the passcode's record. The locked state is not enforced on keys
either: wrap and unwrap work while the guest is locked and before its first unlock (Apple's Secure Enclave refuses the
classes A and C then). Root in the guest can do all of this from inside.

- The passcode is not stored. The record holds a random 32-byte salt and PBKDF2-HMAC-SHA256 of the passcode, with as many
  rounds as take about 0.1 s on the device (20,000 to 2,000,000). A 4- or 6-digit passcode can be found from the record
  by trying them all: do not use one here that protects something else.
- "Erase Data after 10 failed attempts" does nothing: no limit is reported to iOS (configuration key `mua`), so iOS
  never erases the guest and never disables it for good. After the ninth wrong try the wait stays at 8 hours.
- The grace period ("Require Passcode After...") is stored and reported, but a lock is always immediate.

### Never at the cost of the data

The class keys and every wrapped key are the same with and without a passcode. Setting, changing, removing, forgetting or
losing it changes one file. A kernel from before this feature ignores that file: the same store starts there with no
passcode and all its keys readable; back on this kernel the passcode is asked again.

### The record

`/private/var/db/asoft-passcode.store` on the guest's Data volume, owner root, mode 0600. It is there, and not in a file of
the host, because erasing, copying or moving the Duo's Data must do the same to its passcode; and it needs no new channel
to the engine. Two slots of 4096 bytes, each with a sequence number and a SHA-256 over the slot. A write goes over the
older slot and is flushed (`fsync`, `F_FULLFSYNC`) before the answer; the newest whole slot counts. So a power cut leaves
the old or the new state. A set, change or removal writes both slots, so the previous verifier is gone. The number of
wrong tries is written **before** a try is judged. No file, or an empty one: no passcode. No whole slot in a file that is
there: no passcode, and the log says so (a data volume nobody can open would be the worse failure).

It is read at the first AppleKeyStore call after the Data volume is mounted read-write (keybagd's, before any app starts).

### Forgotten passcode

The boot argument **`asoft-passcode-reset=1`** (off by default) removes the record at the next start and touches nothing
else. In a development build of the app it goes into `dev-args.txt` as two lines: `--set`, then `boot-args-add=WORDS
asoft-passcode-reset=1`, all in one line. WORDS are the ones the app itself gave at the last start (the `boot-args-add=` in
its log line `start (...)`): this setting **replaces** the app's, and without `asoft-x1=1` the Duo does not start. After one start
**take both lines out again**, else every start removes the passcode. The log says `asoft-passcode: asoft-passcode-reset=1: the
passcode was removed, no data was touched`. Whoever can set the guest's boot arguments can use it; a release build of the app
has no switch for it yet.

### Selectors

Read from 24C69's libaks, keybagd and AppleSEPKeyStore. "Declined" means the answer from before this feature.

| Selector | libaks | With a passcode set |
|---|---|---|
| 7 | lock state | bit 0 locked, bit 2 unlocked since boot |
| 17, 35 | (extended) device state | `ss` as 7; `sls` 0 or 1; `sb` seconds to wait; `sfa` wrong tries |
| 8, 32 | lock | locks now |
| 9 | unlock | `{bag, passcode, length, 1 = ACM context}`; wrong 0xe00002ce, while waiting 0xe007c008 (not counted) |
| 42 | verify | `{bag, memento, packed, length, 1 = ACM context}`, packed = 2, passcode, external form of a context or nothing: the same check without unlocking; resets the count when right and marks that context as having proved the passcode (below). Also answered with **no** passcode set, where only the empty one is right |
| 15 | change secret | starts a change (works without a passcode too: that is how one is set) |
| 3, 5, 105, 4 | save bag, set system, epilogue, unload | the rest of a change, below |
| 30, 31 | configuration | keeps and reports `gp`; `cpg`, the passcode's generation (0 for the first, +1 for each change) |
| 12 | unlock bag | refused for the system bag; it succeeds blindly otherwise |

**The change** is keybagd's two-phase one: 15 checks the old passcode (a wrong one counts as a try) and keeps the new verifier
in memory under a new handle; 3 gives keybagd something to write to `systembag.kb` (a line of text, no secret; nothing reads
it back while selector 14 answers); **5 stores it**; 105 and 4 end it. Until 5 the old passcode is whole.

After a change of the state clients get 0xe3ffd00d (keybagd posts `com.apple.mobile.keybagd.lock_status`), and 0xe3ffd00f at
the first unlock of a start.

Asked for by iOS, not answered, and not on the way of setting, changing, removing or entering a passcode: 57 (the state of
a paired watch, sharingd), 107 (Secure Element in recovery mode, keybagd), 135 (backup beacon), 142 (internal state). 173 was
seen on the phone too; its caller was not found. 31 answered 0xe00002c2 once: the component's own argument check.

### The front camera ("Unlock with Front Camera", 27.3)

On a real Duo an exclave holds a secret and unlocks the Secure Enclave's key store after a match. Here a library in
bioconvenienced answers in the exclave's place, and this file keeps what it needs:

- a flag in the record (bit 1 of the word at 12; an older kernel ignores it), set by selector 0xa50f only with the right passcode
  or in a credential context that proved it. While it is set 31 reports `cf` = 0x20 and 173 answers 1;
- a token in memory, given only by a passcode unlock (or by turning the feature on). It is gone after a restart, a passcode
  change, five faces in a row that did not match, 48 hours, or when the daemon asks for it. While wrong passcodes make the
  lock screen wait, no face unlocks. So the first unlock of a start is always the passcode's.

Selector 0xa50f takes `{operation, 16 bytes of a context or zero}` and answers `{state, lockout reason, misses, lockout now}`;
operations: 0 state, 1 on, 2 off, 3 drop the token, 4 unlock, 5 another face. The caller needs the entitlement
`com.apple.keystore.convenience-bio`.

**It is weaker than Apple's.** The match is made by ordinary code in the guest, without Apple's check for photographs, and
whoever is root in the guest can call operation 4. 172's state numbers are not known: it stays refused.

**AppleCredentialManager.** Settings and profiled do not hand keybagd a passcode but a credential context that carries it,
and Settings asks LocalAuthentication (coreauthd) for leave before it shows the first page.
`AsoftCredentialManager.inc` is that service in software: contexts in kernel memory only, by a random 16-byte id, wiped when
deleted or when their last client is gone. Data comes encrypted (HKDF-SHA256 of the context's seed, AES-256-GCM).

Read from 24C69's ACMLib, ModuleACM, coreauthd, LocalAuthenticationCore and the passcode code of Settings. After an 8-byte
header (`44 52 43 53`, command, 0, flags, 2); `id` is a context's 16 bytes, numbers are 32 bits.

| Command | In | Out | Answer |
|---|---|---|---|
| 0x01, 0x24, 0x34 / 0x12, 0x25 / 0x13 / 0x02 | | | create / external form / attach / delete a context |
| 0x28, 0x29, 0x35 | `id`, type, ... | data | set, get, copy a context's data |
| 0x03 verify policy | `id`, name and NUL, 1 byte preflight, greatest age, count, count x {type, length, bytes} | satisfied, then the requirement: type, state, priority, length, bytes | below |
| 0x04 has credential | `id`, type, scope | 0 or 1 | type 1 (passcode validated): whether it was; every other type 0 |
| 0x09 remove credentials | `id`, type, scope | | type 1: the context has to prove the passcode again |
| 0x19 get variable | variable | bytes | what 0x2c wrote in this start; never written: -7, which LocalAuthentication reads as "no value". Own answers: 0x45 (context pools: 13 x 16 bits), 0x47 (ms since boot) |
| 0x2c set variable | variable, access, length, 16 + 16 bytes, bytes | | kept until the restart, 128 bytes at most, length 0 removes. 0x2b not zero (Stolen Device Protection on): -14 |
| 0x33 SEP control | `id` or 0, count and parameters, 12, {1, operation, 0} | length, bytes | operation 2: 0x200 zero bytes, the ratchet's configuration and state (idle); 1 (reset): done; others -5 |

LocalAuthentication's storage keys are variables under other numbers (LACStorage key: variable): 1: 0x0d, 3: 0x25, 4: 0x26,
6: 0x29, 7: 0x2b (Stolen Device Protection), 11: 0x2e, 12 and 14: 0x33, 15: 0x32, 16: 0x34, 17: 0x35, 18: 0x36, 19: 0x37,
20: 0x3c, 22: 0x3e (sensor trust), 23: 0x3f, 24: 0x43, 25: 0x3d (its strict mode), 27: 0x49 (extended protection), 28: 0x4a,
1001: 0x2a.

**Policies.** The passcode's (`DeviceOwnerAuthentication`, `DeviceOwner`, `LBDeviceOwnerAuthentication`, `TouchIdEnrollment`,
`BiometricRatchetAuthentication`, `LocationBasedTrustComputer`, `DeveloperModeSigning`) ask for requirement 1, the passcode,
and are satisfied only in a context that selector 42 marked after the right one; a passcode merely put into a context, or a
credential a client adds (0x05, not answered), proves nothing, and every set, change or removal takes all marks back. The
biometric ones ask for requirement 3 and are never satisfied: iOS says biometrics are not available.
One exception: `BiometricRatchetAuthentication` (LAPolicy 1026) is Stolen Device Protection's question, the one behind "Turn
Passcode On", "Change" and "Turn Off". Settings sends it with option 1062, "no authentication if the protection is off";
coreauthd puts that into the context (data 9, byte 8), and as the protection is never on, it is satisfied. The old passcode is
still asked for by Settings and checked by selectors 42 and 15. Payment, watch and presence policies answer -5, as every command
not named here: that is what ACMLib says itself when the service is missing. The log names each refused command with its
variable, control code, policy, credential or data type, once: `asoft-passcode: AppleCredentialManager: command 0x19 variable
0x2b from coreauthd: -7 (never set)`.

### Tested

- On the PC, `hosttest/test_passcode.cpp` (ASan, UBSan): the crypto against OpenSSL both ways; set, wrong, change, remove,
  generation; the waits, also over a restart; a power cut at the byte positions of a set, a change and a removal (all in the
  first 140 and last 40 bytes of a slot, every 97th between); a damaged slot, both damaged, an empty file, no file, a volume that
  refuses writes; the credential commands, the variables, the ratchet and the
  policies in the bytes ACMLib sends, and 200,000 random ones.
- In a guest (24C69 on the PC, an arm64 VM, software drawing, 2026-12-23), a small test program that the kernel starts
  beside launchd calls the selectors and `AppleCredentialManager` over IOKit. Six boots on one store, each cut with SIGKILL: (1) the
  answers without a passcode, set, lock, wrong, unlock, verify, change by credential contexts, four wrong tries, the wait;
  (2) before first unlock, the count of 4 still there, the wait over, unlock, remove, set again; (3) the kernel from before this
  feature on the same store: no passcode; (4) this kernel again: the passcode is still asked and right; (5)
  `asoft-passcode-reset=1`: removed; (6) `asoft-passcode=0`. A key wrapped in boot 1 before there was a passcode unwraps in all six.
  After LocalAuthentication's commands were added, boots 1 and 2 were run again on that kernel (116 and 20 checks, none
  failed; boots 3 to 6 were not). There the program also asks, in coreauthd's order, what a tap on "Turn Passcode On" asks (all
  variables above, the ratchet, policy 1026 with and without option 1062), and checks the passcode policy after no, a wrong, an
  empty and the right passcode and after a change.
- On the phone the first version showed "Turn Passcode On" and the tap did nothing: commands 0x19, 0x2c, 0x33 and 0x03 answered -5.
- On the phone the second version (2026-12-23) stopped at policy 1026 with -3, from ACMLib and not from the kernel: the answer was
  an "and" of no requirement, and ACMLib takes 1 to 10. It is now a passcode requirement that is met. The PC test did not see
  this because it reads the bytes itself.
- Not run with this version: Settings, the lock screen, keybagd's own change. That needs the phone.

## Build

`kernel/build-hosted.sh` adds `oneios-tool kernel gen keystore` to the board's archives of the build's device
repository, before the GPU's, and adds `-Wl,-force_load,{tree}/build/oneios-keystore/liboneioskeystore.a` to the
hosted defconfig's `CONFIG_XNU_EXTRA_LD_ARCHIVES`. `kernel/lib/stage.sh` checks out the component's submodule. The
component's static initializer is taken out of `__mod_init_func` and run by `oneios_keystore_start` inside a module
load, as for NativeAES. `oneios_keystore_start` is weak in `oneios_host.c`: a kernel linked without the archive
starts none.

## Tested

On the PC only, 2026-11-11. Nothing here has run on the phone.

- The key wrap, on the host once (not a committed test): `wrapKey` and `unwrapKey` as they are in
  `OneiOSKeyStore.cpp`, compiled against OpenSSL's AES, give the bytes of OpenSSL's `aes-256-wrap-pad` for every
  key length from 1 to 512, unwrap them, and refuse a changed byte.
- In the guest (`qemu-aarch64 -cpu cortex-a710`, 8 vCPUs, 4 GiB, `docs/building.md` section 5): the service
  starts, its start test passes, launchd finds it and the keybag boot task ends with `DONE MKB_INIT`. Called and
  answered: 0 and 14 (keybagd), 7 and 35 (powerd), 17 (backboardd), 10 and 11 (securityd wraps and unwraps).
  Called and **not answered**: 107 (keybagd). Not checked: a keychain item read back after a restart, the
  protection-class attribute on a file. The log lines and the boots: `kernel/patches/oneios-hosted/README.md`,
  "0022-keystore".
