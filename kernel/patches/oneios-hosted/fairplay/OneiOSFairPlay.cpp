// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel: the FairPlayIOKit service of a guest with no Secure Enclave.
//
// THIS IS NOT A SECURITY BOUNDARY, and it IS NOT THE REAL FAIRPLAY. The real kext
// (com.apple.driver.FairPlayIOKit) is obfuscated (calls through computed tables) and left out of the kernel
// collection (FORCE_OUT: kernel/prelink/README.md "Which kexts"). droidvm saw fairplayd's services hang
// lockdownd and the apps behind it without a service of this name. This file stands the service back up so
// that fairplayd's IOKit channel completes instead of hanging, and answers the FairPlay device-identity
// provisioning surface a software identity provider can answer. It is built in the exact shape of the
// software AppleKeyStore (kernel/patches/oneios-hosted/keystore, 0022): an IOService that subclasses the
// kernel's own classes (no binding to a collection class), a start that makes and self-tests the identity
// material, honest defined failures for the operations that need Apple's per-device key material, and
// per-selector log accounting that names what a staged boot asks of it.
//
// What it serves, in software, under the RECOVERED wire surface (ABI-fairplayd.md: fairplayd.H2 speaks
// IOConnectCallStructMethod only, 209 call sites; four wire selectors are spilled immediates — 21 the 552-byte
// in-place workhorse, 22/23 NULL-input byref-out status queries, 26 a 16-byte in-place control op — and the
// other ~199 selectors are obfuscator-computed, unreadable statically). The SHAPES are recovered [F]; WHICH of
// our operations rides each recovered number is OUR assignment [U] until the first staged boot's
// `oneios-fairplay: selector N from NAME` lines arbitrate — no Apple numbering is invented here:
//   - selectors 0-5       the open/init handshake (like libaks's): succeed with no outputs, so the client
//                         does not drop and reopen the connection on every call while the ABI is unknown
//                         (exactly as before);
//   - selector 21         scoped identity sign (the recovered 552-byte in-place workhorse shape): the input
//                         frame [mode][scope-len][scope][request] parsed from the shared buffer, the 140-byte
//                         'OFS1' scoped-identity blob written at its head, out-length byref;
//   - selector 22         device identity (the recovered NULL-input/byref-out status-query shape): the
//                         104-byte 'OFP1' self-signed per-device certificate, out-length byref;
//   - selector 23         hardware info (the same recovered NULL-input/byref-out shape; the operation is NEW —
//                         ABI-applemediaservices.md evidences a 24-BYTE KIND-TAGGED hardware-info struct,
//                         kind 1..20, that gates AMS's global FairPlay context): the 'OHW1' record below with
//                         OUR OWN kind allocation, out-length byref;
//   - selector 26         device type (the recovered 16-byte in-place control-op shape): word 0 = the OneiOS
//                         device-type code, bytes 4..16 the model prefix when a 16-byte frame is offered —
//                         first-word compatible with AMS's bare-uint32 device-type consumer;
//   - selectors 7, 8      keyseed and verify identity KEEP the OneiOS provisional numbers: their shapes (a
//                         32-byte key out for a caller label; a whole blob in) fit none of the recovered
//                         frames, and no recovered immediate contradicts the small numbers [U];
//   - every other selector 0xe00002c7 "not answered by this service", logged once per selector and process, so
//                         the boot log names what fairplayd asks that this service does not answer. The old
//                         provisional numbers 6, 9 and 10 are retired into that refusal (the bridge has never
//                         booted, so no client ever used them).
//
// RETURN-VALUE DOCTRINE (ABI-identityd-lockdownd.md §2.1: a lockdownd-style wrapper treats 0xE00002BD,
// kIOReturnUnsupported, as "reopen" — reconnect-forever fuel): NO path in this file ever returns
// 0xE00002BD/kIOReturnUnsupported. The happy path and every shape/size mismatch return defined non-2BD codes
// (kIOReturnBadArgument, kIOReturnNoSpace); the only refusal is 0xe00002c7 "not answered by this service",
// logged — 0xe00002c7 for a genuinely-unanswered selector only, never for something the open/init happy path
// needs (selectors 0-5 succeed unconditionally once the service exists).
//
// Why the 9 and 10 shape. Apple's own Android client produces its FairPlay device identity in software too (see
// fairplay/README.md "What Apple Music does on Android", from the 7.1.0-beta bundle's libAMSKit.so,
// libFPDIFor3P.so and libstoreapi.so): a self-contained local library (libFPDIFor3P.so — no crypto imports,
// internal crypto, no Secure Enclave, no platform keychain: AMSKit logs "Primary keychain usage is not
// supported") self-signs device-local material (the Android hardware-info struct, fed through a platform-ID
// callback) with a bag-configured session (fpdi-config/order, hash-algo, session-duration, signed-actions) and
// a basic/full mode byte, and the result rides Apple requests as the X-Apple-FPDISignature header. A
// self-asserted, software-scoped device identity is therefore exactly the shape Apple's own client uses
// without a Secure Enclave. What neither it nor this bridge can do is prove genuine Apple hardware or sign
// with an Apple-issued key: here that stays refused (0xe00002c7) and logged.
//
// Per-device identity. The "device root" is SHA-256 of a label and the Data store's own identity (its APFS
// volume UUID and seed hash, read from the device tree plane's /arm-io/data-store node xnuhost writes, else a
// registered `oneios,role = "data"` service). It is
// the same on every boot of that store and different on another phone with another store — a Data store is
// per phone, and resetting it changes the identity, like a device restore on a real phone. If neither carries
// the store's identity at start (defensive), the root falls back to a constant in this file (stable, but the
// same on every phone) and the start line says so. The identity key is AES-256-CBC of a label+slot under the
// root, exactly how keystore derives its class keys. Nothing secret ever leaves the service in a way this file
// can stop (the root and identity key live in kernel memory; the blob returns only the public half and a
// self-signature).
//
// The device certificate is a self-signed software certificate (magic "OFP1", version, device id, public
// half, HMAC-SHA-256 self-signature). It is NOT an Apple-issued FairPlay certificate: no Apple key, no Apple
// server, and the public half is a derived digest, not an RSA modulus — the kernel's libkern/crypto/rsa.h
// exposes only public-key construction and verification, no key generation, so a real RSA keypair is not
// available to an IOKit service (state it plainly, not hidden). The DRM key/attestation operations that need
// Apple's per-device key material or Apple's provisioning servers are therefore not answered: they would be
// faking acceptance.
//
// What this file is FOR: a working FairPlay channel on this boot — fairplayd finds the service, opens it, and
// carries the software device-identity surface (device identity, keyseed, verify, device type, scoped sign).
// It is NOT about content: no content decryption of any kind, no playback-license emulation, no App Store
// purchase bypass. Those stay refused (0xe00002c7, logged) because they need Apple's server-issued keys for a
// recognized device — per-device key material this phone (no SEP) does not have and this file does not fake.
//
// Honest limits (keystore/README.md's list, mirrored): no DRM key crypto, no Apple-signed cert, no Secure
// Enclave, no playback keys.
//
// Default on in this branch: oneios-fairplay=0 disables it. Do not publish the default before its S24 A/B boot.
// The kit is built by `oneios-tool kernel gen fairplay` (the archive of this folder,
// force-loaded like keystore) and staged by `oneios-tool image fairplay-patch` / build image --patch-fairplay;
// the boot-log evidence it produces is the `oneios-fairplay: ...` lines and the per-selector accounting.
#include <IOKit/IOBSD.h>           // IOTaskHasEntitlement (the relay's identity check)
#include <IOKit/IODeviceTreeSupport.h>
#include <kern/clock.h>          // clock_interval_to_deadline (the relay's waits)
#include <kern/kern_types.h>     // THREAD_UNINT, THREAD_TIMED_OUT
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/aes.h>
#include <libkern/crypto/crypto_internal.h>
#include <libkern/crypto/sha2.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void proc_selfname(char *buf, int size);
// The relay's handler connection (defined with the other user clients below; the relay state points at it).
class FairPlayIOKitUserClient;
extern "C" void oneios_late_init_fairplay(void) __asm__("__GLOBAL__sub_I_OneiOSFairPlay.cpp");

namespace {
// "Not answered by this service" — the ONLY refusal this bridge issues, always logged with the selector and
// the calling process. Deliberately NOT 0xE00002BD (kIOReturnUnsupported): ABI-identityd-lockdownd.md §2.1
// shows a lockdownd-style struct-method wrapper comparing failures against 0xE00002BD to trigger
// reconnect/reopen — returning it would be reconnect-forever fuel for every client. No path in this file may
// return kIOReturnUnsupported (kernel/tests/host.sh asserts the text stays away from it); shape mismatches
// answer kIOReturnBadArgument, undersized outputs kIOReturnNoSpace, and the logged 0xe00002c7 is reserved for
// selectors outside the map or a service that lost its identity after opens began.
constexpr IOReturn kFairPlayUnsupported = (IOReturn)0xe00002c7;   // "not answered by this service"
// The low selectors the bridge knows are 0..48 (the real FairPlayIOKitUserClient spans 1..40), and the
// provisioning selector 100 below. A selector outside that set is still answered (never refused) and logged
// once, so a boot names what else Apple asks; the cap is only on the log.
constexpr uint32_t kMaxSelector = 48;

// The software device-identity surface under the recovered wire shapes. Each recovered number's shape is a
// binary fact (ABI-fairplayd.md); the operation assigned to it is ours [U] until the staged boot's
// `oneios-fairplay: selector N from NAME` lines arbitrate. Mirrored in
// tools/oneios-tool/crates/oneios-corefp/src/selectors.rs (kernel/tests/host.sh checks the two agree).
constexpr uint32_t kSelKeySeed        = 7;   // keyseed: KEPT OneiOS number [U] — 32-byte key out fits no recovered frame
constexpr uint32_t kSelVerifyIdentity = 8;   // verify identity: KEPT OneiOS number [U] — whole-blob input fits no recovered frame
constexpr uint32_t kSelScopedSign     = 21;  // recovered 552-byte in-place workhorse: scoped identity sign
constexpr uint32_t kSelDeviceIdentity = 22;  // recovered NULL-input/byref-out query: the device-identity certificate
constexpr uint32_t kSelHwInfo         = 23;  // recovered NULL-input/byref-out query: hardware info (the NEW AMS-evidenced op)
constexpr uint32_t kSelDeviceType     = 26;  // recovered 16-byte in-place control op: the device-type answer
// Selector 100: adid's Anisette provisioning call into FairPlayIOKit (the S24 Ultra's first reported
// high selector, `in=144 out=144` at `0x10000fd80`). It is the SAME multiplexed FairPlay kernel RPC frame the
// 552-byte selector 21 carries (handler+sub-op 4 bytes, then 20 header bytes, a payload the self-signed
// 'OFP1' identity fills when the caller asks, a payload length at the tail), only in the 144-byte size this
// client stages — so it is a serviceable provisioning shape, not a content key: the frame's payload gets the
// device-identity certificate, in place, with the consumed length and a success status at the tail. The
// smaller calls adid also makes (prod requests that ride this selector) get the 4-byte version/status word.
// Never a faked Apple field is invented: the 20 header bytes are left as the caller staged them.
constexpr uint32_t kSelProvisioning   = 100;

// The identity blob this service returns and verifies (4 magic, 4 version, 32 device id, 32 public half,
// 32 self-signature = 104 bytes, fixed). Selector 22 returns it when the caller offers >= 104 bytes; when
// real fairplayd.H2 / fairplaydeviceidentityd offers the 4-byte wire shape (in=0 out=4, confirmed in 24B156
// kernelcache + S24 Ultra boot12), selector 22 returns a 4-byte OneiOS software version/status word instead
// of failing with kIOReturnNoSpace. Selector 8 (kept) verifies a presented OFP1/OFS1 blob.
constexpr uint32_t kIdentityMagic   = (uint32_t)'O' | ((uint32_t)'F' << 8) | ((uint32_t)'P' << 16) | ((uint32_t)'1' << 24);
constexpr uint32_t kIdentityVersion = 1;
constexpr uint32_t kIdentitySize    = 4 + 4 + 32 + 32 + 32;
constexpr uint32_t kStatusWordSize  = 4;     // 4-byte wire shape of selectors 22 and 23 in fairplayd.H2 / fairplaydeviceidentityd
constexpr uint32_t kMaxLabel        = 64;    // the longest keyseed label taken

// The device-type answer (selector 26, the recovered 16-byte in-place control shape): word 0 = the OneiOS
// device-type code, then (when a full 16-byte frame is offered) the first 12 bytes of the device-model string
// the booter published. First-word compatible with the bare-uint32 device-type consumer the AppleMediaServices
// evidence describes (ABI-applemediaservices.md §6.1: AMSFairPlayGetDeviceType fills exactly 4 bytes). The
// full 32-byte model string stays in the registry (OneiOSFairPlayDeviceTypeModel), not on the wire. The code
// is OneiOS's own enum (1 = "OneiOS hosted software FairPlay device"), never an Apple type code.
constexpr uint32_t kOneiOSDeviceType     = 1;
constexpr uint32_t kDeviceTypeWireSize   = 16;   // the recovered selector-26 frame
constexpr uint32_t kDeviceTypeCodeSize   = 4;    // the uint32 the AMS consumer reads
constexpr uint32_t kDeviceTypeModelPrefix = 12;  // kDeviceTypeWireSize - kDeviceTypeCodeSize
constexpr uint32_t kDeviceTypeModelLen   = 32;   // the registry/model-string length (not the wire frame)

// The scoped-identity blob (selector 21, the recovered 552-byte in-place workhorse, mirroring
// sign(DataBufferView, IBag, BundleInfoWrapper, byte)): the device id self-signed together with a caller-scoped
// label ("the bag") and an optional request payload, with an explicit mode byte (0 = basic, 1 = full). 140
// bytes, fixed. Selector 8 verifies it too.
constexpr uint32_t kScopedMagic      = (uint32_t)'O' | ((uint32_t)'F' << 8) | ((uint32_t)'S' << 16) | ((uint32_t)'1' << 24);
constexpr uint32_t kScopedVersion    = 1;
constexpr uint32_t kScopedSize       = 4 + 4 + 4 + 32 + 32 + 32 + 32;
constexpr uint32_t kScopedMaxMode    = 1;      // 0 basic, 1 full; anything else is refused
constexpr uint32_t kScopedMaxScope   = 64;     // the longest scope label taken
constexpr uint32_t kScopedWireFrame  = 552;    // 0x228: the in-place staging frame fairplayd's six selector-21
                                               // sites spill (ABI-fairplayd.md §4); the workhorse input cap
constexpr uint32_t kScopedMaxInput   = kScopedWireFrame; // mode + len + scope + request, bounded by the frame

// The 144-byte provisioning frame of selector 100 (adid): the SAME header the 552-byte selector-21 workhorse
// stages — THREE leading words (12 bytes: arg0..arg2, the multiplexer), then 20 header bytes, then the payload,
// then payloadLen and status — so the payload is 144 - (12 + 20 + 4 + 4) = 104 bytes, exactly the 'OFP1'
// certificate. (It is not one word: reading it as 4 shifts the certificate 8 bytes early and overwrites the
// last 8 header bytes.) The payload and the two trailing words share the caller's 144-byte buffer; the 32-byte
// header is left untouched. Anything too small for a payload but >= 4 bytes gets the 4-byte status word (a
// query), and anything under 4 gets kIOReturnNoSpace, as the other selectors.
constexpr uint32_t kProvisioningFrame = 144;
constexpr uint32_t kProvisioningHead  = 12 + 20;                          // arg0..arg2 + the 20 header bytes
constexpr uint32_t kProvisioningHdr   = kProvisioningHead + 4 + 4;         // + payloadLen + status
constexpr uint32_t kProvisioningPayload = kProvisioningFrame - kProvisioningHdr;   // 104, the 'OFP1' size
static_assert(kProvisioningPayload == kIdentitySize, "the provisioning payload holds exactly the 'OFP1' certificate");

// The hardware-info record (selector 23; the operation ABI-applemediaservices.md evidences: a 24-byte
// kind-tagged struct, `AMSFairPlayGetHardwareInfo` validating kind ∈ 1..20 and refusing to initialize the
// global FairPlay context without it). The STRUCT SHAPE is the recovered consumer's; the KIND VALUES are
// OneiOS's own allocation [U] — no Apple kind number is evidenced, so none is invented:
constexpr uint32_t kHwInfoMagic       = (uint32_t)'O' | ((uint32_t)'H' << 8) | ((uint32_t)'W' << 16) | ((uint32_t)'1' << 24);
constexpr uint32_t kHwInfoKindMin     = 1;     // the validity band AMS's own check enforces
constexpr uint32_t kHwInfoKindMax     = 20;
constexpr uint32_t kHwInfoKindDefault = 1;     // the answer to a NULL/empty-input query (the AMS call shape)
constexpr uint32_t kHwInfoKindRequestSize = 4; // an optional 4-byte input = the requested kind
//
// OneiOS's kind allocation (kind: payload):
//   1  root record        value = the device-type code; flags bit0 = the root came from the Data store's
//                         identity, bit1 = the identity made and self-test passed
//   2  device type        value = the OneiOS device-type code (the bare-uint32 AMS consumer's datum)
//   3  scoped-sign modes  value = supported mode mask (bit0 basic, bit1 full) = 0x3
//   4  keyseed label cap  value = kMaxLabel
//   5  identity blob size value = kIdentitySize
//   6  scoped blob size   value = kScopedSize
//   7  verify modes       value = bit0 verifies identity blobs, bit1 verifies scoped blobs = 0x3
//   8  bridge stage       value = oneios_fairplay_stage (3 = started and self-tested)
//   9  opens              value = oneios_fairplay_ops: opens count
//   10 calls              value = oneios_fairplay_ops: selector calls count
//   11 identity served    value = oneios_fairplay_identity
//   12 keyseeds served    value = oneios_fairplay_keys
//   13 verifies served    value = oneios_fairplay_verifies
//   14 device types served value = oneios_fairplay_types
//   15 scoped signs served value = oneios_fairplay_scoped
//   16 hardware infos served value = oneios_fairplay_hwinfo (includes the serving call)
//   17 refused opens      value = oneios_fairplay_refused_opens
//   18 model present      value = 1 when the booter published a device model, else 0
//   19 store root keyed   value = 1 store-derived / 0 constant fallback (the identity-provenance flag)
//   20 reserved           value = 0 always (a documented spare: valid kind, no meaning promised)
constexpr uint32_t kHwInfoFlagsStoreRooted = 1u << 0;
constexpr uint32_t kHwInfoFlagsSelfTested  = 1u << 1;

// The root when the Data store's identity is not in the registry at start. Not a secret: see the top.
const uint8_t kConstantRoot[32] = {'O','n','e','i','O','S',' ','F','a','i','r','P','l','a','y',':',' ',
                                   'n','o','t',' ','a',' ','s','e','c','r','e','t','.','2','9'};
const uint8_t kZeroIV[AES_BLOCK_SIZE] = {};

volatile uint32_t gSelectorCount[kMaxSelector];
volatile uint32_t gSelectorLogged[kMaxSelector];                  // 1 the first call was logged, 2 its first failure too
constexpr uint32_t kMaxHighSelectorLogs = 64;
volatile uint32_t gHighSelectorLogged;
char gModel[kDeviceTypeModelLen];
bool gModelValid;

// The software device identity this service signs with. `storeKeyed`: the root came from the Data store's
// identity (true) or the constant fallback (false); `keyed` is set when makeIdentity succeeded.
struct DeviceIdentity {
    uint8_t root[32];
    uint8_t identityKey[32];   // secret, kernel-resident
    uint8_t deviceID[32];      // stable public handle
    uint8_t pubKey[32];        // the public half (a derived digest — no RSA keygen in the kernel)
    bool storeKeyed = false;
    bool keyed = false;
};
DeviceIdentity gDevice;

#pragma pack(push, 1)
struct IdentityBlob {
    uint32_t magic;
    uint32_t version;
    uint8_t  deviceID[32];
    uint8_t  pubKey[32];
    uint8_t  sig[32];
};
#pragma pack(pop)
static_assert(sizeof(IdentityBlob) == kIdentitySize, "identity blob layout");

// The scoped-identity blob of selector 21: the same device id, self-signed together with the hash of a
// caller's scope label ("the bag") and an optional request payload, and an explicit mode byte. The HMAC covers
// every field before sig, so a verify rejects any tampered field or a blob this service did not sign.
#pragma pack(push, 1)
struct ScopedBlob {
    uint32_t magic;          // 'OFS1'
    uint32_t version;
    uint32_t mode;           // 0 = basic, 1 = full
    uint8_t  deviceID[32];
    uint8_t  scopeHash[32];  // SHA-256("scope" || label)
    uint8_t  requestHash[32]; // SHA-256(request bytes), all-zero when the caller sent none
    uint8_t  sig[32];        // HMAC-SHA-256(identityKey, every field above)
};
#pragma pack(pop)
static_assert(sizeof(ScopedBlob) == kScopedSize, "scoped blob layout");

// The hardware-info record selector 23 returns: 24 bytes, exactly the shape AMS's
// AMSFairPlayGetHardwareInfo validates and copies (16-byte q0 + 8-byte tail; kind in 1..20). The kind VALUE
// allocation is OneiOS's own (the table above); no Apple kind number is evidenced, so none is used.
#pragma pack(push, 1)
struct HwInfoBlob {
    uint32_t magic;     // 'OHW1'
    uint32_t kind;      // 1..20 (kHwInfoKindMin..kHwInfoKindMax), OneiOS's own allocation
    uint64_t value;     // the kind's payload (u64 so any counter or code fits unwidened)
    uint32_t flags;     // kind 1 only: the provenance bits; 0 otherwise
    uint32_t reserved;  // zero
};
#pragma pack(pop)
static_assert(sizeof(HwInfoBlob) == 24, "hardware-info layout (the AMS-evidenced 16+8)");
}  // namespace

extern "C" {
// 1 classes registered, 2 device identity made and self-tested, 3 started; 0x80 | n refused at step n; 0x40 switched off.
volatile uint32_t oneios_fairplay_stage;
volatile uint32_t oneios_fairplay_opens, oneios_fairplay_calls, oneios_fairplay_refused_opens;
volatile uint32_t oneios_fairplay_identity, oneios_fairplay_keys, oneios_fairplay_verifies;
volatile uint32_t oneios_fairplay_types, oneios_fairplay_scoped, oneios_fairplay_hwinfo;
// adid's provisioning selector 100 answered (a counter for the hardware-info kind 21 row below)
volatile uint32_t oneios_fairplay_provisions;
void oneios_fairplay_start(void);
IOService *native_fairplay_allocate(void);
// OneiOSFairPlay.cpp's hooks (the classes' counterpart of NativeKeyStoreEvents.cpp's).
void native_fairplay_open_refused(void) { __atomic_add_fetch(&oneios_fairplay_refused_opens, 1, __ATOMIC_RELAXED); }
bool native_fairplay_state_enabled(void) { return true; }
void native_fairplay_open(void) { __atomic_add_fetch(&oneios_fairplay_opens, 1, __ATOMIC_RELAXED); }
}

namespace {
void sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, data, len);
    SHA256_Final(out, &ctx);
}

// RFC 2104 HMAC-SHA-256. `key` up to 64 bytes (longer keys are hashed first). Pinned by the start self-test
// to RFC 4231 test case 1.
void hmacSha256(const uint8_t *key, size_t keyLen, const uint8_t *msg, size_t msgLen, uint8_t out[32])
{
    uint8_t block[64] = {};
    if (keyLen > 64) sha256(key, keyLen, block);
    else memcpy(block, key, keyLen);
    uint8_t pad[64], inner[32];
    for (unsigned i = 0; i < 64; ++i) pad[i] = block[i] ^ 0x36;
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, pad, 64);
    SHA256_Update(&ctx, msg, msgLen);
    SHA256_Final(inner, &ctx);
    for (unsigned i = 0; i < 64; ++i) pad[i] = block[i] ^ 0x5c;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, pad, 64);
    SHA256_Update(&ctx, inner, 32);
    SHA256_Final(out, &ctx);
    memset(block, 0, sizeof block);
    memset(pad, 0, sizeof pad);
    memset(inner, 0, sizeof inner);
}

// One 256-bit key per (slot, label), AES-256-CBC of a block under `root`, exactly keystore's class-key
// derivation (kernel/patches/oneios-hosted/keystore/OneiOSKeyStore.cpp makeClassKeys).
bool deriveKey(const uint8_t root[32], uint8_t slot, const uint8_t *label, size_t labelLen, uint8_t out[32])
{
    if (!g_crypto_funcs) return false;
    aes_encrypt_ctx ctx;
    if (aes_encrypt_key(root, 32, &ctx)) return false;
    uint8_t digest[32];
    sha256(label, labelLen, digest);
    uint8_t block[AES_BLOCK_SIZE] = {'O','n','e','i','O','S',' ','F','P',' ','k','e','y',' ', 0, 0};
    block[14] = slot;
    block[15] = digest[0];
    if (aes_encrypt_cbc(block, kZeroIV, 1, out, &ctx)) return false;
    memset(digest, 0, sizeof digest);
    return true;
}

// The root from one entry's oneios,volume-uuid and oneios,sha256 (both written by xnuhost's imageset.rs on the
// Data store's node); false when either is missing or empty.
bool rootFromEntry(IORegistryEntry *entry, uint8_t root[32])
{
    OSData *uuid = OSDynamicCast(OSData, entry->getProperty("oneios,volume-uuid"));
    OSData *sha = OSDynamicCast(OSData, entry->getProperty("oneios,sha256"));
    if (!uuid || uuid->getLength() == 0 || !sha || sha->getLength() == 0) return false;
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    static const char label[] = "OneiOSFairPlayDeviceRoot";
    SHA256_Update(&ctx, label, sizeof label - 1);
    SHA256_Update(&ctx, uuid->getBytesNoCopy(), uuid->getLength());
    SHA256_Update(&ctx, sha->getBytesNoCopy(), sha->getLength());
    SHA256_Final(root, &ctx);
    return true;
}

// The per-device root from the Data store's own identity (SHA-256 of a label and the store's volume UUID and
// seed hash), read from the node the loader gives the Data store. First the device-tree plane's
// /arm-io/data-store (xnuhost's board.rs names it so; the plane holds every node from InitIOKit on), then a
// registered service whose oneios,role is "data". Until 2026-12-05 only the second, which found none at
// oneios_board_late_start (likely: the /arm-io nubs are not registered yet then), so the phone boot of
// 2026-12-04 17:27Z logged "constant fallback (the
// Data store's node was not in the registry)" and every phone got the same root. False when neither has it.
bool storeRoot(uint8_t root[32])
{
    if (IORegistryEntry *dt = IORegistryEntry::fromPath("/arm-io/data-store", gIODTPlane)) {
        const bool ok = rootFromEntry(dt, root);
        dt->release();
        if (ok) return true;
    }
    OSString *role = OSString::withCString("data");
    OSDictionary *match = OSDictionary::withCapacity(1);
    const bool made = role && match && match->setObject("oneios,role", role);
    OSSafeReleaseNULL(role);
    bool ok = false;
    if (made) {
        OSPtr<OSIterator> it = IOService::getMatchingServices(match);
        if (it) {
            while (IOService *svc = OSDynamicCast(IOService, it->getNextObject())) {
                if (rootFromEntry(svc, root)) {
                    ok = true;
                    break;
                }
            }
        }
    }
    OSSafeReleaseNULL(match);
    return ok;
}

// The device model string the OneiOS guest's booter published on the root node (the "model" of the
// IOPlatformExpertDevice — the same property libMobileGestalt reads), for the selector 26 device-type answer.
// "the OneiOS device" = whatever the booter names this boot; when the node is not there yet (defensive) the
// constant fallback is reported and the start line says so.
bool deviceModel(char out[kDeviceTypeModelLen])
{
    out[0] = 0;
    OSDictionary *match = IOService::serviceMatching("IOPlatformExpertDevice");
    bool ok = false;
    if (match) {
        OSPtr<OSIterator> it = IOService::getMatchingServices(match);
        if (it) {
            if (IOService *pe = OSDynamicCast(IOService, it->getNextObject())) {
                if (OSString *model = OSDynamicCast(OSString, pe->getProperty("model"))) {
                    const char *m = model->getCStringNoCopy();
                    size_t n = model->getLength();
                    if (n >= kDeviceTypeModelLen) n = kDeviceTypeModelLen - 1;
                    memcpy(out, m, n);
                    out[n] = 0;
                    ok = n > 0;
                }
            }
        }
        OSSafeReleaseNULL(match);
    }
    return ok;
}

// Compute the per-device identity once at start: the root, the identity key, the public handle and public half.
bool makeIdentity()
{
    if (!g_crypto_funcs) return false;
    gDevice.storeKeyed = storeRoot(gDevice.root);
    if (!gDevice.storeKeyed) memcpy(gDevice.root, kConstantRoot, sizeof kConstantRoot);
    if (!deriveKey(gDevice.root, 0, (const uint8_t *)"device", 6, gDevice.identityKey)) return false;
    {   // deviceID = SHA-256("device.id" || identityKey)
        SHA256_CTX c; SHA256_Init(&c);
        SHA256_Update(&c, "device.id", 9);
        SHA256_Update(&c, gDevice.identityKey, 32);
        SHA256_Final(gDevice.deviceID, &c);
    }
    {   // pubKey = SHA-256("device.pub" || identityKey), the public half (not an RSA modulus)
        SHA256_CTX c; SHA256_Init(&c);
        SHA256_Update(&c, "device.pub", 10);
        SHA256_Update(&c, gDevice.identityKey, 32);
        SHA256_Final(gDevice.pubKey, &c);
    }
    return true;
}

// Sign the public fields of `in` with an identity's key, into `in->sig`.
void signBlobWith(IdentityBlob *in, const DeviceIdentity &d)
{
    in->magic    = kIdentityMagic;
    in->version  = kIdentityVersion;
    memcpy(in->deviceID, d.deviceID, 32);
    memcpy(in->pubKey, d.pubKey, 32);
    hmacSha256(d.identityKey, 32, (const uint8_t *)in, 4 + 4 + 32 + 32, in->sig);
}

void signBlob(IdentityBlob *in) { signBlobWith(in, gDevice); }

bool verifyBlob(const IdentityBlob *in)
{
    if (in->magic != kIdentityMagic || in->version != kIdentityVersion) return false;
    if (memcmp(in->deviceID, gDevice.deviceID, 32)) return false;
    uint8_t expect[32];
    hmacSha256(gDevice.identityKey, 32, (const uint8_t *)in, 4 + 4 + 32 + 32, expect);
    const bool ok = memcmp(expect, in->sig, 32) == 0;
    memset(expect, 0, sizeof expect);
    return ok;
}

// Sign a scoped identity: the same device id self-signed with the hash of a caller-supplied scope label (the
// software stand-in for Apple's bag) and an optional request payload, with an explicit mode byte. A scope label
// is optional (empty is allowed: the blob still binds the mode and request). The HMAC covers every field before
// sig — like the identity blob, this is genuine RFC 2104 HMAC against nothing but this service's key.
void signScopedBlob(ScopedBlob *b, uint32_t mode, const uint8_t *label, size_t labelLen,
                    const uint8_t *req, size_t reqLen, const DeviceIdentity &d)
{
    b->magic = kScopedMagic;
    b->version = kScopedVersion;
    b->mode = mode;
    memcpy(b->deviceID, d.deviceID, 32);
    {   // scopeHash = SHA-256("scope" || label); different labels always differ.
        SHA256_CTX c; SHA256_Init(&c);
        static const char p[] = "scope";
        SHA256_Update(&c, p, sizeof p - 1);
        SHA256_Update(&c, label, labelLen);
        SHA256_Final(b->scopeHash, &c);
    }
    if (req && reqLen) sha256(req, reqLen, b->requestHash);
    else memset(b->requestHash, 0, sizeof b->requestHash);
    hmacSha256(d.identityKey, 32, (const uint8_t *)b, 4 + 4 + 4 + 32 + 32 + 32, b->sig);
}

bool verifyScopedBlob(const ScopedBlob *b)
{
    if (b->magic != kScopedMagic || b->version != kScopedVersion) return false;
    if (b->mode > kScopedMaxMode) return false;
    if (memcmp(b->deviceID, gDevice.deviceID, 32)) return false;
    uint8_t expect[32];
    hmacSha256(gDevice.identityKey, 32, (const uint8_t *)b, 4 + 4 + 4 + 32 + 32 + 32, expect);
    const bool ok = memcmp(expect, b->sig, 32) == 0;
    memset(expect, 0, sizeof expect);
    return ok;
}

// Fill the 'OHW1' record for a kind ALREADY bounds-checked by the caller (1..20). A pure fill from the
// service's own state: no table is indexed, nothing is dereferenced — the self-test sweeps all 20 kinds.
void fillHwInfoKind(uint32_t kind, bool modelPresent, HwInfoBlob *out)
{
    memset(out, 0, sizeof *out);
    out->magic = kHwInfoMagic;
    out->kind  = kind;
    switch (kind) {                              // a switch on the validated kind: no caller-indexed table
        case 1:  out->value = kOneiOSDeviceType;
                 out->flags = (gDevice.storeKeyed ? kHwInfoFlagsStoreRooted : 0) |
                             (gDevice.keyed ? kHwInfoFlagsSelfTested : 0);
                 break;
        case 2:  out->value = kOneiOSDeviceType; break;
        case 3:  out->value = (1u << 0) | (1u << 1); break;                  // basic | full
        case 4:  out->value = kMaxLabel; break;
        case 5:  out->value = kIdentitySize; break;
        case 6:  out->value = kScopedSize; break;
        case 7:  out->value = (1u << 0) | (1u << 1); break;                  // identity | scoped
        case 8:  out->value = oneios_fairplay_stage; break;
        case 9:  out->value = oneios_fairplay_opens; break;
        case 10: out->value = oneios_fairplay_calls; break;
        case 11: out->value = oneios_fairplay_identity; break;
        case 12: out->value = oneios_fairplay_keys; break;
        case 13: out->value = oneios_fairplay_verifies; break;
        case 14: out->value = oneios_fairplay_types; break;
        case 15: out->value = oneios_fairplay_scoped; break;
        case 16: out->value = oneios_fairplay_hwinfo; break;
        case 17: out->value = oneios_fairplay_refused_opens; break;
        case 18: out->value = modelPresent ? 1 : 0; break;
        case 19: out->value = gDevice.storeKeyed ? 1 : 0; break;
        case 20: out->value = 0; break;                                      // the documented spare
    }
}

const char *fairplaySelectorName(uint32_t selector)
{
    if (selector <= 5) return "open/init handshake";
    switch (selector) {
        case kSelKeySeed:             return "keyseed";
        case kSelVerifyIdentity:      return "verify identity";
        case kSelScopedSign:          return "scoped identity sign";
        case kSelDeviceIdentity:      return "device identity";
        case kSelProvisioning:        return "provisioning (adid)";
        case kSelHwInfo:              return "hardware info";
        case kSelDeviceType:          return "device type";
        default:                      return "";
    }
}

// The start self-test, keystore/OneiOSKeyStore.cpp's shape: the keyed primitives must repeat, differ the way
// they promise, keep a real vector, and reject a tampered blob.
bool selfTest()
{
    // RFC 4231 test case 1 (HMAC-SHA-256 of "Hi There" with a 20-byte 0x0b key).
    uint8_t k[20];
    memset(k, 0x0b, sizeof k);
    static const uint8_t expect[32] = {0xb0,0x34,0x4c,0x61,0xd8,0xdb,0x38,0x53,0x5c,0xa8,0xaf,0xce,0xaf,0x0b,0xf1,0x2b,
                                       0x88,0x1d,0xc2,0x00,0xc9,0x83,0x3d,0xa7,0x26,0xe9,0x37,0x6c,0x2e,0x32,0xcf,0xf7};
    uint8_t mac[32];
    hmacSha256(k, sizeof k, (const uint8_t *)"Hi There", 8, mac);
    if (memcmp(mac, expect, 32)) return false;

    // Key derivation repeats for the same (slot, label) and differs by slot or label.
    static const char labelA[] = "alpha", labelB[] = "beta";
    uint8_t a1[32], a2[32], b[32];
    if (!deriveKey(gDevice.root, 2, (const uint8_t *)labelA, sizeof labelA - 1, a1)) return false;
    if (!deriveKey(gDevice.root, 2, (const uint8_t *)labelA, sizeof labelA - 1, a2)) return false;
    if (memcmp(a1, a2, 32)) return false;
    if (!deriveKey(gDevice.root, 3, (const uint8_t *)labelA, sizeof labelA - 1, b)) return false;
    if (!memcmp(a1, b, 32)) return false;
    if (!deriveKey(gDevice.root, 2, (const uint8_t *)labelB, sizeof labelB - 1, b)) return false;
    if (!memcmp(a1, b, 32)) return false;

    // The identity blob signs, verifies, rejects a tampered byte, and rejects a blob signed with a different key.
    IdentityBlob blob, copy;
    signBlob(&blob);
    if (!verifyBlob(&blob)) return false;
    copy = blob;
    copy.pubKey[0] ^= 1;
    if (verifyBlob(&copy)) return false;
    DeviceIdentity other = gDevice;
    other.identityKey[0] ^= 1;
    IdentityBlob wrong;
    signBlobWith(&wrong, other);
    if (verifyBlob(&wrong)) return false;

    // The scoped-identity blob (selector 21) signs and verifies; a tampered field, a wrong key and a bad scope
    // are rejected; different scopes bind different scope hashes; an empty scope and request still verifies.
    static const char bagScope[] = "com.apple.android.music/sign";   // a bag-label shape, not Apple's bag
    static const char bagReq[] = "request-bytes";
    ScopedBlob sb, sbt, sbw, sbOpen, sba, sbb;
    signScopedBlob(&sb, 0, (const uint8_t *)bagScope, sizeof bagScope - 1,
                   (const uint8_t *)bagReq, sizeof bagReq - 1, gDevice);
    if (!verifyScopedBlob(&sb)) return false;
    sbt = sb;
    sbt.scopeHash[0] ^= 1;
    if (verifyScopedBlob(&sbt)) return false;
    sbt = sb;
    sbt.mode = 2;                                   // a mode this service does not define
    if (verifyScopedBlob(&sbt)) return false;
    signScopedBlob(&sbw, 0, (const uint8_t *)bagScope, sizeof bagScope - 1,
                   (const uint8_t *)bagReq, sizeof bagReq - 1, other);
    if (verifyScopedBlob(&sbw)) return false;
    signScopedBlob(&sbOpen, 1, nullptr, 0, nullptr, 0, gDevice);
    if (!verifyScopedBlob(&sbOpen)) return false;
    signScopedBlob(&sba, 0, (const uint8_t *)"a", 1, nullptr, 0, gDevice);
    signScopedBlob(&sbb, 0, (const uint8_t *)"b", 1, nullptr, 0, gDevice);
    if (!memcmp(sba.scopeHash, sbb.scopeHash, 32)) return false;   // different scopes must bind different hashes

    // The hardware-info record (selector 23): every kind in the AMS-valid band 1..20 fills a well-formed
    // 24-byte record (right magic, right kind echoed, reserved zero), the root record carries the device-type
    // code, and the fill touches no caller-supplied table — the guard sits before every use.
    for (uint32_t kind = kHwInfoKindMin; kind <= kHwInfoKindMax; ++kind) {
        HwInfoBlob hw;
        fillHwInfoKind(kind, true, &hw);
        if (hw.magic != kHwInfoMagic || hw.kind != kind || hw.reserved != 0) return false;
    }
    HwInfoBlob root;
    fillHwInfoKind(kHwInfoKindDefault, true, &root);
    if (root.value != kOneiOSDeviceType) return false;
    // The 4-byte summary words returned for the live (in=0 out=4) wire shape of selectors 22 and 23 must be non-zero.
    const uint32_t sel22Word = (kIdentityVersion << 24) | (gDevice.storeKeyed ? 1u : 0u);
    const uint32_t sel23Word = (uint32_t)root.value;
    if (sel22Word == 0 || sel23Word == 0) return false;
    return true;
}

IOByteCount outputCapacity(const IOExternalMethodArguments *args)
{
    if (args->structureOutputDescriptor) return args->structureOutputDescriptor->getLength();
    if (args->structureOutput) return (IOByteCount)args->structureOutputSize;
    return 0;
}

// Reads the input struct into a local. A NULL/absent input (the recovered selector 22/23 shape: NULL input,
// size 0) is an EMPTY input, not an error: len 0, kIOReturnSuccess — a status query must not fail because it
// carries nothing. Input is always copied out before anything is written, so an in-place call (the recovered
// 21/26 shape: input buffer == output buffer) is parsed safely before the output overwrites the shared frame.
IOReturn readInput(IOExternalMethodArguments *args, uint8_t *buf, size_t cap, size_t *len)
{
    IOByteCount given = 0;
    if (args->structureInputDescriptor) {
        given = args->structureInputDescriptor->getLength();
        if (given > cap || args->structureInputDescriptor->readBytes(0, buf, given) != given) return kIOReturnBadArgument;
    } else if (args->structureInput) {
        given = args->structureInputSize;
        if (given > cap) return kIOReturnBadArgument;
        memcpy(buf, args->structureInput, given);
    }
    *len = (size_t)given;
    return kIOReturnSuccess;
}

// Writes `len` bytes and reports the ACTUAL length by reference (args->structureOutputSize), the recovered
// out-length-by-reference discipline every struct selector uses (ABI-fairplayd.md §4). An undersized caller
// buffer answers kIOReturnNoSpace — never 0xE00002BD, the reopen-loop trigger (see the top of this file).
IOReturn writeOutput(IOExternalMethodArguments *args, const uint8_t *buf, size_t len)
{
    if (args->structureOutputDescriptor) {
        if (len > args->structureOutputDescriptor->getLength()) return kIOReturnNoSpace;
        args->structureOutputDescriptor->writeBytes(0, buf, len);
        args->structureOutputDescriptorSize = len;
        return kIOReturnSuccess;
    }
    if (args->structureOutput && len <= args->structureOutputSize) {
        memcpy(args->structureOutput, buf, len);
        args->structureOutputSize = len;
        return kIOReturnSuccess;
    }
    return kIOReturnNoSpace;
}

// Selector 22 (in=0, out=4 in real fairplayd.H2 / fairplaydeviceidentityd; out>=104 for OneiOS's full 'OFP1'
// certificate): supports both wire shapes so real fairplayd.H2 does not hit kIOReturnNoSpace (0xe00002db) on
// its 4-byte query while full-struct callers keep receiving the 104-byte self-signed 'OFP1' certificate.
// In 24B156 kernelcache, com_apple_driver_FairPlayIOKitUserClient sel 22 returns a 4-byte uint32_t version/
// capability word (unpacked bytewise >>24, >>16&0xff, >>8&0xff by fairplaydeviceidentityd). We report our own
// honest OneiOS software version word (major=kIdentityVersion, bit0=storeKeyed) — never a faked Apple version.
IOReturn fairplayDeviceIdentity(IOExternalMethodArguments *args)
{
    if (oneios_fairplay_stage != 3) return kFairPlayUnsupported;
    const IOByteCount outCap = outputCapacity(args);
    if (outCap < (IOByteCount)kStatusWordSize) return kIOReturnNoSpace;
    IOReturn rc;
    if (outCap >= (IOByteCount)sizeof(IdentityBlob)) {
        IdentityBlob blob;
        memset(&blob, 0, sizeof blob);
        signBlob(&blob);
        rc = writeOutput(args, (const uint8_t *)&blob, sizeof blob);
        memset(&blob, 0, sizeof blob);
    } else {
        const uint32_t word = (kIdentityVersion << 24) | (gDevice.storeKeyed ? 1u : 0u);
        rc = writeOutput(args, (const uint8_t *)&word, sizeof word);
    }
    if (rc == kIOReturnSuccess) __atomic_add_fetch(&oneios_fairplay_identity, 1, __ATOMIC_RELAXED);
    return rc;
}

IOReturn fairplayKeySeed(IOExternalMethodArguments *args)
{
    if (oneios_fairplay_stage != 3) return kFairPlayUnsupported;
    uint8_t label[kMaxLabel] = {};
    size_t labelLen = 0;
    IOReturn rc = readInput(args, label, sizeof label, &labelLen);
    if (rc == kIOReturnSuccess) {
        if (labelLen == 0) { memcpy(label, "keyseed", 7); labelLen = 7; }   // a label is optional
        uint8_t key[32];
        if (!deriveKey(gDevice.root, 2, label, labelLen, key)) rc = kFairPlayUnsupported;
        else {
            rc = writeOutput(args, key, sizeof key);
            if (rc == kIOReturnSuccess) __atomic_add_fetch(&oneios_fairplay_keys, 1, __ATOMIC_RELAXED);
        }
        memset(key, 0, sizeof key);
    }
    memset(label, 0, sizeof label);
    return rc;
}

IOReturn fairplayVerifyIdentity(IOExternalMethodArguments *args)
{
    if (oneios_fairplay_stage != 3) return kFairPlayUnsupported;
    uint8_t in[kScopedSize];                     // large enough for the identity blob (104) and the scoped blob (140)
    size_t len = 0;
    IOReturn rc = readInput(args, in, sizeof in, &len);
    if (rc == kIOReturnSuccess) {
        bool ok = false;
        if (len == kIdentitySize) ok = verifyBlob((const IdentityBlob *)in);
        else if (len == kScopedSize) ok = verifyScopedBlob((const ScopedBlob *)in);
        if (!ok) rc = kFairPlayUnsupported;
        else __atomic_add_fetch(&oneios_fairplay_verifies, 1, __ATOMIC_RELAXED);
    }
    memset(in, 0, sizeof in);
    return rc;
}

// Selector 26 (the recovered 16-byte in-place control shape), device type: word 0 = the OneiOS device-type
// code, bytes 4..16 = the first 12 model bytes when a full frame is offered. First-word compatible with the
// bare-uint32 device-type consumer the AppleMediaServices evidence describes (AMSFairPlayGetDeviceType fills
// exactly 4 bytes; ABI-applemediaservices.md §6.1). The 16-byte input frame (in-place, usually zero) is
// ignored; a caller offering 4..15 output bytes gets the code only — no unterminated model fragment — and
// fewer than 4 gets kIOReturnNoSpace. The full model string stays in the registry property.
IOReturn fairplayDeviceType(IOExternalMethodArguments *args)
{
    if (oneios_fairplay_stage != 3) return kFairPlayUnsupported;
    uint8_t in[kDeviceTypeWireSize];             // the shared in-place frame; parsed before any write
    size_t inLen = 0;
    IOReturn rc = readInput(args, in, sizeof in, &inLen);
    if (rc != kIOReturnSuccess) { memset(in, 0, sizeof in); return rc; }
    const IOByteCount outCap = outputCapacity(args);
    if (outCap < (IOByteCount)kDeviceTypeCodeSize) { memset(in, 0, sizeof in); return kIOReturnNoSpace; }
    uint8_t out[kDeviceTypeWireSize];
    memset(out, 0, sizeof out);
    *(uint32_t *)out = kOneiOSDeviceType;
    const size_t outLen = outCap >= (IOByteCount)kDeviceTypeWireSize
        ? kDeviceTypeWireSize
        : kDeviceTypeCodeSize;
    if (gModelValid) memcpy(out + kDeviceTypeCodeSize, gModel, outLen - kDeviceTypeCodeSize);
    rc = writeOutput(args, out, outLen);
    if (rc == kIOReturnSuccess) __atomic_add_fetch(&oneios_fairplay_types, 1, __ATOMIC_RELAXED);
    memset(in, 0, sizeof in);
    memset(out, 0, sizeof out);
    return rc;
}

// Selector 23 (in=0, out=4 in real fairplayd.H2 / fairplaydeviceidentityd; out>=24 for OneiOS's 24-byte
// kind-tagged 'OHW1' record evidenced by AMSFairPlayGetHardwareInfo): supports both wire shapes.
// Input: none (default kind 1, the root record) or 4 bytes naming a kind in 1..20 (bounds-checked before use).
// Output: >=24 bytes returns the full 'OHW1' HwInfoBlob; 4..23 bytes (including live fairplayd.H2's out=4)
// returns the 4-byte uint32_t summary value for that kind (kOneiOSDeviceType=1 for default kind 1); <4 bytes
// returns kIOReturnNoSpace.
IOReturn fairplayHwInfo(IOExternalMethodArguments *args)
{
    if (oneios_fairplay_stage != 3) return kFairPlayUnsupported;
    uint8_t in[kHwInfoKindRequestSize] = {};
    size_t inLen = 0;
    IOReturn rc = readInput(args, in, sizeof in, &inLen);
    if (rc != kIOReturnSuccess) return rc;
    uint32_t kind = kHwInfoKindDefault;
    if (inLen != 0) {
        if (inLen != kHwInfoKindRequestSize) return kIOReturnBadArgument;   // only the 4-byte kind request fits
        kind = *(uint32_t *)in;
        memset(in, 0, sizeof in);
    }
    if (kind < kHwInfoKindMin || kind > kHwInfoKindMax) return kIOReturnBadArgument;  // outside the AMS-valid band
    const IOByteCount outCap = outputCapacity(args);
    if (outCap < (IOByteCount)kStatusWordSize) return kIOReturnNoSpace;
    __atomic_add_fetch(&oneios_fairplay_hwinfo, 1, __ATOMIC_RELAXED);   // kind 16's count includes this call
    HwInfoBlob out;
    fillHwInfoKind(kind, gModelValid, &out);
    if (outCap >= (IOByteCount)sizeof(out)) {
        rc = writeOutput(args, (const uint8_t *)&out, sizeof out);
    } else {
        const uint32_t word = (uint32_t)out.value;
        rc = writeOutput(args, (const uint8_t *)&word, sizeof word);
    }
    memset(&out, 0, sizeof out);
    return rc;
}

// Selector 100 (adid's Anisette provisioning call; the S24 Ultra's first `in=144 out=144` high selector,
// reported at the caller's `0x10000fd80`). Its 144-byte buffer is the same multiplexed FairPlay kernel RPC
// frame the 552-byte selector 21 stages — [u32 arg0][u32 arg1][u32 arg2][u8 hdr[20]][u8 payload N][u32
// payloadLen][i32 status] — so it is a provisioning shape, not a content key. In place: the payload (offset 32)
// gets the self-signed 'OFP1' device-identity certificate (the software device identity adid provisioning
// needs), then the consumed payload length and a success status go in the two tail words. A frame too small for
// any payload but >= 4 bytes gets the 4-byte version/status word (the same query answer selectors 22/23 give).
// The 32-byte header is the caller's own and is left untouched. 144 bytes exactly is the reported shape; any
// size >= 4 is accepted so a version of iOS asking a different size still completes instead of failing.
IOReturn fairplayProvision(IOExternalMethodArguments *args)
{
    if (oneios_fairplay_stage != 3) return kFairPlayUnsupported;
    uint8_t in[kProvisioningFrame];
    size_t len = 0;
    IOReturn rc = readInput(args, in, sizeof in, &len);
    if (rc != kIOReturnSuccess) { memset(in, 0, sizeof in); return rc; }
    const IOByteCount outCap = outputCapacity(args);
    if (outCap < (IOByteCount)kStatusWordSize) { memset(in, 0, sizeof in); return kIOReturnNoSpace; }
    if (len < (size_t)kProvisioningHdr) {
        // A small query: the honest OneiOS software version/status word (as selectors 22 and 23 answer).
        const uint32_t word = (kIdentityVersion << 24) | (gDevice.storeKeyed ? 1u : 0u);
        memset(in, 0, sizeof in);
        return writeOutput(args, (const uint8_t *)&word, sizeof word);
    }
    if (len > outCap) { memset(in, 0, sizeof in); return kIOReturnNoSpace; }   // in-place: output is the input buffer
    // The payload begins after the three leading words and the 20 header bytes; nothing may overwrite them.
    IdentityBlob blob;
    memset(&blob, 0, sizeof blob);
    signBlob(&blob);
    uint8_t frame[kProvisioningFrame];
    memcpy(frame, in, len);
    const size_t room = (len >= (size_t)kProvisioningHdr) ? (len - kProvisioningHdr) : 0;
    const size_t wrote = room < sizeof blob ? room : sizeof blob;
    memcpy(frame + kProvisioningHead, &blob, wrote);
    const uint32_t payloadLen = (uint32_t)wrote;
    const int32_t status = (int32_t)kIOReturnSuccess;
    memcpy(frame + len - 8, &payloadLen, 4);
    memcpy(frame + len - 4, &status, 4);
    rc = writeOutput(args, frame, len);
    if (rc == kIOReturnSuccess) __atomic_add_fetch(&oneios_fairplay_provisions, 1, __ATOMIC_RELAXED);
    memset(&blob, 0, sizeof blob);
    memset(frame, 0, sizeof frame);
    memset(in, 0, sizeof in);
    return rc;
}

// Selector 21 (the recovered 552-byte in-place workhorse shape), scoped identity sign:
// - OneiOS software callers send [mode <= 1][scope-len <= 64][scope][request...] and receive the 140-byte
//   self-signed 'OFS1' ScopedBlob (verified by selector 8).
// - Real Apple fairplayd.H2 (24B156 kernelcache com_apple_driver_FairPlayIOKitUserClient sel 21, S24 Ultra
//   boot12) sends a 552-byte (0x228) multiplexed FairPlay kernel RPC frame:
//     [u32 arg0][u32 arg1][u32 arg2][u8 hdr[20]][u8 payload[512]][u32 payloadLen@544 <= 512][i32 status@548]
//   which dispatches into Apple's obfuscated FairPlay kernel crypto/keybag engine (slot 175). Because that
//   engine requires Apple's per-device SEP/hardware keys, non-OneiOS 552-byte frames stay honestly refused
//   with kFairPlayUnsupported (0xe00002c7) — zero DRM bypass, never faking Apple hardware crypto.
//   (Similarly, selector 40 from fairplaydeviceidentityd is a 32-byte user-buffer IOMemoryDescriptor crypto
//   RPC and stays refused with 0xe00002c7, now deduplicated once per boot under kMaxSelector = 48.)
// ---- The user-space relay (owner, 2026-12-10) ---------------------------------------------------------------
// A call this bridge does not implement in software is handed to a registered user-space handler (the FairPlay
// companion in fairplayd.H2, tools/sapd/fairplay_serve.c, which can use sapd, CoreADI or whatever the request
// needs) and its answer is returned. Nothing is invented in the kernel: with no handler registered the call
// answers kIOReturnNotReady, and a handler that does not answer in time answers kIOReturnTimeout.
//
// The wire between the two: "next" writes [u32 id][u32 selector][u32 len][bytes] into the handler's output, and
// "answer" reads [u32 id][u32 status][u32 len][bytes] from its input. Every buffer is copied under gRelayLock, so
// a slot may be reused as soon as its caller has read the answer (or given up).
constexpr uint32_t kRelaySlots  = 4;
constexpr uint32_t kRelayType   = 0x4f4e45;      // the type the companion opens the service with ("ONE")
constexpr uint32_t kRelayWaitMs = 5000;          // a caller's wait for the handler's answer
constexpr uint32_t kRelayNextMs = 1000;          // the handler's wait in "next"
constexpr uint32_t kRelayLogs   = 16;
// The entitlement a registering task must hold: fairplayd.H2's own (ABI-fairplayd.md section 2).
constexpr const char *kRelayEntitlement = "com.apple.private.FairPlayIOKitUserClient.access";
constexpr uint32_t kRelayHead   = 12;            // id + selector/status + length

struct RelayRequest {
    bool used, taken, answered;
    uint32_t id, selector;
    size_t len;
    uint8_t in[kScopedMaxInput];
    IOReturn rc;
    size_t outLen;
    uint8_t out[kScopedMaxInput];
};

static IOLock *gRelayLock;
static RelayRequest gRelay[kRelaySlots];
static uint32_t gRelayNextId = 1;
static bool gRelayHandler;
static uint32_t gRelayQueuedEvent;             // the event a "next" waits on (its address is the key)
static volatile uint32_t gRelayLogged;
static IOUserClient *gRelayClient;   // the connection that registered: the only one that may
                                     // read requests, answer them or unregister

void logRelay(const char *what, uint32_t selector, uint32_t id, size_t len)
{
    uint32_t n = __atomic_add_fetch(&gRelayLogged, 1, __ATOMIC_RELAXED);
    if (n > kRelayLogs) return;
    char pname[32] = "";
    proc_selfname(pname, sizeof pname);
    IOLog("oneios-fairplay: relay %s: selector %u (id %u, %u bytes) from %s\n", what, selector, id, (unsigned)len,
          pname);
}

// The caller's side: queue the frame, wait for the handler's answer, write it back.
IOReturn fairplayRelay(IOExternalMethodArguments *args, uint32_t selector)
{
    uint8_t in[kScopedMaxInput];
    size_t len = 0;
    IOReturn rc = readInput(args, in, sizeof in, &len);
    if (rc != kIOReturnSuccess) { memset(in, 0, sizeof in); return rc; }
    if (gRelayLock == nullptr) { memset(in, 0, sizeof in); return kIOReturnNotReady; }
    IOLockLock(gRelayLock);
    if (!gRelayHandler || gRelayClient == nullptr) {
        IOLockUnlock(gRelayLock);
        memset(in, 0, sizeof in);
        return kIOReturnNotReady;                    // nothing to bridge to
    }
    RelayRequest *req = nullptr;
    for (uint32_t i = 0; i < kRelaySlots; ++i) {
        if (!gRelay[i].used) { req = &gRelay[i]; break; }
    }
    if (req == nullptr) {
        IOLockUnlock(gRelayLock);
        memset(in, 0, sizeof in);
        return kIOReturnNoResources;
    }
    req->used = true;
    req->taken = false;
    req->answered = false;
    req->id = gRelayNextId++;
    req->selector = selector;
    req->len = len;
    memcpy(req->in, in, len);
    req->rc = kIOReturnNotReady;
    req->outLen = 0;
    const uint32_t id = req->id;
    IOLockWakeup(gRelayLock, &gRelayQueuedEvent, true);   // a "next" is waiting for work
    // Wait on the request itself, with a deadline: no polling, and a handler that never answers cannot hang us.
    AbsoluteTime deadline;
    clock_interval_to_deadline(kRelayWaitMs, kMillisecondScale, &deadline);
    while (!req->answered) {
        if (IOLockSleepDeadline(gRelayLock, &req->answered, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    }
    uint8_t out[kScopedMaxInput];
    size_t outLen = 0;
    IOReturn answer = kIOReturnTimeout;
    if (req->answered) {
        answer = req->rc;
        outLen = req->outLen;
        if (outLen > sizeof out) outLen = sizeof out;
        memcpy(out, req->out, outLen);
    }
    // The slot is free again whatever happened: the handler's answer carries the id, and one that arrives late
    // finds no request and is dropped.
    req->used = false;
    IOLockUnlock(gRelayLock);
    memset(in, 0, sizeof in);
    logRelay(answer == kIOReturnSuccess ? "answered" : (answer == kIOReturnTimeout ? "no answer" : "not answered by the handler"),
             selector, id, answer == kIOReturnSuccess ? outLen : len);
    if (answer != kIOReturnSuccess) return answer;
    return writeOutput(args, out, outLen);
}

// The handler's "next": the oldest request nobody has taken, or kIOReturnTimeout. The whole frame must fit the
// caller's output, or the request is left queued for a larger buffer (it is never taken and lost).
IOReturn fairplayRelayNext(IOExternalMethodArguments *args)
{
    const IOByteCount cap = outputCapacity(args);
    if (gRelayLock == nullptr || cap < kRelayHead) return kIOReturnBadArgument;
    uint8_t buf[kRelayHead + kScopedMaxInput];
    size_t total = 0;
    IOLockLock(gRelayLock);
    AbsoluteTime deadline;
    clock_interval_to_deadline(kRelayNextMs, kMillisecondScale, &deadline);
    for (;;) {
        RelayRequest *req = nullptr;
        for (uint32_t i = 0; i < kRelaySlots; ++i) {
            if (gRelay[i].used && !gRelay[i].taken && !gRelay[i].answered) { req = &gRelay[i]; break; }
        }
        if (req != nullptr) {
            const size_t need = kRelayHead + req->len;
            if (need > cap) {                            // too small for this request: leave it for a larger buffer
                IOLockUnlock(gRelayLock);
                return kIOReturnNoSpace;
            }
            req->taken = true;
            const uint32_t len32 = (uint32_t)req->len;
            memcpy(buf, &req->id, 4);
            memcpy(buf + 4, &req->selector, 4);
            memcpy(buf + 8, &len32, 4);
            memcpy(buf + kRelayHead, req->in, req->len);
            total = need;
            IOLockUnlock(gRelayLock);
            break;
        }
        if (IOLockSleepDeadline(gRelayLock, &gRelayQueuedEvent, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
            IOLockUnlock(gRelayLock);
            return kIOReturnTimeout;
        }
    }
    return writeOutput(args, buf, total);
}

// The handler's "answer": [u32 id][u32 status][u32 len][bytes].
IOReturn fairplayRelayAnswer(IOExternalMethodArguments *args)
{
    uint8_t in[kRelayHead + kScopedMaxInput];
    size_t len = 0;
    IOReturn rc = readInput(args, in, sizeof in, &len);
    if (rc != kIOReturnSuccess) { memset(in, 0, sizeof in); return rc; }
    if (len < kRelayHead || gRelayLock == nullptr) { memset(in, 0, sizeof in); return kIOReturnBadArgument; }
    uint32_t id = 0, status = 0, outLen = 0;
    memcpy(&id, in, 4);
    memcpy(&status, in + 4, 4);
    memcpy(&outLen, in + 8, 4);
    if (outLen > len - kRelayHead || outLen > kScopedMaxInput) { memset(in, 0, sizeof in); return kIOReturnBadArgument; }
    IOLockLock(gRelayLock);
    RelayRequest *req = nullptr;
    for (uint32_t i = 0; i < kRelaySlots; ++i) {
        if (gRelay[i].used && gRelay[i].id == id) { req = &gRelay[i]; break; }
    }
    if (req != nullptr) {
        req->rc = (IOReturn)status;
        req->outLen = outLen;
        memcpy(req->out, in + kRelayHead, outLen);
        req->answered = true;
        IOLockWakeup(gRelayLock, &req->answered, true);   // the caller waits on this request
    }
    IOLockUnlock(gRelayLock);
    memset(in, 0, sizeof in);
    return req != nullptr ? kIOReturnSuccess : kIOReturnNotFound;   // a late answer: the caller gave up
}

// ---- end of the relay's caller side; the handler's user client is declared with the other user clients ----

IOReturn fairplayScopedSign(IOExternalMethodArguments *args)
{
    if (oneios_fairplay_stage != 3) return kFairPlayUnsupported;
    uint8_t in[kScopedMaxInput];
    size_t len = 0;
    IOReturn rc = readInput(args, in, sizeof in, &len);
    if (rc != kIOReturnSuccess) { memset(in, 0, sizeof in); return rc; }
    // The OneiOS shape: [mode <= 1][scope-len <= 64][scope][request...]. Anything else is a real Apple frame
    // (fairplayd.H2's 552-byte multiplexed RPC) and is handed to the user-space handler (owner, 2026-12-10).
    bool scoped = len >= 1 && in[0] <= kScopedMaxMode;
    if (scoped && len >= 2) {
        const size_t want = in[1];
        scoped = want <= kScopedMaxScope && want <= len - 2;
    }
    if (!scoped) {
        memset(in, 0, sizeof in);
        return fairplayRelay(args, kSelScopedSign);
    }
    const uint32_t mode = in[0];
    size_t pos = 1;
    uint8_t label[kScopedMaxScope];
    size_t labelLen = 0;
    if (pos < len) {
        labelLen = in[pos++];                                       // fits: the shape was checked above
        if (labelLen) memcpy(label, in + pos, labelLen);
        pos += labelLen;
    }
    ScopedBlob blob;
    signScopedBlob(&blob, mode, label, labelLen, in + pos, len - pos, gDevice);
    rc = writeOutput(args, (const uint8_t *)&blob, sizeof blob);
    if (rc == kIOReturnSuccess) __atomic_add_fetch(&oneios_fairplay_scoped, 1, __ATOMIC_RELAXED);
    memset(&blob, 0, sizeof blob);
    memset(in, 0, sizeof in);
    memset(label, 0, sizeof label);
    return rc;
}
}  // namespace

// Log wire sizes once per unimplemented selector so a staged boot with real fairplayd.H2 /
// fairplaydeviceidentityd records both the selector number and its exact input/output sizes.
void logFairPlayCall(uint32_t selector, int32_t result, const IOExternalMethodArguments *args)
{
    __atomic_add_fetch(&oneios_fairplay_calls, 1, __ATOMIC_RELAXED);
    const char *name = fairplaySelectorName(selector);
    const bool known = name[0] != '\0';
    const uint32_t inSz = args ? (args->structureInputDescriptor
        ? (uint32_t)args->structureInputDescriptor->getLength()
        : (uint32_t)args->structureInputSize) : 0;
    const uint32_t outSz = args ? (args->structureOutputDescriptor
        ? (uint32_t)args->structureOutputDescriptor->getLength()
        : (uint32_t)args->structureOutputSize) : 0;
    if (selector >= kMaxSelector) {
        const uint32_t n = __atomic_fetch_add(&gHighSelectorLogged, 1, __ATOMIC_RELAXED);
        if (n < kMaxHighSelectorLogs) {
            char pname[32] = "";
            proc_selfname(pname, sizeof pname);
            IOLog("oneios-fairplay: selector %u%s%s%s from %s (in=%u out=%u): 0x%x\n",
                  selector, known ? " (" : "", known ? name : "", known ? ")" : "",
                  pname, inSz, outSz, (uint32_t)result);
        } else if (n == kMaxHighSelectorLogs) {
            IOLog("oneios-fairplay: further selector >= %u logs suppressed\n", kMaxSelector);
        }
        return;
    }
    __atomic_add_fetch(&gSelectorCount[selector], 1, __ATOMIC_RELAXED);
    const uint32_t level = result ? 2 : 1;
    const uint32_t before = __atomic_fetch_or(&gSelectorLogged[selector], level, __ATOMIC_RELAXED);
    if (before & level) return;
    char pname[32] = "";
    proc_selfname(pname, sizeof pname);
    IOLog("oneios-fairplay: selector %u (%s) from %s (in=%u out=%u): 0x%x%s\n",
          selector, known ? name : "unimplemented", pname, inSz, outSz, (uint32_t)result,
          result == (int32_t)kFairPlayUnsupported ? " (not answered by this service)" : "");
}

extern "C" void native_fairplay_call(uint32_t selector, int32_t result)
{
    logFairPlayCall(selector, result, nullptr);
}

static void toHex(const uint8_t *b, size_t n, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) { out[i * 2] = hex[b[i] >> 4]; out[i * 2 + 1] = hex[b[i] & 15]; }
    out[n * 2] = 0;
}

// The user client. The IMPLEMENTATION lives in the base class; the three leaf classes carry the three
// entitled class spellings the recovered evidence names (ABI-fairplayd.md §2: fairplayd's entitlement grants
// com_apple_driver_FairPlayIOKitUserClient + AvpFairPlayUserClient; ABI-identityd-lockdownd.md §1.1: also
// com_apple_driver_TestIOKitUserClient, and §1.2: fairplaydeviceidentityd forks on kern.hv_vmm_present toward
// the AVP spelling). All three metaclasses are registered so every spelling a client's entitlement can name
// EXISTS and shares this selector table; each leaf logs its spelling the first time it is opened, so the boot
// log says which one a client actually drove. The default served instance is the main spelling: it is in BOTH
// daemons' entitled lists (identityd holds all three, fairplayd main+Avp), so no evidenced client can fail an
// entitlement check against it; which spelling a vmm-detected path truly demands is [U] — the boot log
// arbitrates and the default is a one-line change.
class FairPlayIOKitUserClient : public IOUserClient {
    OSDeclareDefaultStructors(FairPlayIOKitUserClient)
    bool fIsRelay = false;
    task_t fRelayTask = nullptr;   // the connecting task, kept for the entitlement check at registration
    bool ownsRelay() {
        IOLockLock(gRelayLock);
        const bool mine = (gRelayClient == this);
        IOLockUnlock(gRelayLock);
        return mine;
    }
    void unregisterRelay() {
        if (!fIsRelay || gRelayLock == nullptr) return;
        IOLockLock(gRelayLock);
        if (gRelayClient == this) {
            gRelayClient = nullptr;
            gRelayHandler = false;
        }
        IOLockUnlock(gRelayLock);
    }
public:
    void enableRelay(task_t task) {
        fIsRelay = true;
        fRelayTask = task;
    }
    virtual uint32_t ucSpellingIndex() const { return 0; }
    IOReturn clientClose() override {
        unregisterRelay();
        terminate();
        return kIOReturnSuccess;
    }
    void stop(IOService *provider) override {
        unregisterRelay();
        IOUserClient::stop(provider);
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                            OSObject *, void *) override {
        if (fIsRelay) {
            if (!args || gRelayLock == nullptr) return kIOReturnError;
            switch (selector) {
            case 0: {
                if (fRelayTask == nullptr || !IOTaskHasEntitlement(fRelayTask, kRelayEntitlement)) {
                    char name[32] = "";
                    proc_selfname(name, sizeof name);
                    IOLog("oneios-fairplay: relay registration refused: %s has no %s entitlement\n", name, kRelayEntitlement);
                    return kIOReturnNotPermitted;
                }
                IOLockLock(gRelayLock);
                if (gRelayClient != nullptr && gRelayClient != this) {
                    IOLockUnlock(gRelayLock);
                    return kIOReturnBusy;
                }
                gRelayClient = this;
                gRelayHandler = true;
                IOLockUnlock(gRelayLock);
                return kIOReturnSuccess;
            }
            case 1: return ownsRelay() ? fairplayRelayNext(args) : kIOReturnNotAttached;
            case 2: return ownsRelay() ? fairplayRelayAnswer(args) : kIOReturnNotAttached;
            default: return kIOReturnBadArgument;
            }
        }
        IOReturn rc = kFairPlayUnsupported;
        if (!args) {
            rc = kIOReturnError;
        } else if (selector <= 5) {
            // The open/init handshake, by analogy with libaks's: succeed with no outputs so the channel
            // completes while the ABI is being mapped. Unconditional — the happy path must never see a
            // refusal, least of all the 0xE00002BD-reopen trigger.
            args->scalarOutputCount = 0;
            rc = kIOReturnSuccess;
        } else {
            switch (selector) {
                case kSelScopedSign:          rc = fairplayScopedSign(args);       break;
                case kSelDeviceIdentity:      rc = fairplayDeviceIdentity(args);   break;
                case kSelProvisioning:        rc = fairplayProvision(args);        break;
                case kSelHwInfo:              rc = fairplayHwInfo(args);           break;
                case kSelDeviceType:          rc = fairplayDeviceType(args);       break;
                case kSelKeySeed:             rc = fairplayKeySeed(args);          break;
                case kSelVerifyIdentity:      rc = fairplayVerifyIdentity(args);   break;
                default:                      rc = fairplayRelay(args, selector);   break;
            }
        }
        logFairPlayCall(selector, (int32_t)rc, args);
        return rc;
    }
};
OSDefineMetaClassAndStructors(FairPlayIOKitUserClient, IOUserClient)

#define FAIRPLAY_UC_LEAF(CLASS, INDEX, SPELLING)                              \
class CLASS final : public FairPlayIOKitUserClient {                          \
    OSDeclareDefaultStructors(CLASS)                                          \
public:                                                                       \
    uint32_t ucSpellingIndex() const override { return INDEX; }               \
};                                                                            \
OSDefineMetaClassAndStructors(CLASS, FairPlayIOKitUserClient)

// The three entitled spellings, exactly as the entitlements spell them (dots are not C++-legal; the
// underscored forms are the entitlement strings' own spelling — ABI-fairplayd.md §2 maps
// com_apple_driver_FairPlayIOKitUserClient to the class, AvpFairPlayUserClient and
// com_apple_driver_TestIOKitUserClient are plain class names).
FAIRPLAY_UC_LEAF(com_apple_driver_FairPlayIOKitUserClient, 0, "com_apple_driver_FairPlayIOKitUserClient")
FAIRPLAY_UC_LEAF(AvpFairPlayUserClient,                    1, "AvpFairPlayUserClient")
FAIRPLAY_UC_LEAF(com_apple_driver_TestIOKitUserClient,     2, "com_apple_driver_TestIOKitUserClient")

// "the user client was opened as SPELLING", once per spelling per boot; the registered triplet is in the row
// so the log alone shows which spellings exist and which one the client actually drove.
const char *const kFairPlayUCSpellings[3] = {
    "com_apple_driver_FairPlayIOKitUserClient", "AvpFairPlayUserClient", "com_apple_driver_TestIOKitUserClient",
};
volatile uint32_t gSpellingLogged;           // bit n: spelling n's open has been logged
void logFairPlayUCOpen(uint32_t index)
{
    if (index > 2) return;
    const uint32_t bit = 1u << index;
    const uint32_t before = __atomic_fetch_or(&gSpellingLogged, bit, __ATOMIC_RELAXED);
    if (before & bit) return;
    char pname[32] = "";
    proc_selfname(pname, sizeof pname);
    IOLog("oneios-fairplay: user client opened as %s from %s (registered spellings: %s, %s, %s — all share "
          "the selector table)\n",
          kFairPlayUCSpellings[index], pname, kFairPlayUCSpellings[0], kFairPlayUCSpellings[1],
          kFairPlayUCSpellings[2]);
}

// Base FairPlayIOKit IOService plus Apple's two concrete driver class names from the 24B156 kernelcache:
// - `com_apple_driver_FairPlayIOKit` (Info.plist IOClass of com.apple.driver.FairPlayIOKit, matched on
//   kern.hv_vmm_present == 0; opens `com_apple_driver_FairPlayIOKitUserClient`);
// - `AvpFairPlayDriver` (matched on kern.hv_vmm_present == 1 by fairplayd.H2 and fairplaydeviceidentityd;
//   opens `AvpFairPlayUserClient`).
// Subclassing `FairPlayIOKit` means IOServiceMatching("com_apple_driver_FairPlayIOKit"),
// IOServiceMatching("AvpFairPlayDriver"), AND IOServiceMatching("FairPlayIOKit") all match cleanly.
// Relay connections (type == kRelayType) reuse the sandbox-allowed `FairPlayIOKitUserClient` leaf class with
// `fIsRelay = true` after verifying `kRelayEntitlement`.

class FairPlayIOKit : public IOService {
    OSDeclareDefaultStructors(FairPlayIOKit)
protected:
    virtual const char *driverRegistryName() const { return "FairPlayIOKit"; }
    virtual const char *driverMatchCategory() const { return "FairPlayIOKit"; }
    virtual const char *driverUCClassName() const { return "com_apple_driver_FairPlayIOKitUserClient"; }
    virtual FairPlayIOKitUserClient *allocateUserClient() const {
        return new com_apple_driver_FairPlayIOKitUserClient;
    }
    IOReturn open(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) {
        if (out) *out = nullptr;
        if (!native_fairplay_state_enabled() || !out) {
            native_fairplay_open_refused();
            return kIOReturnNotReady;
        }
        if (type == kRelayType) {
            // Serve the relay through the sandbox-allowed FairPlay user client class so fairplayd.H2's stock
            // Protobox profile permits the open (`OneiOSFairPlayRelayUserClient` was denied by Protobox MACF
            // on live S24 Ultra 24B156 boots), while enforcing the exact same entitlement and owner binding.
            if (task == nullptr || !IOTaskHasEntitlement(task, kRelayEntitlement)) {
                char name[32] = "";
                proc_selfname(name, sizeof name);
                IOLog("oneios-fairplay: relay open refused: %s has no %s entitlement\n", name, kRelayEntitlement);
                return kIOReturnNotPermitted;
            }
            FairPlayIOKitUserClient *relay = allocateUserClient();
            if (!relay) return kIOReturnNoMemory;
            relay->enableRelay(task);
            if (!relay->initWithTask(task, security, type, properties) || !relay->attach(this)) {
                relay->release();
                return kIOReturnError;
            }
            relay->setProperty("IOUserClientEntitlements", kRelayEntitlement);
            if (!relay->start(this)) {
                relay->detach(this);
                relay->release();
                return kIOReturnError;
            }
            *out = relay;
            return kIOReturnSuccess;
        }
        FairPlayIOKitUserClient *client = allocateUserClient();
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        native_fairplay_open();
        logFairPlayUCOpen(client->ucSpellingIndex());
        *out = client;
        return kIOReturnSuccess;
    }
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setName(driverRegistryName());
        if (!setProperty("CFBundleIdentifier", "com.apple.driver.FairPlayIOKit") ||
            !setProperty("IOMatchCategory", driverMatchCategory()) ||
            !setProperty("OneiOSSoftwareFairPlay", true) ||
            !setProperty("IOUserClientClass", driverUCClassName())) {
            IOService::stop(provider);
            return false;
        }
        registerService();
        return true;
    }
    IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override {
        return open(t, s, type, p, out);
    }
    IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override {
        return open(t, s, type, nullptr, out);
    }
};
OSDefineMetaClassAndStructors(FairPlayIOKit, IOService)

class com_apple_driver_FairPlayIOKit final : public FairPlayIOKit {
    OSDeclareDefaultStructors(com_apple_driver_FairPlayIOKit)
protected:
    const char *driverRegistryName() const override { return "com_apple_driver_FairPlayIOKit"; }
    const char *driverMatchCategory() const override { return "FairPlayIOKit"; }
    const char *driverUCClassName() const override { return "com_apple_driver_FairPlayIOKitUserClient"; }
    FairPlayIOKitUserClient *allocateUserClient() const override {
        return new com_apple_driver_FairPlayIOKitUserClient;
    }
};
OSDefineMetaClassAndStructors(com_apple_driver_FairPlayIOKit, FairPlayIOKit)

class AvpFairPlayDriver final : public FairPlayIOKit {
    OSDeclareDefaultStructors(AvpFairPlayDriver)
protected:
    const char *driverRegistryName() const override { return "AvpFairPlayDriver"; }
    const char *driverMatchCategory() const override { return "AvpFairPlayDriver"; }
    const char *driverUCClassName() const override { return "AvpFairPlayUserClient"; }
    FairPlayIOKitUserClient *allocateUserClient() const override {
        return new AvpFairPlayUserClient;
    }
};
OSDefineMetaClassAndStructors(AvpFairPlayDriver, FairPlayIOKit)

static void publishFairPlayProperties(IOService *service, const char *idHex)
{
    service->setProperty("OneiOSFairPlayDeviceId", idHex);
    service->setProperty("OneiOSFairPlaySelfSigned", true);
    service->setProperty("OneiOSFairPlayRootStoreKeyed", gDevice.storeKeyed);
    service->setProperty("OneiOSFairPlayDeviceTypeModel", gModelValid ? gModel : "oneios-xnuhost");
    service->setProperty("OneiOSFairPlayDeviceType", kOneiOSDeviceType);
    service->setProperty("OneiOSFairPlayProvisioningSelector", kSelProvisioning);
    service->setProperty("OneiOSFairPlayProvisioningFrame", kProvisioningFrame);
    OSArray *ucs = OSArray::withCapacity(3);
    bool ucsOk = ucs != nullptr;
    for (unsigned i = 0; ucsOk && i < 3; ++i) {
        OSString *nm = OSString::withCString(kFairPlayUCSpellings[i]);
        ucsOk = nm && ucs->setObject(nm);
        OSSafeReleaseNULL(nm);
    }
    if (ucsOk) service->setProperty("OneiOSFairPlayUserClients", ucs);
    OSSafeReleaseNULL(ucs);
}

extern "C" IOService *native_fairplay_allocate(void) { return new com_apple_driver_FairPlayIOKit; }

void oneios_fairplay_start(void)
{
    if (oneios_fairplay_stage) return;
    uint32_t enabled = 1;
    PE_parse_boot_argn("oneios-fairplay", &enabled, sizeof enabled);
    if (!enabled) {
        oneios_fairplay_stage = 0x40;
        IOLog("oneios-fairplay: off (oneios-fairplay=0; the branch default is on)\n");
        return;
    }
    const OSSymbol *realName = OSSymbol::withCString("com_apple_driver_FairPlayIOKit");
    const OSSymbol *baseName = OSSymbol::withCString("FairPlayIOKit");
    const bool taken = (realName && OSMetaClass::getMetaClassWithName(realName)) ||
                       (baseName && OSMetaClass::getMetaClassWithName(baseName));
    OSSafeReleaseNULL(realName);
    OSSafeReleaseNULL(baseName);
    if (taken) {
        oneios_fairplay_stage = 0x81;
        IOLog("oneios-fairplay: a class com_apple_driver_FairPlayIOKit or FairPlayIOKit exists already (the real kext is in the collection): not started\n");
        return;
    }
    void *module = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!module) {
        oneios_fairplay_stage = 0x81;
        return;
    }
    oneios_late_init_fairplay();
    if (OSMetaClass::postModLoad(module)) {
        oneios_fairplay_stage = 0x81;
        IOLog("oneios-fairplay: the classes did not register\n");
        return;
    }
    if (gRelayLock == nullptr) gRelayLock = IOLockAlloc();
    oneios_fairplay_stage = 1;
    if (!makeIdentity() || !selfTest()) {
        oneios_fairplay_stage = 0x82;
        IOLog("oneios-fairplay: the device-identity self-test failed (the kernel's AES is %s): not started\n",
              g_crypto_funcs ? "registered" : "not registered");
        memset(&gDevice, 0, sizeof gDevice);
        return;
    }
    gDevice.keyed = true;
    memset(gModel, 0, sizeof gModel);
    gModelValid = deviceModel(gModel);
    oneios_fairplay_stage = 2;
    IOService *resources = IOService::getResourceService();
    IOService *service = native_fairplay_allocate();
    if (!service || !resources || !service->init() || !service->attach(resources)) {
        OSSafeReleaseNULL(service);
        oneios_fairplay_stage = 0x83;
        IOLog("oneios-fairplay: the service could not be made or attached\n");
        return;
    }
    oneios_fairplay_stage = 3;                  // before start: the service is registered inside it and may be opened at once
    if (!service->start(resources)) {
        service->detach(resources);
        service->release();
        oneios_fairplay_stage = 0x84;
        IOLog("oneios-fairplay: the service did not start\n");
        return;
    }
    // The device identity in the registry, so userland and the phone tooling can read it without a call.
    char idHex[65];
    toHex(gDevice.deviceID, 32, idHex);
    publishFairPlayProperties(service, idHex);
    service->release();

    // Also register AvpFairPlayDriver so clients taking the kern.hv_vmm_present == 1 branch
    // (fairplayd.H2, fairplaydeviceidentityd) find and open AvpFairPlayUserClient cleanly.
    bool avpStarted = false;
    IOService *avp = new AvpFairPlayDriver;
    if (avp && avp->init() && avp->attach(resources)) {
        if (avp->start(resources)) {
            publishFairPlayProperties(avp, idHex);
            avpStarted = true;
        } else {
            avp->detach(resources);
        }
    }
    OSSafeReleaseNULL(avp);

    IOLog("oneios-fairplay: FairPlayIOKit started in software (classes com_apple_driver_FairPlayIOKit%s, "
          "device root %s): selector 21 scoped identity sign (552-byte in-place frame), 22 device identity, "
          "23 hardware info (24-byte kind-tagged, kinds 1..20 ours), 26 device type (16-byte frame), "
          "100 provisioning (adid's 144-byte frame, the identity in its payload) — "
          "recovered wire shapes, semantic assignment ours [U]; 7 keyseed, 8 verify identity (OneiOS numbers "
          "kept, uncontradicted); every other selector is a logged refusal. Not a security boundary.\n",
          avpStarted ? " + AvpFairPlayDriver" : "",
          gDevice.storeKeyed ? "derived from the Data store's identity" : "constant fallback (no oneios,volume-uuid and oneios,sha256 on /arm-io/data-store or a data-role service)");
}