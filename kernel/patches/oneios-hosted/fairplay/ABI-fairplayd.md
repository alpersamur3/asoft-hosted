# The IOKit user-client ABI fairplayd.H2 speaks (recovered statically)

Owner: corefp-darwin. Date: 2026-12-03. Subject: the shipped `fairplayd.H2`
binary (iOS 27.0.1 24A446 iPhone18,2 collection, `out/tmp-fairplay/fairplayd.H2`,
Mach-O 64-bit **arm64e**, 18.2 MB) — read with `llvm-objdump`/`strings` only;
nothing here is from a boot. Purpose: the evidence the `FairPlayIOKitUserClient`
remap consumes. **The binary is VM-obfuscated** (the same "computed tables"
family the real `com.apple.driver.FairPlayIOKit` kext uses, and warns about in
this folder's README): selector integers that are not spilled as immediates are
derived at runtime from two init-time words through `mul 0x5af17641`, `eor
#0x1f`, byte-table lookups and pointer adds (`text+0x2c88`-style idiom, verified
consistent across sampled functions). Static recovery therefore has hard
limits, stated per item below.

Marks: [F] fact from the binary/its fixups, [I] inferred from shapes, [U]
undetermined statically.

## 1. Method and how each claim is verified

1. **Imports.** `llvm-objdump --macho --chained-fixups fairplayd.H2` lists
   `dyld chained import addend[N]` entries in ordinal order; ordinal N is the
   import index (2026-12-03 snapshot: 180 imports). Extraction one-liner in the
   transcript (`imports2.txt`).
2. **Bind slots.** `__auth_got` (34 slots @ `0x101118038`), `__got` (7 @
   `0x101118148`), `__auth_ptr` (3 @ `0x101118180`) hold only 44 of the 180
   imports; each stored quadword encodes the bound import in its low 24 bits
   (`DYLD_CHAINED_PTR_ARM64E_USERLAND24` = `dyld_chained_ptr_arm64e_bind24` /
   `auth_bind24`: ordinal bits 0–23, next bits 51–61, bind bit 62, auth bit 63 —
   field positions from apple's `fixup-chains.h`, validated against LLVM's
   BinaryFormat/MachO.h and against 44 known GOT entries plus 208 decoded
   binds; `next` is in 8-byte units). The remaining binds sit **inside
   `__const`/`__data` chains** and were decoded with a chain-walker
   (`chains.txt`: 208 binds, every ordinal ≤ 179, 56272 rebases) — this is the
   step that recovers the IOKit import slots the plain GOT does not have.
3. **Callsite→import binding (the key).** Every `__auth_got`-style bound
   *authenticates* its pointer with a diversity value stored **in the bind
   entry itself** (`dv`); the code must supply the same value in `x17` for the
   `blraa x8, x17` / `braa x8, x17` to authenticate. Empirically `dv` is unique
   per bound slot in this binary (single exception found: six binds of the
   blocks import share `0x6ae1`; two xpc imports share `0x824c`), so
   **`x17` == callee**: cross-checks — `mach_msg` (`dv=0x4ac4`) matches a
   callsite independently decoded as `mach_msg(msg, MACH_SEND_MSG|MACH_RCV_MSG|
   trailer<<24, 0, 0x460, …)` by its option word `0x03000006`;
   `IOConnectCallStructMethod` (`dv=0x8ddd`) clusters exactly on the 6-arg
   struct-method shape below.
4. **Sites.** All 6296 indirect calls in `__text` were censused; the numbers
   below are counts of `mov x17, #<dv>` occurrences (a site = one `blraa`
   preceded within ~6 instructions by its `x17` load).

## 2. Service match: which class fairplayd matches

- The binary's plaintext contains **no** `com.apple.driver.FairPlayIOKit`
  service string outside the signed payload: all four occurrences of
  "FairPlayIOKit"/both user-client names live in `__LINKEDIT` (file offsets
  18,177,6xx — the entitlements/Info plist), i.e. the `IOServiceMatching`
  argument strings are runtime-decrypted [F for the placement].
- Embedded entitlement `com.apple.security.iokit-user-client-class` grants
  exactly **two** user-client classes [F]:
  - `com_apple_driver_FairPlayIOKitUserClient` → class
    **`com.apple.driver.FairPlayIOKitUserClient`** (the C-mangling of
    `com.apple.driver.FairPlayIOKit` + `UserClient`);
  - `AvpFairPlayUserClient` (plain class name; the AVP FairPlay user client).
  Together with `com.apple.private.FairPlayIOKitUserClient.access` [F], this
  is the strongest static evidence for **which user clients fairplayd opens**.
- `IOServiceMatching` itself is called **12 times** (`dv=0x3f34` sites), each
  passing a stack-resident (frame −0x78…−0x97, sp+0x97) class-name string —
  a dozen different service classes are probed, at least the FairPlay ones
  above; the other ten names are runtime-decrypted [U: the other names].
- Our bridge registered class `FairPlayIOKit` + UC `FairPlayIOKitUserClient`:
  the *matched* entity is a user-client-bearing service [I]. For the software
  bridge the actionable part: it must be **matchable/openable under the two
  names above** (registration consequences are the remap agent's call).

## 3. IOServiceOpen

Five call sites (`dv=0xb8cd`, unique) [F]. At two of them the type argument is
a spilled immediate **0** (`mov w2, #0x0` at `text+0x48bec` and
`text+0x1fd0c8`) [F]; the other three set `w2`/`w1` from computed values that
are not spilled [U]. Two of the five have `x1` pointing into the caller's
frame rather than a cached task port (possible `mach_task_self_` refresh or a
second open-form) — flagged, not resolved [U].

## 4. The user-client selector surface (`IOConnectCallStructMethod`)

`fairplayd.H2` imports **only** `IOConnectCallStructMethod` — no
`IOConnectCallScalarMethod`, no `Async*` variant, no
`IOConnectCallMethod` [F from the import table]. 209 call sites (`dv=0x8ddd`,
collision-free vs all other imports) [F].

### Selector numbers that are spilled immediates (confidence: high)

| Wire selector | Sites | Input struct | Output | Evidence (addr in `llvm-objdump -d` of fairplayd.H2) |
|---|---|---|---|---|
| **21 (0x15)** | 6 | 0x228 (552) bytes; input buffer == output buffer in 5 of 6 sites (`x2`/`x4` set from the same register, commonly frame+0x10) | out-size byref in `x5` (caller stack) | `100579088`, `1007859f8`, `100789dc0`, `1008637c8`, `1009b8280`, `100b53f48` — all `mov w1,#0x15; …; mov w3,#0x228; …; mov x17,#0x8ddd` |
| **22 (0x16)** | 1 | NULL input, size 0 (`mov x2,#0x0; mov x3,#0x0`) | buffer `sp+0x84`, length byref `sp+0x88` | `10026df80–10026df98` |
| **23 (0x17)** | 1 | NULL input, size 0 | buffer `sp+0x74`, length byref `sp+0x88` | `1003b1e40–1003b1e58` |
| **26 (0x1a)** | 2 | 0x10 (16) bytes (spilled at `1003e2910`), in/out share the buffer | &out-size at `sp` | `1003e2900–1003e2918`, `10002d2a8–10002d2bc` |

Semantic reading [I — shapes only, nothing Apple-side is claimed]: 21 is the
**workhorse structured operation** (552-byte in-place payload, most-repeated
selector); 22/23 are **status/property queries** (empty input, small outputs
fetched by reference); 26 is a **small control op** (16 bytes). One fairplayd
"operation" flows through a freshly-cleared 0x400-byte and 0x228-byte staging
buffers elsewhere — treat those as IPC staging, not selector payloads [I].

### Selector 100 — adid's provisioning call [F: a live boot, 2026-12-10]

A S24 Ultra boot whose App Store and Weather worked but whose Apple ID sign-in did
not (`Verification Failed. An unknown error occurred.`) logs `/usr/libexec/adid`
calling FairPlayIOKit selector **100** `(in=144 out=144)` at its `0x10000fd80`; the
bridge's `0xe00002c7` then made `ADIProvisioningEnd` fail `-43004`. 144 bytes is the
552-byte workhorse frame (§4, selector 21) with a 12+20+104+4+4 layout — the same
`IOConnectCallStructMethod` handler/sub-op + 20 header bytes + payload + payloadLen
+ status shape, at the size adid stages it — which is why the bridge answers it as a
provisioning op (the software identity in the payload), not a content key. From the
live boot, not from this static pass; the semantic assignment is ours [U] until the
boot log names it (`oneios-fairplay: selector 100 (provisioning (adid))`).

### Selectors that are runtime-computed [F: not statically readable]

The remaining ~199 struct-method sites compute `w1` from the module-state
idiom (`ldr w,[state]; sub/eor #0x1f; mul w,0x5af17641; table ldrb×2; eor;
add CONST; ldr x,[dispTable + idx*8]`). Recovering their numeric values needs a
replay of that init (the two seed words and the dispatch table are
run-populated; the idiom decoder is mechanical but the seed derivation is the
remaining work). **Do not assume they are small integers** — spilled values
elsewhere in the same functions include `0x03000006`, `0x7641`-class constants
(those specific ones are seed constants, not selectors [F-verified idiom], but
the computed-selector outputs are unconstrained).

### What this means for the provisional bridge selectors 0–10

- Neither confirms nor contradicts them *numerically*: none of the observed
  immediate selectors is in 0–10, but ~199 sites are unreadable statically, so
  a wire selector of 0–5/6–10 can neither be excluded nor asserted [F for the
  observable set; U beyond].
- What IS contradicted: any assumption that the full real ABI is small
  contiguous integers readable in code — the demo-of-record becomes the boot
  log (`oneios-fairplay: selector N from fairplayd`) as designed.
- Structurally useful for the remap: a large fraction of traffic is the
  552-byte in-place op (sel 21) plus NULL-input queries (22/23): a software
  bridge should implement **reusable in/out buffer semantics** (the same buffer
  handed as input and output) and **out-length-by-reference** on all struct
  selectors — both are visible even when numbers are not.
- FairPlay-DRM-vs-identity classification cannot be made per selector from
  statics alone [U]: the only semantic anchors in the binary are the DER cert
  chains ("Apple FairPlay AAA/…Certification Authority"), the FPDI/signing
  vocabulary previously catalogued in this README (the Android-client map),
  and the MIG/plainplist channels below. Keep the honest-limits refusal for
  anything that smells like content/license key exchange until a boot names it.

## 5. Other channels fairplayd.H2 uses (coexistence surface)

[F: import table + `dv` binding; counts = callsites]

| Channel | Evidence |
|---|---|
| Its own MIG subsystem | `mach_msg` imported with **17** sites (dv `0x4ac4` and GOT-slot `dv=0`); `NDR_record` + the five `mig_*` runtime imports; a 0x460-byte receive buffer at the decoded site. fairplayd answers launchd-originated Mach RPC besides IOKit [F imports; I for subsystem ownership]. |
| XPC services | `xpc_connection_create_mach_service` (4 sites), `xpc_dictionary_{create_empty,get_data,set_data,set_int64}`, `xpc_connection_send_message_with_reply_sync`, `xpc_dictionary_get_audit_token`, peer-code-signing requirement checks [F]. Names encrypted [U]; `com.apple.fairplayd.xpc` / `.serial` appear in the Info.plist [F]. |
| Bootstrap | `bootstrap_check_in` + `bootstrap_look_up` + `bootstrap_port` (two import entries) [F]. |
| Distributed notifications | `notify_post` / `notify_check` / `notify_register_check` / `notify_cancel`; the one plaintext local string is `com.apple.fairplayd.resync-fpkeybag` [F] — a keybag-resync notification our policy must tolerate. |
| CFMachPort receiver | `CFMachPortCreate/Invalidate/GetPort` + `CFFileDescriptor*` + `kevent`/`kqueue` [F]. |
| MobileGestalt | `MGCopyAnswer`, 5 sites [F]; queried keys runtime-decrypted [U] — relevant to any device-identity story but not to the bridge. |
| Entitlement checks | `SecTaskCreateWithAuditToken` / `SecTaskCopyValueForEntitlement` / `audit_token_to_au32` / `proc_pidpath` [F] — per-caller authorization on both its MIG and IOKit surfaces; a software bridge should record the caller it sees (the existing per-process log covers this). |
| AuthKit / profiles | `AKDevice` (`__auth_ptr` slot), `MCProfileConnection` [F]. |
| Storage | `open_dprotected_np`, `container_system_path_for_identifier` (its fpd store), ptrace (anti-debug sanity) [F]. |

## 6. Reproduction notes

Everything above re-derives from the binary alone (cwd `out/tmp-fairplay/`):

- `llvm-objdump -d fairplayd.H2` → the addresses cited are into `__text`
  (base `0x100000c40`).
- `llvm-objdump -s fairplayd.H2` + the chain-walk described in §1.2 reproduces
  `chains.txt` (208 binds; IOConnectCallStructMethod slot `0x101106c28`,
  IOServiceOpen `0x101108340`, IOServiceMatching `0x1011077b8`,
  IOServiceGetMatchingServices `0x101107d00`, IOIteratorNext `0x101108438`,
  IOObjectRelease `0x1011072f8`, IOMainPort `0x101107ca0`, mach_msg
  `0x1011071f8`, MGCopyAnswer `0x101108138` — all with the `dv` values in §3/§4).
- Discriminant table (dv → import): 203 distinct non-zero dv values; the ones
  cited for IOKit are collision-free.

Confidence legend reused from the repo: [F] binary fact, [I] inference, [U]
needs a boot.
