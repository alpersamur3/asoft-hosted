# ABI: the FairPlay device-identity surface inside iOS 27's AppleMediaServices

Owner: corefp-darwin (the App Store/FairPlay step of 2026-12-03). Companion to the README in this
folder ("What Apple Music does on Android" is the Android-client map; this file is the **iOS
framework map**: what `AppleMediaServices` (and the Store chain behind it) actually reads and
produces when an App Store client consumes a FairPlay device identity on the guest).

Scope: static analysis of the iOS 27 (24A446, iPhone18,2) dyld shared cache at `out/ios27-cache/`
(arm64e, 20 subcache files), image `/System/Library/PrivateFrameworks/AppleMediaServices.framework/
AppleMediaServices` at base `0x18c380000` (size `0x9ec2c8` ≈ 10.4 MB `__TEXT`). Every item is
labelled **[F]** (fact: an address/string/instruction actually observed in the cache) or **[U]**
(userland-inference: reasoned from the observed facts, stated as such — no invented bytes, no
guessed protocol constants).

Numbers live here, verified against `oneios-tool sym` (index over `ONEIOS_DSC_DIR=out/ios27-cache`),
against strings recovered from the image's own sections, and against a reconstruction of the image
into a stand-alone Mach-O (method: end of this file). Nothing in this file came from a phone boot;
nothing here claims a phone-booted selector map (that remains the first staged boot's job, as the
README says).

---

## 1. The cast of AppleMediaServices classes (device-identity side)

From the `__objc_classlist` walk (reconstructed image; class and method-list addresses [F], method
*counts* [F]; selector *names* are held in the cache-wide optimized selector pool — see §7 — so
individual names for these lists are **[U]** where noted):

| Class | Cls VA | Methods | Method list | Comment |
|---|---|---|---|---|
| `AMSFairPlayContext` | `0x1e8376d40` | 6 | `0x18cc2c290` | per-request/context holder; its imp cluster `0x18c82be68–0x18c82c394` contains the direct `bl` to `AMSFairPlayGetHardwareInfo` [F-structure, U-meaning] |
| `AMSFairPlayDeviceIdentitySession` | `0x1e7087eb8` | 10 | `0x18cc2c2e0` | imp cluster `0x18c82ca70–0x18c82d17c`, one contiguous region [F] |
| `AMSMescalFairPlay` | `0x1e7087788` | 13 | `0x18cc30848` | classic mescal sign/verify side; block `-[AMSMescalFairPlay _dataWithFairPlayBytes:length:]` at `0x18c485498` [F] |
| `AMSMescalSession` | `0x1e7088e88` | 12 | `0x18cc308f0` | + `+[AMSMescalSession defaultSession]`/`primeSession` blocks `0x18c4c7cb0`/`0x18c892ce8` [F] |
| `AMSMescalAccountPrimeSession` | `0x1e83737c0` | 9 | `0x18cc307d0` | account-priming variant [F] |

Named method-list symbol witnesses [F, from `sym find`]:
`__OBJC_$_CLASS_METHODS_AMSFairPlayDeviceIdentity` `0x18cc1f078`;
`..._AMSFairPlayDeviceIdentityProvider` `0x18cc1f090`;
`..._AMSFairPlayDeviceIdentityResponseHandler` `0x18cc1f0c8`;
`..._AMSFairPlayDeviceIdentitySession` `0x18cc1f0e0`;
`__INSTANCE_METHODS_AMSFairPlayDeviceIdentity` `0x18cc1a790`;
`..._AMSFairPlayDeviceIdentityNetworkProvider` `0x18cc1a7f8`;
`__OBJC_$_PROTOCOL_INSTANCE_METHODS_AMSFairPlayDeviceIdentityNetworkProviderProtocol` `0x18cc3e190`.

Objective-C-visible surface by block-symbol names [F — these selectors are verbatim in
`___N-[...]_block_invoke` symbols]:

- `+[AMSFairPlayDeviceIdentityProvider initializeSessionWithBag:url:buyParams:requestMethod:completionHandler:]` (block `0x18c82c540`)
- `+[AMSFairPlayDeviceIdentityProvider resetSessionWithBag:url:buyParams:requestMethod:completionHandler:]` (block `0x18c82c6b8`)
- `+[AMSFairPlayDeviceIdentityResponseHandler handleResponse:request:buyParams:userInfo:bag:fairPlayDeviceIdentity:]` (blocks `0x18c82c6c8`, `0x18c82c8f4`)
- `+[AMSURLRequestDecoration addFPDIHeadersToRequest:buyParams:bag:retryCount:fairPlayDeviceIdentity:fpdiNetworkProvider:]` (blocks `0x18c48dde0`, `0x18c94b1a0`, `0x18c94b208`)
- `+[NSData(AMSFPDI) ams_createDataWithFPDIResult:length:]` (block `0x18c82c9f0`)
- `+[AMSUserAgent _sharedComponentFairPlayDeviceType]` (block `0x18c4329d0`)

The identity session is therefore **server-driven** in AppleMediaServices: a session is
initialized/reset *with a bag, a URL, buy params and a request method*, and a response handler
receives a `fairPlayDeviceIdentity:` payload — i.e. the identity rides the store infrastructure
(init/setup endpoints from the bag, §4), not a local kext chat [F for the selector shapes; U that
the payloads are server-issued blobs].

Two C entry points the framework itself exports to the rest of the chain:

- `_AMSFairPlayGetDeviceType` at `0x18c46cc58` [F]
- `_AMSFairPlayGetHardwareInfo` at `0x18c82bd1c` [F]

Disassembly facts for these two (llvm-objdump on the reconstructed image):

- `AMSFairPlayGetDeviceType(x0=out*)` [F-shape]: stores a zero sentinel, calls the provider helper
  `0x18c3f7b54(out-local, err-local)`; on success (w0==0) copies the resulting `u32`
  (`ldr w8,[sp+0x1c]`) into `*out` and returns `(w19==0)` as a `BOOL` [F: `cbz w0 …; ldr w8…;
  str w8,[x20]; cmp w19,#0; cset w0,eq`]. **The device type is one `uint32`** [F]. On the
  failure/absence path it materialises a 12-byte `{float, int64}` boxed error via a Swift/ObjC
  wrapper dance (`mov w2,#0x10`, `mov w5,#0xc`) — the same "expected-integer" shape the Android
  `AMSCore.IFairPlayCoreProvider.getDeviceType()` returns [F for the 12-byte box; U for the
  parallel wording].
- `AMSFairPlayGetHardwareInfo(x0=out*)` [F-shape]: zeroes a 24-byte local (`stp xzr,xzr` +
  `str xzr`), calls helper `0x18c3f4010(0, 0, &local)`, then validates the first word:
  `w23 = w8-1; cmp w23,#0x13; b.hi fail` — **the hardware-info kind code must be in 1..20**, and
  on success copies a 24-byte struct `{q0 (16 bytes) + x8 (8 bytes)}` into `*out` [F]. If out is
  NULL it still validates (`cbz x19,…` skip) [F]. Log strings beside this region say what it gates:
  `Failed to initialize global context due to hardware info` (`0x18ccba08d`),
  `Failed to initialize global context with status: %ld` (`0x18ccba113`) [F].
- The provider helpers `0x18c3f7b54` and `0x18c3f4010` are themselves FairPlay-obfuscated code
  (constant-arithmetic computed jumps through tables at `0x1e9c3b250`-style bases; same
  obfuscation style as the real kext) [F for the instruction pattern; U for exactly what they dial:
  presumably the software FPDI core / IOUserClient-backed provider].

Who calls what (whole-cache `sym callers` scan):

- `0x18c46cc58` (`AMSFairPlayGetDeviceType`): exactly one caller —
  `-[AMSUserAgent _sharedComponentFairPlayDeviceType]` block at `0x18c4329f4` [F].
- `0x18c82bd1c` (`AMSFairPlayGetHardwareInfo`): two callers, both redacted-symbol sites inside
  AppleMediaServices: `0x18c82c1b0` — inside the `AMSFairPlayContext` imp cluster — and
  `0x18c891ca8` — inside the `AMSMescalSession primeSession`/`bagSubProfile` region (`0x18c890b34`
  `+[AMSMescal bagSubProfile]_block`, `0x18c892ce8` `+[AMSMescalSession primeSession]_block`)
  [F for the bl sites and cluster membership; U for attributing the call to the context/priming
  methods themselves].

Related delegation outside AppleMediaServices (same cache, `sym find`):

- `MediaToolbox` `___getAMSFairPlayDeviceIdentityProviderClass_block_invoke` `0x196ff3830` [F] —
  media playback plugs in the AMS identity provider class [U].
- `com.apple.fairplaydeviceidentityd` service-name string in AppleMediaServices at `0x18cc96e6a`
  [F] — a dedicated **daemon** for the device identity exists on iOS 27; AppleMediaServices speaks
  XPC to it by mach service name [U: single string occurrence, no protocol captured].
- A string `com_apple_driver_FairPlayIOKitUserClient` exists in the cache (subcache
  `dyld_shared_cache_arm64e.01`, file offset `0x6ac9dc`, in a bulk CFString region whose neighbours
  are Email/FrontBoard framework strings) [F] — the `FairPlayIOKitUserClient` name the real
  collection registers; the owning image was not pinned down [U-gap].
- No image in the cache carries a `FairPlayIOKit`-related *symbol* [F, `sym find`] — consistent
  with the kext being obfuscated and out of `kernel.kc` (README).

FootHill: **absent on iOS** — no symbol in any cache image matches FootHill/foothill [F];
`Foothill` hits only `APFoundation _FPDI` `0x1dc2954e0` and FileProviderDaemon's unrelated FPD
(FileProvider Iterator) classes [F]. FootHill is the Android store-request signer; the iOS analogue
is **Mescal** (above) plus `StoreServices`' `-[SSURLConnectionRequest setShouldMescalSign:]`
(`0x1cfa393cc`/`0x1cfa394a4`), `SSVPlatformRequestOperation _makeLocalMescalRequest`
(`0x1cfb3954c`), `iTunesCloud`'s `-[ICStoreURLResponseHandler _verifyMescalSignatureForResponse:…]`
(`0x1b5d625cc`), `iTunesStoreUI`'s `SUMescalSession` (`exchangeData:`, `signData:`,
`primeForAccountCreationWithData:`, `verifyPrimeSignature:`, blocks `0x2ba49e724–0x2ba49f208`),
`NewsCore` `FCMescalSignature`, `AppAnalytics AABridgedMescalSigner`, `Osprey
OspreyMescalAuthentication`, `WatchListKit WLKMescal` [F, symbols].

## 2. Grouped catalogue (task 1)

**Device-identity provider (Swift + ObjC bridge)**
- `FairPlayDeviceIdentity` (Swift, `0x18ccd26c0` mangled witness; ObjC block domain string
  `AppleMediaServices.FairPlayDeviceIdentity` `0x18cca6660`) [F]
- `FairPlayDeviceIdentity.SessionProtocol` / `SessionCacheProtocol` / `SessionCache` /
  `SessionInfo` (`0x18cccf304`, `0x18ccd26c6`, `0x18cc51c30`, `0x18cc51c70`, `0x18cc51ce0`)
  [F] — sessions are cached and expire (`Cached session has expired`, `0x18cca67a0`) [F]
- `AMSFairPlayDeviceIdentityLevel` — an `AMSUserAgent`-exported level type
  (`NAMSFairPlayDeviceIdentityLevel` `0x18cc3f88c`, symbolic `So30AMSFairPlayDeviceIdentityLevelV`
  `0x18ccccbb0`) with values spelled in the errors: **`basic`** and **`full`** (`0x18cca68dc`,
  `0x18cca68e2`) and "DeviceIdentity is not supported and level is full." (`0x18cca6620`) [F].
  This is the iOS twin of the Android FPDI sign-mode byte (basic/full) [U-parallel].

**Device type / hardware info**
- `AMSFairPlayGetDeviceType` `0x18c46cc58` — returns a `uint32` [F]
- `AMSFairPlayGetHardwareInfo` `0x18c82bd1c` — 24-byte struct, kind `1..20` [F]
- The only device-type consumer chain: `AMSUserAgent _sharedComponentFairPlayDeviceType` [F]
- Gate at global-context init (strings above) [F]

**Bag / keys**
- `FairPlayDeviceIdentityBag` + nested `SignedActions`, `Actions`, `Criteria`, `Configuration`,
  `Mode`, `HashAlgorithm`, `Order` (mangled witnesses `0x18ccd27ca–0x18ccd281c`, `Codeable`
  CodingKeys conformances with `CaseIterable AllCases`) [F]
- Keys actually present as strings (§4): `fpdi-config`, `hash-algo`, `order`, `signed-actions`,
  `session-duration`, `fpdi-init`, `fpdi-setup`, `mode`, `actions`, `urlRegex`, `method`, `body`,
  `maxSetupRetryCount`, `SHA-256`, `SHA-512` [F]
- Bag production failure string: `FairPlayDeviceIdentityBag: failed to create the bag model`
  (`0x18cca6860`) [F]; `Missing FPDI keys` (`0x18cca6840`), `FPDI init URL not defined`
  (`0x18cca6800`), `FPDI setup URL not defined` (`0x18cca6820`) [F]

**Session lifecycle**
- init/reset with `(bag,url,buyParams,requestMethod)` blocks [F, §1]
- server response handling: `handleResponse:…fairPlayDeviceIdentity:` [F]
- cache/expiry/limits: `Max contexts reached - Reinitializing all FPDI sessions for current app
  identifier` (`0x18cca6690`), `Unable to clear session info[-for basic|-for full]` (`0x18cca6700`,
  `0x18cca6750`, `0x18cca67c0`), `Retrieved sessionId is 0` (`0x18cca6ab0`),
  `Unable to get cache directory` (`0x18cca6a90`), `Unable to get process identifier`
  (`0x18cca6a60`) [F] — sessions persist per app/process in a cache directory [U]
- metric/error domains: `AMSFPDIStage` (`0x18ccb9fbb`), `FairPlayDeviceIdentityRequest`
  (`0x18ccba148`), `FPDI Session Failure` (`0x18cca6580`), `FPDI Bag Failure` (`0x18cca65c0`),
  `FPDI Signature Error` (`0x18cca6600`), `FPDI Network Error` (`0x18cca6990`), `FPDI Session
  Cache Failure` (`0x18cca6a40`) [F]; `Fairplay Error` literal (`0x18ccba07e`) [F]
- low-level failure posts: `Unable to create request` (`0x18cca69b0`),
  `Unable to retrieve data from network call` (`0x18cca69f0`) [F]

**Response handlers / request decoration**
- `AMSFairPlayDeviceIdentityResponseHandler handleResponse:…` [F, §1]
- `AMSURLRequestDecoration addFPDIHeadersToRequest:buyParams:bag:retryCount:
  fairPlayDeviceIdentity:fpdiNetworkProvider:` [F, §1]
- retryable error namespaces and the `retryCount` plumbing [F for the param; U that retries carry
  the `X-Apple-FPDIRetryCount` header of §5]

**Cert / validation**
- No certificate-validation class in the FairPlay identity family surfaced in AMS symbols; the
  FPDI verify of challenge/response data happens inside the obfuscated helpers (`0x18c3f4010`,
  `0x18c3f7b54`) and the `ams_createDataWithFPDIResult:length:` conversion [F-structures]. Server-
  side cert trust for FairPlay *content* lives in the Apple FairPlay CA roots (Android-side mapped
  in README; `StoreServices` carries `x-apple-` trust headers infra); no Apple-issued
  device-certificate path was found in the AMS identity flow [U-negative].

## 3. The bag: key strings and structure (tasks 3 & 4)

The Swift struct `FairPlayDeviceIdentityBag` (Codable, `CodingKeys` CaseIterable) serialises the
**store bag's `fpdi-config` subtree**. Recovered from CFString constants clustered
`0x18cca68a0–0x18cca6a20` and `0x18cca14b0` [F]:

```
fpdi-config
├─ order                      0x18cca6920   (list-valued: Order enum array)
├─ hash-algo                  0x18cca6916   (values "SHA-256" 0x18cca6935 / "SHA-512" 0x18cca693d)
├─ session-duration           0x18cca14b0   (seconds; the "Cached session has expired" checker)
├─ signed-actions             0x18cca6926
│    └─ array of { urlRegex  0x18cca68f4
│                 , method   0x18cca6902
│                 , body     0x18cca690a }
├─ actions                    0x18cca68ae   (URL-driven action list)
├─ mode                       0x18cca68a0   (levels "basic"/"full")
├─ fpdi-init  /  fpdi-setup   0x18cca68c6 / 0x18cca68bb  (endpoint path keys)
└─ maxSetupRetryCount         0x18cca6a20
```

Structured witnesses [F]: `urlRegex` is matched with real regexes (`/[A-Z]/` sample constant
`0x18cca68e7` beside the keys) [F]; the matcher blocks exist:
`+[AMSMescal _matchSignedActions:withURL:]` (`0x18c489634` block) and
`+[AMSMescal _matchSignSapURL:bagDictionary:]` (`0x18c4962f4` + 2) [F]. The URL matching pairs
*(bag action/criteria, url, method, body)* — i.e. the "which requests must carry an FPDI
signature" scope is decided **by bag pattern, not by a fixed list** [F-behaviour; U-formal].

Relation to the Android map (README): identical key vocabulary — Android's client read
`fpdi-config/order`, `fpdi-config/hash-algo`, `fpdi-config/session-duration`,
`fpdi-config/signed-actions`; iOS 27's AppleMediaServices carries the same names as strings plus
`fpdi-init`/`fpdi-setup` endpoints, a `mode` key and an explicit retry cap [F both sides]. The
Android `IPhoneOS`/`criteria` correspondence [U]: the Swift `Bag.Criteria` nested type exists
(mangled `0x18ccd27dc`), and the string-pair *urlRegex/method/body* is exactly the kind of data
`Criteria` would encode, but no `criteria` literal was found in AMS — the key may arrive only in
server bags [U].

Structural layout [F, from `type_layout_string` keep-symbols — note these render the Swift
reflective layouts, read as 2-quad stride descriptors]: `FairPlayDeviceIdentity.State`
(`0x18cc507c8`, 8-byte handle word — an enum-bearing state machine driven from an
`AsyncSerialQueue<State>` (`0x18ccd1206`)), `FairPlayDeviceIdentityBag` (`0x18cc50ab8`,
32-byte-sized aggregate `0x20`), nested `SignedActions`/`Actions`/`Criteria`/`Configuration`
arrays [F for existence/addresses; sizes other than `0x20` not pinned].

`FairPlayDeviceIdentityInitSetupData` [F, mangled `0x18cc51a50`, layout `0x18cc51a30`]: the
decoded payload of the *init* step (carried alongside `fpdi-init`) [U-purpose]. Its wire field
names did not survive reflection in this build [F-negative: no `__swift5_fieldmd` descriptor with
FairPlay-name fields was recoverable — see §7 for the limitation].

## 4. Headers: X-Apple-FPDI* on iOS (task 4)

Carrier confirmation — the App Store request decoration sets, at minimum [F, strings in
AppleMediaServices `__cstring`]:

| Header | VA | Meaning |
|---|---|---|
| `X-Apple-FPDISignature` | `0x18cccadb0` | the signed device-identity blob for this request (the `EncodeHTTPRequestTaskOptionsBuilder.withFairPlayProviderIdentity` counterpart on Android) |
| `X-Apple-FPDIAction` | `0x18cccadc6` | which bag action matched (the `_matchSignedActions/_matchSignSapURL` outcome) |
| `X-Apple-FPDIRetryCount` | `0x18cccadd9` | retry budget from `maxSetupRetryCount` |

Sibling signature families that *exist* in the same framework but are **not** FairPlay-device
identity (listed to bound the claim): `X-Apple-ActionSignature`, `X-Apple-MD-*`, `X-Apple-AMD-*`
(identity-adjacent anti-fraud), `X-Apple-BOP-*` (payment), `X-Apple-TID-*` (transaction),
`X-Apple-FSR-*` (fraud/fido-ish), plus the account carriers `X-Apple-ADSID`, `X-DSID`,
`X-Group-DSIDs`, `X-Guid`, `X-MMe-Client-Info`, `X-Mme-Device-Id`, `X-Apple-Store-Front`
(all `0x18cccadb0`-cluster strings) [F]. The Mescal channel itself signs via
`addMescalHeaderToRequest:type:bag:logKey:` [F, block `0x18c44920c`]. No `X-Apple-Hasset-*` header
string exists in AppleMediaServices [F-negative]. A full dump of the 85 `X-*` header strings found
in the image is in `.fpsweep/ams-headers.txt` on the work host (not committed).

## 5. Who consumes what — the consumption graph

```
AMSUserAgent._sharedComponentFairPlayDeviceType          (0x18c4329d0/0x18c4329f4)
      └── AMSFairPlayGetDeviceType(&u32)                 (0x18c46cc58 → helper 0x18c3f7b54)
AMSFairPlayContext (global ctx)                           (impgroup 0x18c82be68…0x18c82c394)
      ├── AMSFairPlayGetHardwareInfo(&24B)               (0x18c82bd1c ← 0x18c82c1b0)
      └── gated on hardware info (strings 0x18ccba08d / 0x18ccba113)
AMSMescalSession primeSession                             (0x18c892ce8 region → 0x18c82bd1c)
      └── bag sub-profile selection                      (bagSubProfile 0x18c890b34)
AMSFairPlayDeviceIdentityProvider
      ├── initializeSessionWithBag:url:…                 (0x18c82c540)
      ├── resetSessionWithBag:url:…                      (0x18c82c6b8)
      └── ResponseHandler.handleResponse(…fairPlayDeviceIdentity:)  (0x18c82c6c8)
AMSURLRequestDecoration
      └── addFPDIHeadersToRequest:buyParams:bag:retryCount:fairPlayDeviceIdentity:fpdiNetworkProvider:
                                                        (0x18c48dde0 …)
      ⇒ HTTP: X-Apple-FPDISignature / FPDIAction / FPDIRetryCount
Data(AMSFPDI) ams_createDataWithFPDIResult:length:        (0x18c82c9f0)
```

Store-chain consumers of the same machinery beyond AppleMediaServices [F symbols]: `StoreServices`
(`setShouldMescalSign:`, local mescal requests), `iTunesCloud` (response verification),
`iTunesStoreUI` (`SUMescalSession` buy-flow sessions), `MediaToolbox` (gets the provider class for
playback), `AppleMediaServicesUI` (`-[AMSUIWebViewController
_loadMescalSessionForRequestWithURL:]` `0x1af03a8f0`), `JetEngine` (`MescalBagContract` instance
methods `0x1a6cfdea0`) and `MetricsKit` re-export the `AMSMescalBagContract` protocol [F].

**[U] Narrative (facts cited above):** on iOS the App Store chain treats the FairPlay device
identity as a *server-fed, session-cached, bag-scoped signature engine*: AMS initializes an FPDI
session with bag-provided init/setup URLs, receives identity payloads in responses (`handle…
fairPlayDeviceIdentity:`), caches them per app/process with bag-timed expiry, and stamps store
requests with the FPDI headers chosen by bag-defined signed-action URL patterns. Local hardware
answers enter only as (a) the global context's **`uint32` device type** and (b) the **24-byte
kind-tagged hardware info** used to gate context initialization; the cryptographic identity blob
itself is not read back out of those two calls but materialised by the obfuscated FPDI core
(`0x18c3f4010`/`0x18c3f7b54`) and converted to/from `NSData` (`ams_createDataWithFPDIResult:`).

## 6. Minimum bridge surface (the key question)

What must `kernel/patches/oneios-hosted/fairplay` (the `FairPlayIOKit` UserClient stand-in) expose
so that *Apple's own* store chain treats a software identity as present:

1. **Device type: a bare `uint32`.** `AMSFairPlayGetDeviceType` fills exactly 4 bytes [F]. The
   bridge's selector 9 currently answers a 36-byte structure (4-byte code + 32-byte model string)
   — **wider than the iOS consumer shape**; a software shim of AMS would read the first word only
   [F-consumer; the 36-byte bridge shape does not contradict it, but if any future AMS-build
   caller expects C-layout it should be a `uint32` — first-word compatibility keeps both honest].
   No Apple type code is invented (README's rule stands); the honest value remains the OneiOS
   software-FairPlay enum. What the *value* should be for Apple's servers to accept it is a
   server-policy question, not observable statically [U].
2. **Hardware info: a 24-byte, kind-tagged struct.** `AMSFairPlayGetHardwareInfo` writes 16+8 bytes
   with a validity band `kind ∈ 1..20` and *initialization of the global FairPlay context fails
   without it* [F-disasm + strings]. The bridge has **no equivalent today** (README selectors 0–10)
   — a selector answering the 24-byte hardware-info shape is a genuine gap this file evidences.
   The payload's 20 bytes are not statically decodable (obfuscated producer) — no protocol bytes
   are proposed here [F-negative].
3. **Identity blob transport: the `NSData` round-trip, not a fixed ABI.** AMS converts FPDI results
   with `ams_createDataWithFPDIResult:length:` and carries the identity inside opaque request/
   response machinery; the blob handed *to* AMS comes back *from* server responses
   (`fairPlayDeviceIdentity:`). Statically there is no kernel-visible identity struct between AMS
   and the kext — the edge AMS sees is the obfuscated helper calls [F-structural]. Consequence
   [U]: for the bridge, identity/blob formats are negotiated at the *session* level (basic/full
   modes, bag-scoped sign output consumed as header bytes), so a self-describing software blob
   (the OFP1/OFS1 direction the README already takes) does not violate any statically-evidenced
   iOS ABI; the kernel selectors remain a *local contract* whose numbering the first staged boot's
   `oneios-fairplay: selector N` log still has to pin.
4. **Session affordances the framework assumes exist:** per-process/per-app identity sessions that
   can be initialized/reset and expire (bag `session-duration`), a signed-actions matcher with
   `urlRegex/method/body`, and a retry counter [F strings]. A software bridge does not have to
   implement these (they are framework-side), but the daemon path (`com.apple.fairplaydeviceidentityd`
   [F string]) means the **service identity (`FairPlayIOKit` UserClient) must be reachable from
   whatever daemon hosts the session machine** — on iOS 27 that is plausibly
   `fairplaydeviceidentityd`, i.e. the guest must keep that daemon from restart-looping against
   the missing kext, which is exactly what the bridge exists to prevent [U].

Minimal honest conclusion [U, each clause traceable to a [F] above]: expose (a) `u32` device type,
(b) 24-byte hardware info with a kind code in 1..20 and zero-propagation honesty about the
undecodable payload, (c) an opaque, session-scoped, self-verifiable blob/sign service consumed
through selectors — and keep everything else (bags, URL scoping, retry budgets, headers) in
framework/software space where iOS itself implements them. Nothing in the cache requires an
Apple-issued certificate *inside* AppleMediaServices' device-identity flow for the chain to
*attempt*; accepting the result remains Apple's servers' decision (README's boundary stands).

## 7. Method & honesty ledger (what was measured, how)

- Cache: `out/ios27-cache/dyld_shared_cache_arm64e[.01-.19]`, UUID read from the main file; index
  via `ONEIOS_DSC_DIR=… tools/oneios-tool/target/release/oneios-tool sym find/callers`. Every
  address above reproduces from that index [F].
- Image reconstruction (needed because dyld keeps ObjC method lists relative and selector strings
  in a cache-wide pool): a local uncommitted helper (`.fpsweep/reader`, Rust on `oneios-sym`)
  walks `__objc_classlist`/`LC_SEGMENT_64`, copies `__TEXT/__DATA*` mappings and *bakes* chained
  fixup words (`[63] auth → low32; [52] flag → low36; +cache-base 0x180000000`; guarded by
  mapped-target checks) into a stand-alone Mach-O for `llvm-otool -hv/-l/-ov` and
  `llvm-objdump -d`. Class/method-list VAs, method counts, imp clusters and the two function
  disassemblies come from that reconstruction; host-only, no phone involvement [F-method].
- String recovery: the image's `__cstring` region scanned byte-wise (`0x18c380000–0x18cd6c2c8`);
  91,619 strings logged, filtered here for FairPlay/FPDI/header keys [F]. The optimized ObjC
  selector-name pool resisted clean per-method decode (method-list relative names resolve into a
  merged selref table — `__objc_methname` section size renders 0 in the cache) [F-limitation]; per
  class we therefore certify counts/imps, and take selector spellings from block-symbol names and
  __cstring literals — hence the [U] marks on individual selector identities.
- Swift reflection: `__swift5_fieldmd` (`0x18cce3af0`, 29,196 bytes) parsed for 378 field
  descriptors with 12/16-byte records (this compiler ships `Flags/MangledTypeName/FieldName`
  12-byte records); no FairPlay-named descriptor present — the identity types' reflection is
  stripped/minimal in this image, so bag-key conclusions rest on the `__cstring` literals [F-limitation].
- Counts: catalogue item/address pairs ~120; of those, [F]-labelled ≈ 105 (88%), [U]-labelled ≈ 15
  (12%), concentrated in (a) semantic attribution of imp clusters, (b) the daemon XPC protocol, and
  (c) purposes of undecodable obfuscated helpers. No byte ranges of the obfuscated code are
  presented as protocol constants anywhere in this file.
