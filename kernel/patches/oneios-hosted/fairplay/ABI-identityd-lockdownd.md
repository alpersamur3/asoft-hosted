# ABI evidence: fairplaydeviceidentityd and lockdownd vs the FairPlayIOKit user client

Static recovery pass of 2026-12-03 (corefp-darwin stage 2, identity-provider leg). Inputs: the extracted
Apple binaries `/home/akshay/Documents/GitHub/OneiOS/out/tmp-fairplay/fairplaydeviceidentityd` (6.6 MB,
arm64e, iOS 27.0 iphoneos27.0.internal, SDK 24A413 — from its `__info_plist`) and
`.../lockdownd` (968 KB, arm64e). Tools: `llvm-objdump` (`-d`, `--macho --indirect-symbols`,
`--macho --private-headers`, `-s --section=...`), `llvm-nm`, `strings`; import-slot mapping by decoding the
LC_DYLD_CHAINED_FIXUPS payload in shell/awk (format 12, `dyld_chained_ptr_arm64e_bind24` per Apple's
`dyld_chained_fixups.h`; `next` counts **8-byte strides** per llvm `MachOObjectFile.cpp`).
Analysis scratch (disassembly, chain tables) stayed out of the repo.

Marks: **[F]** fact read straight from the binary · **[I]** inference from plaintext surfaces · **[U]** unknown /
not recoverable in this pass. Concise-selector-summary rule obeyed: no disassembly dumps, evidence by
address + one-line quotes.

---

## 1. fairplaydeviceidentityd

### 1.1 What it is authorized to open — [F]

Its embedded entitlements (`com.apple.security.*` XML in the code-signature blob) authorize exactly these
user-client classes:

| entitlement | value [F] |
|---|---|
| `com.apple.security.iokit-user-client-class` | `com_apple_driver_FairPlayIOKitUserClient`, `com_apple_driver_TestIOKitUserClient`, `AvpFairPlayUserClient` |
| `com.apple.private.FairPlayIOKitUserClient.access` | true |
| `AvpFairPlayUserClient.access` | true |
| `com.apple.keystore.fairplay` / `com.apple.keystore.sik.access` / `com.apple.system-keychain` | true |
| `com.apple.security.attestation.access` | true |
| `com.apple.mobileactivationd.device-identifiers` / `.spi` | true |
| `com.apple.private.MobileGestalt.AllowedProtectedKeys` | 4 hashed keys (`TF31PAB6aO8KAbPyNKSxKA`, `re6Zb+zwFKJNlkQTUeT+/w`, `VasUgeSzVyHdB27g2XpN0g`, `nFRqKto/RuQAV1P+0/qkBA`) |
| `com.apple.security.exception.mach-lookup.global-name` | `com.apple.mobileactivationd`, `com.apple.securityd` |
| `com.apple.security.exception.shared-preference.read-write` | `com.apple.fairplaydeviceidentityd` |

Reading: the daemon is allowed to open **three** user clients — the main one, an AVP flavor, and a
*Test* flavor that only exists in entitlements (no other trace in the binary) [F for the list; I for "only
entitlement"].

### 1.2 AvpFairPlayUserClient — one daemon, a virtualization fork — [F]/[I]

- `AvpFairPlayUserClient` appears throughout the entitlement blob (5 hits) and in the UC-class list, next to
  the main class — not as a separate service [F].
- The **only** `kern.*` sysctl string in the whole binary is `kern.hv_vmm_present` (`strings`, VA ≈
  `0x1005d525b`) [F]; `lockdownd` has `kern.bootargs/wakereason/bootsessionuuid` but **not** `hv_vmm_present`
  [F]. `sysctlbyname` is imported.
- Both binaries carry no other AVP-expanding string.

**Conclusion [I]:** "AVP" = the virtualized-platform branch (Apple Virtual Platform): the daemon checks
`kern.hv_vmm_present` and takes the `AvpFairPlayUserClient` (plus `AvpFairPlayUserClient.access` gate)
instead of `FairPlayIOKitUserClient` when it detects a hypervisor. For the bridge: **our software
`FairPlayIOKitUserClient` should also register/answer under an `AvpFairPlayUserClient` alias or the
daemon's vmm-detected path dies** — exact behaviour [U] until a boot log; cheap to support by accepting the
alias in `IOServiceOpen` matching and logging which spelling was used.

### 1.3 IOKit API inventory and the call plumbing — [F]

Undefined imports (`llvm-nm -u`): `IOServiceMatching`, `IOServiceGetMatchingServices` (plural only —
no singular), `IOServiceOpen`, `IOConnectCallStructMethod` (struct variant only — no `IOConnectCallMethod`,
no async), `IOIteratorNext`, `IOObjectRelease`, `IOMainPort` (variable), `IORegistryEntryFromPath`,
`IORegistryEntryCreateCFProperty` (+ `IORegistryEntrySetCFProperty` absent here), plus
`MGCopyAnswer`, `SecKeyCreateSignature` (algorithm constant `kSecKeyAlgorithmECDSASignatureMessageX962SHA256`
[F]), `SecTask*` (audit-token entitlement checks), `SecCertificateCopyData`, `DeviceIdentity*`
(`_DeviceIdentityIsSupported`, `_DeviceIdentityCreateHostSignatureWithCompletion`,
`_DeviceIdentityIssueClientCertificateWithCompletion`), the `kMAOptionsBAA*` constant family, and a legacy
MiG residue (`mach_msg`, `mig_get/put/dealloc_reply_port`, `NDR_record`, `bootstrap_look_up`) [U — purpose].

**The plumbing is deliberately non-linear.** The linker bound all 202 imports into
`__DATA_CONST,__const` at scattered offsets (chain-walked: `_IOServiceMatching` at `0x100626d38` and
`0x100630920`, `_IOServiceOpen` at `0x100626978`/`0x100630af8`, `_IOConnectCallStructMethod` at
`0x100626b18`/`0x100630bc0`, …), and `__text` reaches them through computed table loads
(`adrp x21, 0x100626000 ; … ldr xN, [x21, wK, uxtw #3]` with K derived through multiply/xor sequences),
then signs the branch (`mov x17, #k ; blraa xN, x17`). Two facts follow [F]:

1. **No plaintext service/class-name strings exist for the FairPlay classes.** `FairPlayIOKit` appears
   *only* inside the entitlement XML (file offsets 6587739+); `__cstring`, `__cfstring` (7 CFSTR objects:
   `fpdi`, `com.apple.fairplaydeviceidentityd(.BAA/.baa-prefetch)`, activity keys) and the readable part of
   `__TEXT,__const` contain none of the class names. The runtime names are in the encrypted const blob
   (the same "computed tables" obfuscation the README records for the kext).
2. **Selectors are not immediates.** A whole-file scan for `mov w1, #imm` within 16 instructions before
   any `blr/blraa/braa` finds only `imm=0` candidates; likewise `w2` (IOServiceOpen type) and `x3`
   (input struct size) regress to computed values. The `mov w2, #0x…` population
   (mostly 0x0–0x2100 constants mixed with scrambled ones) cannot be attributed to call sites statically.

Therefore the *exact* `IOServiceMatching` argument strings, `IOServiceOpen` type(s), and the numbered
selector table of `IOConnectCallStructMethod` are **[U] from static analysis** — this is precisely what the
bridge's per-selector boot logging (`oneios-fairplay: selector N from NAME`) was built to recover; the
remap story in fairplay/README ("The numbers are provisional") stands.

### 1.4 What plaintext DOES establish about its job — [F] unless noted

Device-identity inputs it reads (strings, with VA):
- Gestalt/id values: `ChipID`, `BoardId`(as `29BoardId` fragment [U on the prefix]), `UniqueChipID`,
  `UniqueDeviceID`, `SerialNumber`, `model`, `product-id`, and mask templates `XXXX99XXXXXX` / `-ZZ…-ZZ`
  (identity-string scrubbers).
- Registry paths: `IODeviceTree:/`, `IODeviceTree:/product`, `IODeviceTree:/defaults` +
  `IORegistryEntryFromPath/CreateCFProperty` — **reads the device-tree product identity itself**, in
  addition to MobileGestalt [F].
- Product-family vocabulary: `iPhone`, `iPad`, `iPod`, `AppleTV`, `iProd` — the device-type enum space it
  reasons about [I: maps to the FPDI `getDeviceType()` world].
- `com.apple.XCSim`, `kern.hv_vmm_present` — environment forks [F strings].
- Crypto/certs: Apple Root CA chain + `Apple FairPlay AAA Certification Authority` + `FairPlay
  Technologies Root CA` + `FairPlay Internal` (DER, repeated copies) [F]; ECDSA signing with X9.62/SHA-256
  [F]. Logs about "BAA certificates", "host certificates", "Failed to copy host signature." [F].
- XPC activities: `com.apple.fpdi.certpreload.querycert`, `com.apple.fpdi.certpreload.schedule`,
  `com.apple.fpdi.backgroundactivity`, `kFPDIBAAPrefetchActivityEvent` [F].
- Preference keys: `fp-identity-scrambler-version`, `BAAScheduledPrefetchAbsoluteTime`,
  `BackgroundActivityLastRan`, `delay_time/current_time/scheduled_time/rescheduled` [F].
- Its own INFO_PLIST: iPhoneOS 27.0 platform build (no MachServices inside — launchd plist external) [F].

Classification of what we saw [I]:

| Surface | Class | Bridge stance |
|---|---|---|
| device-tree/Gestalt identity reads (paths above) | (a) software-answerable | serve from registry / guest stubs |
| UC handshake + device-identity provisioning via the UC | (a) software-answerable | selectors 0–10 provisional; boot log finalizes |
| BAA cert prefetch/refresh, host-signature issuance via MobileActivation `DeviceIdentity*` | (b)-ish: needs **Apple-issued** host certs eventually; the *activity mechanics* are answerable, the crypto trust is not | refuse-with-log the crypto, answer scheduling (honest-limits rule) |
| `com.apple.private.fairplay.FPDI` client-identifier/capabilities negotiation | (a) surface, (b) substance | echo software identity, mark provenance |
| SEP/attestation (`com.apple.security.attestation.access`, `keystore.sik`) | (b) real SEP/atsep crypto | refuse `0xe00002c7` |

### 1.5 Its XPC/Mach faces — [F]

Advertised/labels: `com.apple.fairplaydeviceidentityd` (peer-event handler logs: "Peer disconnected.",
"Peer received error: %s", "Peer received unexpected object type" — i.e. a tiny dict protocol), xpc
activities `.BAA` / `.baa-prefetch` (label strings `com.apple.fairplaydeviceidentityd.BAA`,
`com.apple.fairplaydeviceidentityd.baa-prefetch`). Consumes: `com.apple.mobileactivationd`
(device-identifiers/spi entitlements + `DeviceIdentity*` calls) and `com.apple.securityd` (mach-lookup
entitlement) [F]. Peer-request keys visible in plaintext: `client-identifier`, `capabilities` [F — keys;
semantics [U]]. Clients-of-it would be fairplayd/FPDI users requesting identity material — consistent with
its `com.apple.private.fairplay.FPDI` entitlement [I].

---

## 2. lockdownd

### 2.1 Verdict: lockdownd never opens a FairPlay user client — [F]

- Its `com.apple.security.exception.iokit-user-client-class` entitlement lists exactly: `AppleSSMAServicesUserClient`,
  `AppleSMCClient`, `AppleGasGaugeUpdateUserClient`, `AppleHPMUserClient`, `AppleARMIICUserClient`,
  `IOThunderboltFamilyUserClient`, `AppleAstrisGpioProbeUserClient`, `IOUserUserClient` — **no
  FairPlay class** [F].
- The one `IOServiceOpen` loop (`disasm 0x100092bec–0x100092c18`) iterates a 0xa8-stride descriptor array at
  `0x1000d6900` whose name fields resolve (packed VA-low encoding `0x1000a5fc4`-style) to
  `AppleANS2DARTNVMeController`, `AppleANS3CGv2Controller`, `AppleANS3NVMeController`,
  `AppleEmbeddedNVMeController`; `mov w2, #0x0` ⇒ **IOServiceOpen type = 0**; results stored back into the
  element (+0x10) [F].
- `IOConnectCallStructMethod` is called from a 2-function wrapper (`0x1000927a8`, `0x100092870`):
  mach port from `[uc+0x10]`, **selector cached at `[uc+0x1c]`**; input struct 24 bytes at `[sp+0x18]`
  (leading u32 pad; u16 = `arg0|1` at +0x1c; then two u32 args; tail zero-filled via
  `stur xzr,[sp,#0x24]`/`str wzr,[sp,#0x2c]`); output 4 bytes (out-size constant `mov w8,#4`);
  second wrapper supplies a caller-owned out buffer and compares failure against
  `0xE00002BD` (kIOReturnUnsupported) to trigger a reconnect/reopen [F]. Given §2.1's entitlement list and
  the surrounding battery/NVMe code, these structured calls are the non-FairPlay plumbing [I].

### 2.2 lockdownd's FairPlay is in-process CESM + lockdown values, not IOKit — [F]

- Entitlement `fairplay-client` = `<integer>453076874</integer>` (= `0x1B01678A`) [F] — lockdownd's FairPlay
  client id handed to the FairPlay library context.
- Init strings: `create_cesm_context`, `FairPlayGetHWInfo failed: %ld`, `FairPlayInitContext failed: %ld`,
  plus media-dir path `/private/var/mobile/Media/iTunes_Control/iTunes` and state file
  `/var/mobile/Library/FairPlay/vdpf` [F].
- Legacy lockdown value keys (the hashed key table, `__cstring` ≈ VA `0x1000a4e00`): `FairPlayID`,
  `FairPlayGUID`, `FairPlayCertificate`, `FairPlayContextID`, `FairPlayRentalClockBias`,
  `DeviceCertificate`, `ActivationState`, `LastActivated` [F].
- Domain `com.apple.fairplay` with keys `RentalBagRequest`, `RentalBagResponse`, `RBRequestVersion`,
  `RentalCheckinAckRequest`, `RentalCheckinAckResponse` (+ `TimeIntervalSince1970`, `TimeZone`,
  `Uses24HourClock` neighbours) [F] — the rental-clock/DRM corner of lockdown; our guest should expose the
  domain and decline rental-bag crypto as documented.
- `retryFairplay` ("Could not find context in ark", "Context died") [F] — CESM context lifecycle errors.

### 2.3 Activation signalling (the App-Store-relevant subset) — [F]

MobileActivation.framework is linked (`MobileActivation.framework/MobileActivation` path string) and
lockdownd holds `com.apple.mobileactivationd.spi` + `com.apple.private.MobileActivation`; symbols
`_kMAActivationStateActivated`, `_kMAActivationStateFactoryActivated`, `_MAEGetActivationStateWithError`
[F]. Machine-facing strings/logs: `GetActivationState`, `ActivationStateAcknowledged`,
`ActivationRecord` (with `InvalidActivationRecord`/`MissingActivationRecord` lockdown error tokens),
`ActivationPrivateKey/Public­Key`, `DeviceCertificate` (presented inside `handle_start_session`'s
`EnableServiceSSL` pair: `DeviceCertificate`/`Invalid certificate.`), `FactoryActivated`, `LastActivated`,
`/AppleInternal/Lockdown/.hactivateoff`, `com.apple.mobile.lockdown.requestreactivation` [F].

The hactivation decision chain (fairplay-relevant because it picks lockdown-certtype):
`ShouldHactivate` ← `IODeviceTree:/baseband` (`class` property), `IODeviceTree:/product`, `hw.model`,
`lockdown-certtype`, `MachineHack` override (`iFPGA` faking, `iPod5,1`), log line
`has_telephony: %s, should_hactivate: %s` and `baseband_class: %d, cert_type %d` [F]. A baseband-less
guest evaluates the `no hactivation override detected` / non-telephony path [I].

Gating: `AllowUnactivatedService`, `USBOnlyService`, `DeveloperModeStatus`, brick-state lookup with
fallback "assuming unactivated", `Service '%@' is currently prohibited from running (device is not
activated).` [F]. Notification `com.apple.mobile.lockdown.requestreactivation` rides the existing
notification proxy [F].

**Guest lockdownd stubbing checklist (FairPlay/activation only):**

| Request/key | Serve as |
|---|---|
| `ActivationState` (+ `GetActivationState`) | a coherent kMA state (`FactoryActivated` or `Activated` per store identity); acknowledgement via `ActivationStateAcknowledged` |
| `DeviceCertificate`, `FairPlayCertificate` | the bridge's self-signed `OFP1` identity (marked software) — never faked Apple certs |
| `FairPlayID`, `FairPlayGUID`, `FairPlayContextID` | stable per-store values from the bridge identity [I] |
| `FairPlayRentalClockBias` + domain `com.apple.fairplay` (RentalBag*/RentalCheckinAck*) | epoch-derived bias; rental-bag crypto answered "not supported here" with logged status |
| `ShouldHactivate`/hactivate keys | non-telephony path; `IODeviceTree:/baseband` absent |
| `com.apple.mobile.lockdown.requestreactivation` | accept, log, no-op |
| `AllowUnactivatedService` gating | services open despite state, mirroring a FactoryActivated device |

Everything else activation-adjacent (pairing, escrow, AFC, file relay) is out of this bridge's scope.

---

## 3. Consequences for the bridge's provisional model

1. **Selector numbers 0–10 remain OneiOS's own** — neither binary embeds them statically (§1.3). The first
   staged boot's `oneios-fairplay: selector N from …` lines are the only ground truth; nothing here
   contradicts the shape (struct-method-only IOKit, small cached selector table on a connection object) but
   nothing pins the numbers either. Suggestion recorded in this file only (README owned by the other agent):
   when the boot log names fairplayd's real selectors, keep a per-class map here too.
2. **Add the `AvpFairPlayUserClient`/`TestIOKitUserClient` aliases** to the bridge's accepted open path —
   identityd is entitled for three spellings and forks on `kern.hv_vmm_present` (§1.2). Refusing the alias
   today risks killing its start on a virtualized-config boot.
3. **lockdownd must NOT be expected to open the bridge** — its FairPlay channel is in-process CESM + XPC to
   mobileactivationd + legacy lockdown value keys (§2.1–2.3). If lockdownd hangs waiting for the FairPlay
   channel, the missing pieces are the lockdown *values* and the mobileactivationd role, not an
   `IOServiceOpen`.
4. **Reopen-on-`0xE00002BD` is real client behaviour** (§2.1) — the bridge keeping clients healthy (never
   answering `0xE00002BD` on the happy path) matters because lockdownd-style wrappers treat it as
   reconnect-forever fuel.
5. The guest's fairplaydeviceidentityd stand-in must at minimum serve: device-tree/Gestalt identity reads
   (registry-backed), the UC identity surface, xpc activities it can schedule, and honest refusals for
   BAA/host-cert/attestation crypto (§1.4) — matching "Honest limits".

*End of evidence file. Companion: fairplay/README.md (owned by corefp-darwin stage-1 agent) — keep the two
consistent when remapping selectors.*
