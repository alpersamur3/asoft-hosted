// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel: the passcode of the iPhone Duo guest: AsoftPasscode.h joined to IOKit, the VFS and the kernel's
// crypto. NativeKeyStoreEvents.cpp's staged copy asks asoft_aks_method first for every AppleKeyStore selector;
// AsoftCredentialManager.inc (in that same staged copy) sends every AppleCredentialManager command to asoft_acm_command.
//
// With no passcode set, and always in a guest this is not on for, asoft_aks_method answers nothing and the component's
// own answers stand. On: the device tree's model is iPhone19,4 (the Duo), or asoft-passcode=1; asoft-passcode=0 is off.
//
// The record: /private/var/db/asoft-passcode.store on the guest's Data volume. It is there because erasing or moving
// the Duo's Data must erase or move the passcode with it, and it needs no new channel to the host. The first selector
// after the Data volume is mounted reads it.
//
// asoft-passcode-reset=1 (off by default) removes the passcode at that moment, and nothing else: the owner's way out.
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX)
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <libkern/copyio.h>
#include <libkern/crypto/aes.h>
#include <libkern/crypto/crypto_internal.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>

struct asoft_sha256 { SHA256_CTX c; };
#include "AsoftPasscode.h"

extern "C" {
vfs_context_t vfs_context_kernel(void);
void proc_selfname(char *buf, int size);
IOService *asoft_credentials_allocate(void);                            // AsoftCredentialManager.inc
void asoft_passcode_start(void);
void asoft_passcode_service(IOService *keystore);
bool asoft_aks_method(uint32_t selector, IOExternalMethodArguments *args, IOReturn *result);
uint64_t asoft_acm_open(void);
void asoft_acm_close(uint64_t owner);
IOReturn asoft_acm_command(uint64_t owner, IOExternalMethodArguments *args);
}

void asoft_sha256_init(asoft_sha256 *h) { SHA256_Init(&h->c); }
void asoft_sha256_update(asoft_sha256 *h, const void *p, size_t n) { SHA256_Update(&h->c, p, n); }
void asoft_sha256_final(asoft_sha256 *h, uint8_t out[32]) { SHA256_Final(out, &h->c); }
bool asoft_aes256_block(const uint8_t key[32], const uint8_t in[16], uint8_t out[16])
{
    static const uint8_t zero[AES_BLOCK_SIZE] = {};
    aes_encrypt_ctx ctx;
    const bool ok = g_crypto_funcs && !aes_encrypt_key(key, 32, &ctx) && !aes_encrypt_cbc(in, zero, 1, out, &ctx);
    asoft::wipe(&ctx, sizeof ctx);
    return ok;
}
void asoft_random(void *p, size_t n) { read_random(p, (u_int)n); }
uint64_t asoft_uptime_us()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / 1000;
}
void *asoft_alloc(size_t n)
{
    void *p = IOMallocData(n);
    if (p) memset(p, 0, n);
    return p;
}
void asoft_free(void *p, size_t n) { if (p) IOFreeData(p, n); }

static const char kFolder[] = "/private/var/db";
static const char kStore[] = "/private/var/db/asoft-passcode.store";

int asoft_store_read(unsigned slot, uint8_t *bytes)
{
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = nullptr;
    memset(bytes, 0, asoft::kSlotBytes);
    int error = vnode_open(kStore, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
    if (error == ENOENT) return 0;
    if (!error) {
        int resid = 0;                                                  // a file shorter than two slots: the rest stays zero
        error = vn_rdwr(UIO_READ, vp, (caddr_t)bytes, (int)asoft::kSlotBytes, (off_t)slot * asoft::kSlotBytes, UIO_SYSSPACE,
                        IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        vnode_close(vp, FREAD, ctx);
    }
    if (error) IOLog("asoft-passcode: %s: slot %u not read: errno %d\n", kStore, slot, error);
    return error ? -1 : 1;
}

bool asoft_store_write(unsigned slot, const uint8_t *bytes)
{
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = nullptr;
    int resid = 0;
    int error = vnode_open(kStore, FWRITE | O_CREAT | O_NOFOLLOW, 0600, 0, &vp, ctx);
    if (!error) {
        error = vn_rdwr(UIO_WRITE, vp, (caddr_t)const_cast<uint8_t *>(bytes), (int)asoft::kSlotBytes,
                        (off_t)slot * asoft::kSlotBytes, UIO_SYSSPACE, IO_NOAUTH | IO_UNIT, vfs_context_ucred(ctx), &resid,
                        vfs_context_proc(ctx));
        if (!error && resid) error = EIO;
        if (!error) error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
        if (!error && VNOP_IOCTL(vp, F_FULLFSYNC, nullptr, 0, ctx)) { }  // the volume's own flush; not every one answers it
        const int closed = vnode_close(vp, FWRITE, ctx);
        if (!error) error = closed;
    }
    if (error) IOLog("asoft-passcode: %s: slot %u not written: errno %d\n", kStore, slot, error);
    return !error;
}

namespace {
constexpr IOReturn kWrong = (IOReturn)0xe00002ce;                       // MobileKeyBag -3: iOS's "wrong passcode"
constexpr IOReturn kBlocked = (IOReturn)0xe007c008;                     // MobileKeyBag -14: refused by policy; SpringBoard reads the wait again
constexpr IOReturn kFailed = (IOReturn)0xe00002bc;
constexpr uint32_t kLockChanged = 0xe3ffd00d, kFirstUnlock = 0xe3ffd00f;   // com.apple.mobile.keybagd.lock_status, .first_unlock

// What the state selectors read, so that they never wait for a passcode being derived.
struct Shown { bool set, unlocked, ever, face; uint32_t failures, generation, grace; uint64_t blockedUntil; };

bool gOn;
IOLock *gOperation, *gShownLock, *gCredentialLock;                      // taken in this order, never the other way round
volatile bool gReady;                                                   // the record was read
[[clang::require_constant_initialization]] asoft::Passcode gPasscode;                                              // under gOperation
[[clang::require_constant_initialization]] asoft::Credentials gCredentials;                                        // under gCredentialLock
Shown gShown;                                                           // under gShownLock
IOService *gKeyStore;
uint64_t gOwner;

struct Hold {
    IOLock *lock;
    explicit Hold(IOLock *l) : lock(l) { IOLockLock(l); }
    ~Hold() { IOLockUnlock(lock); }
};

void show()
{
    const Shown now = {gPasscode.isSet(), gPasscode.unlocked(), gPasscode.everUnlocked(), gPasscode.faceOn(), gPasscode.failures(),
                       gPasscode.generation(), gPasscode.grace(), gPasscode.blockedUntil()};
    Hold hold(gShownLock);
    gShown = now;
}
Shown shown() { Hold hold(gShownLock); return gShown; }

void tell(uint32_t message)
{
    int32_t handle = 0;                                                 // the system keybag
    if (gKeyStore) gKeyStore->messageClients(message, &handle, sizeof handle);
}

bool dataMounted()
{
    vnode_t vp = nullptr;
    if (vnode_lookup(kFolder, 0, &vp, vfs_context_kernel())) return false;
    mount_t mp = vnode_mount(vp);
    const bool data = mp && !(vfs_flags(mp) & MNT_ROOTFS) && !vfs_isrdonly(mp);
    vnode_put(vp);
    return data;
}

// The record, read once. False while the Data volume is not there: nothing is known, the component's answers stand.
bool ready()
{
    if (gReady) return true;
    bool locked = false;
    {
        Hold hold(gOperation);
        if (gReady) return true;
        if (!dataMounted()) return false;
        gPasscode.load();
        char name[32] = "";
        proc_selfname(name, sizeof name);
        if (gPasscode.damaged) IOLog("asoft-passcode: %s holds no whole record: taken as no passcode\n", kStore);
        uint32_t reset = 0;
        if (PE_parse_boot_argn("asoft-passcode-reset", &reset, sizeof reset) && reset) {
            const bool had = gPasscode.isSet();
            const bool removed = gPasscode.remove();
            IOLog("asoft-passcode: asoft-passcode-reset=%u: %s\n", reset,
                  removed ? "the passcode was removed, no data was touched" : had ? "the passcode could NOT be removed" : "there was no passcode");
        }
        locked = gPasscode.isSet();
        if (locked) {
            IOLog("asoft-passcode: record read (asked by %s): a passcode is set, before the first unlock, %u wrong tries, %u s to wait\n",
                  name, gPasscode.failures(), gPasscode.backoff());
        } else {
            IOLog("asoft-passcode: record read (asked by %s): no passcode\n", name);
        }
        show();
        gReady = true;
    }
    if (locked) tell(kLockChanged);
    return true;
}

// A passcode as libaks sends it: the address and length in the caller's memory, of its bytes or (acm) of the external
// form of the AppleCredentialManager context that carries it. *length 0: none was given.
IOReturn fetch(uint64_t address, uint64_t size, bool acm, uint8_t *out, uint32_t *length)
{
    *length = 0;
    size = (uint32_t)size;
    if (!address || !size) return kIOReturnSuccess;
    if (!acm) {
        if (size > asoft::kMaxSecret) return kIOReturnBadArgument;
        if (copyin((user_addr_t)address, out, (vm_size_t)size)) return kIOReturnBadArgument;
        *length = (uint32_t)size;
        return kIOReturnSuccess;
    }
    uint8_t id[16];
    if (size != sizeof id || copyin((user_addr_t)address, id, sizeof id)) return kIOReturnBadArgument;
    Hold hold(gCredentialLock);
    if (gCredentials.passphrase(id, out, length)) return kIOReturnSuccess;
    IOLog("asoft-passcode: a credential context that is not known here was given\n");
    return kIOReturnBadArgument;
}

// The change is stored: under gOperation, so that no check of the old passcode is still under way.
bool commit()
{
    if (!gPasscode.commit()) return false;
    Hold hold(gCredentialLock);
    gCredentials.forget();
    return true;
}

// Room for the passcodes of one call, wiped when it ends.
struct Secrets {
    uint8_t *a, *b;
    uint32_t an = 0, bn = 0;
    Secrets() : a((uint8_t *)asoft_alloc(2 * asoft::kMaxSecret)), b(a ? a + asoft::kMaxSecret : nullptr) { }
    ~Secrets() { if (a) { asoft::wipe(a, 2 * asoft::kMaxSecret); asoft_free(a, 2 * asoft::kMaxSecret); } }
};

struct Der {                                                            // SET of SEQUENCE{UTF8String, INTEGER}, below 128 bytes
    uint8_t bytes[128] = {0x31, 0};
    uint32_t n = 2;
    void number(const char *key, uint64_t value)
    {
        uint8_t content[9];
        uint32_t length = 0, keyLength = (uint32_t)strlen(key);
        int byte = 7;
        while (byte > 0 && !(uint8_t)(value >> (8 * byte))) --byte;
        if ((uint8_t)(value >> (8 * byte)) & 0x80) content[length++] = 0;
        for (; byte >= 0; --byte) content[length++] = (uint8_t)(value >> (8 * byte));
        if (n + 6 + keyLength + length > sizeof bytes) return;
        bytes[n++] = 0x30; bytes[n++] = (uint8_t)(4 + keyLength + length);
        bytes[n++] = 0x0c; bytes[n++] = (uint8_t)keyLength;
        memcpy(bytes + n, key, keyLength); n += keyLength;
        bytes[n++] = 0x02; bytes[n++] = (uint8_t)length;
        memcpy(bytes + n, content, length); n += length;
        bytes[1] = (uint8_t)(n - 2);
    }
};

IOReturn answer(IOExternalMethodArguments *args, const void *data, uint32_t n)
{
    if (IOMemoryDescriptor *md = args->structureOutputDescriptor) {     // above 4 KiB: the caller's memory, wired around the write
        if (n > md->getLength()) return kIOReturnNoSpace;
        const IOReturn prepared = md->prepare();
        if (prepared != kIOReturnSuccess) return prepared;
        const IOByteCount written = n ? md->writeBytes(0, data, n) : 0;
        md->complete();
        if (written != n) return kIOReturnVMError;
        args->structureOutputDescriptorSize = n;
        return kIOReturnSuccess;
    }
    if (n > args->structureOutputSize || (n && !args->structureOutput)) return kIOReturnNoSpace;
    if (n) memcpy(args->structureOutput, data, n);
    args->structureOutputSize = n;
    return kIOReturnSuccess;
}

IOReturn state(IOExternalMethodArguments *args)
{
    const Shown s = shown();
    const uint64_t now = asoft::Passcode::seconds();
    Der der;
    der.number("ss", (s.unlocked ? 0 : 1) | (s.ever ? 4 : 0));
    der.number("sls", s.unlocked ? 0 : 1);
    der.number("sb", s.blockedUntil > now ? s.blockedUntil - now : 0);
    der.number("sfa", s.failures);
    static const char *const rest[] = {"sgs", "sas", "sgpe", "srcd", "sms", "bh"};
    for (const char *key : rest) der.number(key, 0);
    return answer(args, der.bytes, der.n);
}

// aks_set_configuration's DER: only the grace period is kept (reported back, not acted on: README).
void keepConfiguration(uint64_t address, uint64_t size)
{
    uint8_t der[512];
    size = (uint32_t)size;
    if (!address || !size || size > sizeof der || copyin((user_addr_t)address, der, (vm_size_t)size)) return;
    static const uint8_t key[4] = {0x0c, 2, 'g', 'p'};
    for (uint32_t i = 0; i + 6 < size; ++i) {
        if (memcmp(der + i, key, sizeof key) || der[i + 4] != 2) continue;
        const uint32_t length = der[i + 5];
        uint64_t value = 0;
        if (!length || length > 5 || i + 6 + length > size) break;
        for (uint32_t k = 0; k < length; ++k) value = value << 8 | der[i + 6 + k];
        if (value > 0x7fffffff) value = 0x7fffffff;
        Hold hold(gOperation);
        if (value != gPasscode.grace()) gPasscode.setGrace((uint32_t)value);
        show();
        break;
    }
    asoft::wipe(der, sizeof der);
}

IOReturn told(asoft::Verdict v, IOReturn blocked)
{
    switch (v) {
    case asoft::Verdict::ok: return kIOReturnSuccess;
    case asoft::Verdict::wrong: return kWrong;
    case asoft::Verdict::blocked: return blocked;
    default: return kIOReturnBadArgument;
    }
}

void note(const char *what, IOReturn rc)
{
    const Shown s = shown();
    char name[32] = "";
    proc_selfname(name, sizeof name);
    IOLog("asoft-passcode: %s by %s: 0x%x (%s, %s, %u wrong tries)\n", what, name, (uint32_t)rc, s.set ? "set" : "no passcode",
          s.unlocked ? "unlocked" : "locked", s.failures);
}
// Our own selector: the stand-in for the conclave of bioconvenienced (README, "The front camera"). In: {operation, a
// credential context's external form or zero}; out: {state, lockout reason, misses, 1 when this call brought the lockout}.
// Only a process with Apple's entitlement for the convenience unlock may call it.
constexpr uint32_t kFaceSelector = 0xa50f;
constexpr uint32_t kFlagFace = 0x20;                                    // configuration "cf": BiometricKit's "not disabled in AKS"
enum : uint32_t { kFaceState, kFaceOn, kFaceOff, kFaceDrop, kFaceUnlock, kFaceMiss };

bool faceAllowed() { return IOTaskHasEntitlement(current_task(), "com.apple.keystore.convenience-bio"); }

IOReturn face(IOExternalMethodArguments *args)
{
    if (!faceAllowed()) return kIOReturnNotPrivileged;
    if (!args->structureInput || args->structureInputSize != 20) return kIOReturnBadArgument;
    const uint8_t *in = (const uint8_t *)args->structureInput, *id = in + 4;
    const uint32_t operation = asoft::get32(in);
    static const char *const names[] = {"state", "front camera on", "front camera off", "front camera token dropped", "unlock by the front camera", "another face"};
    if (operation > kFaceMiss) return kIOReturnBadArgument;
    IOReturn rc = kIOReturnSuccess;
    bool brought = false;
    Secrets s;
    if (!s.a) return kIOReturnNoMemory;
    {
        Hold hold(gOperation);
        switch (operation) {
        case kFaceOn: {
            bool proved = false;
            {
                Hold credentials(gCredentialLock);
                proved = gCredentials.validated(id);
                if (!proved && !gCredentials.passphrase(id, s.a, &s.an)) rc = kIOReturnBadArgument;
            }
            if (!gPasscode.isSet()) rc = kIOReturnNotPermitted;
            if (rc == kIOReturnSuccess && !proved) rc = told(gPasscode.verify(s.a, s.an), kBlocked);
            if (rc == kIOReturnSuccess && !gPasscode.setFace(true)) rc = kFailed;
            break;
        }
        case kFaceOff: if (gPasscode.isSet() && !gPasscode.setFace(false)) rc = kFailed; break;
        case kFaceDrop: gPasscode.dropFace(); break;
        case kFaceUnlock: if (!gPasscode.unlockByFace()) rc = kIOReturnNotPermitted; break;
        case kFaceMiss: brought = gPasscode.missFace(); break;
        default: break;
        }
        show();
    }
    if (operation != kFaceState) note(names[operation], rc);
    if (operation == kFaceUnlock && rc == kIOReturnSuccess) tell(kLockChanged);
    if (rc != kIOReturnSuccess) return rc;
    uint8_t out[16];
    asoft::FaceLockout why;
    {
        Hold hold(gOperation);
        asoft::put32(out, (uint32_t)gPasscode.face(&why));
        asoft::put32(out + 4, (uint32_t)why);
        asoft::put32(out + 8, gPasscode.misses());
        asoft::put32(out + 12, brought);
    }
    return answer(args, out, sizeof out);
}
}  // namespace

// The selectors a passcode changes. False: the component answers, as without this file.
bool asoft_aks_method(uint32_t selector, IOExternalMethodArguments *args, IOReturn *result)
{
    if (!gOn || !ready()) return false;
    const bool set = shown().set;
    const uint64_t *in = args->scalarInput;
    const uint32_t count = in ? args->scalarInputCount : 0;
    switch (selector) {
    case 3: {                                                           // aks_save_bag: keybagd stores what it gets in systembag.kb
        // There is no keybag to save. Nothing reads this text back: keybagd loads its file only when selector 14 fails.
        static const char text[] = "asoft: no keybag, no secret; the passcode's verifier is in /private/var/db/asoft-passcode.store";
        if (count < 1) return false;
        bool ours = set && in[0] == 0;
        { Hold hold(gOperation); ours = ours || gPasscode.pending((uint32_t)in[0]) || (in[0] == 0 && gPasscode.changed()); }
        if (!ours) return false;
        *result = answer(args, text, sizeof text);
        return true;
    }
    case 4: {                                                           // aks_unload_bag: the component's success stands
        Hold hold(gOperation);
        if (count == 1 && gPasscode.pending((uint32_t)in[0])) gPasscode.drop();
        return false;
    }
    case 5: {                                                           // aks_set_system: {new bag, bag, passcode, length, acm}: the change is made
        if (count != 5) return false;
        IOReturn rc = kFailed;
        {
            Hold hold(gOperation);
            if (!gPasscode.pending((uint32_t)in[0])) return false;
            if (commit()) rc = kIOReturnSuccess;
            show();
        }
        note("change stored", rc);
        if (rc == kIOReturnSuccess) tell(kLockChanged);
        args->scalarOutputCount = 0;
        *result = rc;
        return true;
    }
    case 7:                                                             // aks_get_lock_state
        if (!set) return false;
        if (count != 1 || args->scalarOutputCount != 1 || !args->scalarOutput) { *result = kIOReturnBadArgument; return true; }
        { const Shown s = shown(); args->scalarOutput[0] = (s.unlocked ? 0 : 1) | (s.ever ? 4 : 0); }
        *result = kIOReturnSuccess;
        return true;
    case 17: case 35:                                                   // aks_get_device_state, aks_get_extended_device_state
        if (!set) return false;
        *result = count > 1 || args->scalarOutputCount ? kIOReturnBadArgument : state(args);
        return true;
    case 8: case 32: {                                                  // aks_lock_device, and the same without the grace period
        if (!set) return false;
        bool changed;
        { Hold hold(gOperation); changed = gPasscode.lock(); show(); }
        if (changed) { note("lock", kIOReturnSuccess); tell(kLockChanged); }
        *result = kIOReturnSuccess;
        return true;
    }
    case 9: case 42: {                                                  // aks_unlock_device {bag, passcode, length, acm}; aks_verify_password
        // With no passcode set the right one is the empty one. The component has no answer to selector 42 then, and
        // LocalAuthentication checks an empty passcode with it where a caller allows one.
        if (!set && selector == 9) return false;
        *result = kIOReturnBadArgument;
        uint8_t context[16];                                            // the context that is told that the passcode was right
        bool tells = false;
        Secrets s;
        if (!s.a) { *result = kIOReturnNoMemory; return true; }
        if (selector == 9) {
            if (count < 3 || (*result = fetch(in[1], in[2], count > 3 && (in[3] & 1), s.a, &s.an)) != kIOReturnSuccess) return true;
        } else {
            // {bag, memento, packed, length, acm}; packed: 2 | {length, bytes to a multiple of 4} twice: the passcode (or the
            // context that carries it, if acm), then the external form of the context the policies are evaluated in, or nothing.
            uint8_t head[8], second[4];
            const uint64_t size = count == 5 ? (uint32_t)in[3] : 0;
            if (size < sizeof head || !in[2] || copyin((user_addr_t)in[2], head, sizeof head) || asoft::get32(head) < 1) return true;
            const uint32_t length = asoft::get32(head + 4);
            if (length > size - sizeof head) return true;
            const uint64_t next = sizeof head + (((uint64_t)length + 3) & ~3ull);
            if (asoft::get32(head) > 1 && next + sizeof second <= size) {
                if (copyin((user_addr_t)(in[2] + next), second, sizeof second)) return true;
                const uint32_t given = asoft::get32(second);
                if (given > size - next - sizeof second || (given && given != sizeof context)) return true;
                if (given && copyin((user_addr_t)(in[2] + next + sizeof second), context, sizeof context)) return true;
                tells = given != 0;
            }
            if ((*result = fetch(in[2] + sizeof head, length, in[4] & 1, s.a, &s.an)) != kIOReturnSuccess) return true;
        }
        asoft::Verdict v;
        bool first = false;
        {
            Hold hold(gOperation);
            v = !gPasscode.isSet() ? (s.an ? asoft::Verdict::wrong : asoft::Verdict::ok)
                : selector == 9 ? gPasscode.unlock(s.a, s.an, &first) : gPasscode.verify(s.a, s.an);
            show();
            if (tells && v == asoft::Verdict::ok) { Hold credentials(gCredentialLock); gCredentials.validate(context); }
        }
        *result = told(v, selector == 9 ? kBlocked : kWrong);
        args->scalarOutputCount = 0;
        if (s.an) {
            note(selector == 9 ? "unlock" : "verify", *result);
            if (first) tell(kFirstUnlock);
            tell(kLockChanged);                                         // a wrong try changes the state too: the count and the wait
        }
        return true;
    }
    case 12:                                                            // aks_unlock_bag succeeds without a look at the passcode: not for the system's bag
        if (!set || count < 1 || in[0] != 0) return false;
        *result = kIOReturnBadArgument;
        return true;
    case 15: {                                                          // aks_change_secret: README, "The change"
        if (count != 12 || args->scalarOutputCount < 1 || !args->scalarOutput || in[0] != 0) return false;
        const bool acm = in[11] & 4, later = in[1] & 4;
        Secrets s;
        uint32_t handle = 0;
        IOReturn rc = s.a ? fetch(in[5], in[6], acm, s.b, &s.bn) : kIOReturnNoMemory;
        if (rc == kIOReturnSuccess && set) rc = fetch(in[3], in[4], acm, s.a, &s.an);
        const bool read = rc == kIOReturnSuccess;
        if (read) {
            Hold hold(gOperation);
            rc = told(gPasscode.prepare(s.a, s.an, s.b, s.bn, &handle), kWrong);
            if (rc == kIOReturnSuccess && !later) { rc = commit() ? kIOReturnSuccess : kFailed; handle = 0; }
            show();
        }
        note(!read ? "a change whose passcodes could not be read" : !s.bn ? "removal" : set ? "change" : "first passcode", rc);
        if (rc == kWrong || (rc == kIOReturnSuccess && !later)) tell(kLockChanged);
        args->scalarOutput[0] = handle;
        args->scalarOutputCount = 1;
        *result = rc;
        return true;
    }
    case 30:                                                            // aks_set_configuration {bag, DER, length}
        if (!set || count < 3) return false;
        keepConfiguration(in[1], in[2]);
        args->scalarOutputCount = 0;
        *result = kIOReturnSuccess;
        return true;
    case 31: {                                                          // aks_get_configuration
        if (!set) return false;
        const Shown s = shown();
        Der der;
        der.number("gp", s.grace);
        der.number("cpg", s.generation);
        if (s.face) der.number("cf", kFlagFace);
        *result = answer(args, der.bytes, der.n);
        if (*result == kIOReturnSuccess) args->scalarOutputCount = 0;
        return true;
    }
    case 173:                                                           // AKSIdentity.isConvenienceBioEnabled
        if (!set) return false;
        if (!faceAllowed()) { *result = kIOReturnNotPrivileged; return true; }
        if (count != 1 || args->scalarOutputCount != 1 || !args->scalarOutput) { *result = kIOReturnBadArgument; return true; }
        args->scalarOutput[0] = shown().face;
        *result = kIOReturnSuccess;
        return true;
    case kFaceSelector:
        *result = face(args);
        return true;
    case 105: {                                                         // aks_change_secret_epilogue: selector 5 or 15 did it all
        { Hold hold(gOperation); if (!gPasscode.changed()) return false; }
        args->scalarOutputCount = 0;
        *result = kIOReturnSuccess;
        return true;
    }
    default:
        return false;
    }
}

uint64_t asoft_acm_open(void)
{
    Hold hold(gCredentialLock);
    if (++gOwner == 1) {
        char name[32] = "";
        proc_selfname(name, sizeof name);
        IOLog("asoft-passcode: AppleCredentialManager: first client: %s\n", name);
    }
    return gOwner;
}

void asoft_acm_close(uint64_t owner)
{
    if (!owner) return;
    Hold hold(gCredentialLock);
    gCredentials.gone(owner);
}

// One line for each command and key that was refused, so that one run names all that is missing. The first 96 of them.
static void refused(const uint8_t *in, uint32_t length, int32_t rc)
{
    static char seen[96][44];                                           // the command, the key
    static uint32_t count;
    char what[44] = {(char)in[4]};
    asoft::Credentials::describe(in, length, what + 1);
    {
        Hold hold(gCredentialLock);
        for (uint32_t i = 0; i < count; ++i) if (!strncmp(seen[i] + 1, what + 1, sizeof what - 1) && seen[i][0] == what[0]) return;
        if (count == sizeof seen / sizeof *seen) return;
        memcpy(seen[count++], what, sizeof what);
    }
    char name[32] = "";
    proc_selfname(name, sizeof name);
    IOLog("asoft-passcode: AppleCredentialManager: command 0x%x%s%s from %s: %d%s\n", in[4], what[1] ? " " : "", what + 1, name, rc,
          rc == asoft::kAcmTransport ? " (not answered by this service)" : rc == asoft::kAcmNoData ? " (never set)" : "");
}

IOReturn asoft_acm_command(uint64_t owner, IOExternalMethodArguments *args)
{
    constexpr uint32_t kRoom = 4096;
    if (args->structureInputDescriptor || !args->structureInput || args->structureInputSize < 8) return asoft::kAcmTransport;
    uint8_t *out = (uint8_t *)asoft_alloc(kRoom);
    if (!out) return asoft::kAcmNoMemory;
    const uint8_t *in = (const uint8_t *)args->structureInput;
    const uint64_t given = args->structureOutputDescriptor ? args->structureOutputDescriptor->getLength() : args->structureOutputSize;
    uint32_t length = given < kRoom ? (uint32_t)given : kRoom;
    int32_t rc;
    { Hold hold(gCredentialLock); rc = gCredentials.command(owner, in, args->structureInputSize, out, &length); }
    if (!rc) rc = answer(args, out, length);
    asoft::wipe(out, kRoom);
    asoft_free(out, kRoom);
    if (rc) refused(in, args->structureInputSize, rc);
    return rc;
}

// Before the key store's service is published: whether this guest gets the feature at all.
void asoft_passcode_start(void)
{
    uint32_t on = 0;
    if (!PE_parse_boot_argn("asoft-passcode", &on, sizeof on)) {
        if (IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane)) {
            OSData *model = OSDynamicCast(OSData, root->getProperty("model"));
            on = model && model->getLength() == sizeof "iPhone19,4" && !memcmp(model->getBytesNoCopy(), "iPhone19,4", sizeof "iPhone19,4");
            root->release();
        }
    }
    if (!on) return;
    if (!asoft::selfTest()) { IOLog("asoft-passcode: the crypto test failed: no passcode in this guest\n"); return; }
    gOperation = IOLockAlloc();
    gShownLock = IOLockAlloc();
    gCredentialLock = IOLockAlloc();
    gOn = gOperation && gShownLock && gCredentialLock;
    if (!gOn) return;
    // keybagd's KBSaveKeyBag encrypts systembag.kb with a key it keeps in AppleEffaceableStorage unless the device tree says
    // there is none; without this property and without that driver every passcode change ends after selector 3.
    if (IORegistryEntry *defaults = IORegistryEntry::fromPath("/defaults", gIODTPlane)) {
        uint32_t one = 1;
        if (!defaults->getProperty("no-effaceable-storage")) defaults->setProperty("no-effaceable-storage", &one, sizeof one);
        defaults->release();
    }
}

// After it: the messages' sender, and the credential manager beside it.
void asoft_passcode_service(IOService *keystore)
{
    if (!gOn) return;
    gKeyStore = keystore;
    keystore->retain();                                                 // it is never stopped
    IOService *resources = IOService::getResourceService();
    IOService *service = asoft_credentials_allocate();
    const bool attached = service && resources && service->init() && service->attach(resources);
    const bool started = attached && service->start(resources);
    if (attached && !started) service->detach(resources);
    IOLog("asoft-passcode: on: passcodes can be set (%s); AppleCredentialManager %s. Not a security boundary.\n", kStore,
          started ? "started in software" : "did NOT start");
    OSSafeReleaseNULL(service);
}
#else   // macOS: no passcode here, the component answers as before
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
extern "C" {
void asoft_passcode_start(void);
void asoft_passcode_service(IOService *keystore);
bool asoft_aks_method(uint32_t selector, IOExternalMethodArguments *args, IOReturn *result);
}
void asoft_passcode_start(void) { }
void asoft_passcode_service(IOService *) { }
bool asoft_aks_method(uint32_t, IOExternalMethodArguments *, IOReturn *) { return false; }
#endif
