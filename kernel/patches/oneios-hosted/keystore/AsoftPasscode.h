// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel: the passcode of a guest with no Secure Enclave, the part that does not touch IOKit or the VFS.
//
// Three things, each used by OneiOSKeyStore.cpp (the AppleKeyStore selectors) and AsoftCredentialManager.inc (the
// AppleCredentialManager user client), and compiled as it is by hosttest/test_passcode.cpp on the PC:
//   Passcode      set, change, remove, verify, lock, unlock, the retry back-off, and its record in two slots of a file;
//   Credentials   the few AppleCredentialManager commands with which Settings and profiled hand a passcode around;
//   crypto        HMAC, PBKDF2, HKDF and AES-GCM over the kernel's SHA-256 and AES (the callers give those two).
//
// THIS IS NOT A SECURITY BOUNDARY (README.md): the guest's Data volume is not encrypted, so a passcode keeps people out
// of the user interface, not out of the file. What is stored is a salted PBKDF2-HMAC-SHA256 verifier, never the passcode.
// The class keys of OneiOSKeyStore.cpp do not depend on the passcode: setting, changing, removing or losing it leaves
// every wrapped key readable, by this kernel and by an older one.
//
// The formats were read from iOS 27.3 (24C69): libaks, keybagd, profiled, LocalAuthentication's ACMLib. No Apple code.
#ifndef ASOFT_PASSCODE_H
#define ASOFT_PASSCODE_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// What the including file provides.
struct asoft_sha256;                                                    // its definition: before this header
void asoft_sha256_init(asoft_sha256 *);
void asoft_sha256_update(asoft_sha256 *, const void *, size_t);
void asoft_sha256_final(asoft_sha256 *, uint8_t out[32]);
bool asoft_aes256_block(const uint8_t key[32], const uint8_t in[16], uint8_t out[16]);
void asoft_random(void *, size_t);
uint64_t asoft_uptime_us();                                            // never goes back, runs from this boot on
void *asoft_alloc(size_t);                                              // zeroed, or null
void asoft_free(void *, size_t);
// The record's file: two slots of kSlotBytes. read: 1 read, 0 there is no file, -1 an error. write: on the disk or false.
int asoft_store_read(unsigned slot, uint8_t *bytes);
bool asoft_store_write(unsigned slot, const uint8_t *bytes);

namespace asoft {

constexpr uint32_t kSlotBytes = 4096;
constexpr uint32_t kMaxSecret = 0x400;                                  // keybagd refuses a longer passcode itself

inline void wipe(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    while (n--) *b++ = 0;
}

inline bool same(const uint8_t *a, const uint8_t *b, size_t n)          // time does not depend on where they differ
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; ++i) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

inline uint32_t get32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
inline uint64_t get64(const uint8_t *p) { return get32(p) | (uint64_t)get32(p + 4) << 32; }
inline void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i)); }
inline void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

// ---- crypto ---------------------------------------------------------------------------------------------------------

struct Hmac {
    asoft_sha256 inner, outer;
    Hmac(const uint8_t *key, size_t length)
    {
        uint8_t k[64] = {}, pad[64];
        if (length > sizeof k) {
            asoft_sha256 h; asoft_sha256_init(&h); asoft_sha256_update(&h, key, length); asoft_sha256_final(&h, k);
        } else if (length) memcpy(k, key, length);
        for (int i = 0; i < 64; ++i) pad[i] = k[i] ^ 0x36;
        asoft_sha256_init(&inner); asoft_sha256_update(&inner, pad, 64);
        for (int i = 0; i < 64; ++i) pad[i] = k[i] ^ 0x5c;
        asoft_sha256_init(&outer); asoft_sha256_update(&outer, pad, 64);
        wipe(k, sizeof k); wipe(pad, sizeof pad);
    }
    ~Hmac() { wipe(&inner, sizeof inner); wipe(&outer, sizeof outer); }
    void sum(const uint8_t *a, size_t an, const uint8_t *b, size_t bn, uint8_t out[32]) const
    {
        asoft_sha256 h = inner;
        if (an) asoft_sha256_update(&h, a, an);
        if (bn) asoft_sha256_update(&h, b, bn);
        asoft_sha256_final(&h, out);
        h = outer;
        asoft_sha256_update(&h, out, 32);
        asoft_sha256_final(&h, out);
    }
};

// PBKDF2-HMAC-SHA256, one block (32 bytes).
inline void pbkdf2(const uint8_t *secret, size_t length, const uint8_t *salt, size_t salted, uint32_t rounds, uint8_t out[32])
{
    static const uint8_t one[4] = {0, 0, 0, 1};
    const Hmac mac(secret, length);
    uint8_t u[32];
    mac.sum(salt, salted, one, 4, u);
    memcpy(out, u, 32);
    for (uint32_t i = 1; i < rounds; ++i) {
        mac.sum(u, 32, nullptr, 0, u);
        for (int k = 0; k < 32; ++k) out[k] ^= u[k];
    }
    wipe(u, sizeof u);
}

// HKDF-SHA256, one block (32 bytes).
inline void hkdf(const uint8_t *ikm, size_t length, const uint8_t *salt, size_t salted, const char *info, uint8_t out[32])
{
    static const uint8_t one = 1;
    uint8_t prk[32];
    { const Hmac extract(salt, salted); extract.sum(ikm, length, nullptr, 0, prk); }
    { const Hmac expand(prk, sizeof prk); expand.sum((const uint8_t *)info, strlen(info), &one, 1, out); }
    wipe(prk, sizeof prk);
}

struct Gcm {
    uint8_t key[32], h[16], j0[16], y[16];
    bool ok;
    Gcm(const uint8_t k[32], const uint8_t *iv, size_t length)
    {
        static const uint8_t zero[16] = {};
        memcpy(key, k, 32);
        memset(j0, 0, 16);
        memset(y, 0, 16);
        ok = asoft_aes256_block(key, zero, h);
        if (length == 12) { memcpy(j0, iv, 12); j0[15] = 1; return; }
        hash(iv, length);
        lengths(0, length);
        memcpy(j0, y, 16);
        memset(y, 0, 16);
    }
    ~Gcm() { wipe(this, sizeof *this); }
    void block(const uint8_t *b)                                        // y = (y ^ b) * h in GF(2^128), bit by bit: a passcode is short
    {
        uint8_t z[16] = {}, v[16];
        memcpy(v, h, 16);
        for (int i = 0; i < 16; ++i) y[i] ^= b[i];
        for (int i = 0; i < 128; ++i) {
            const uint8_t take = (uint8_t)-(y[i / 8] >> (7 - i % 8) & 1);
            for (int k = 0; k < 16; ++k) z[k] ^= v[k] & take;
            const uint8_t low = (uint8_t)-(v[15] & 1);
            for (int k = 15; k > 0; --k) v[k] = (uint8_t)(v[k] >> 1 | v[k - 1] << 7);
            v[0] = (uint8_t)(v[0] >> 1 ^ (0xe1 & low));
        }
        memcpy(y, z, 16);
        wipe(z, 16); wipe(v, 16);
    }
    void hash(const uint8_t *p, size_t n)
    {
        for (; n; ) {
            uint8_t b[16] = {};
            const size_t take = n < 16 ? n : 16;
            memcpy(b, p, take); block(b); p += take; n -= take;
        }
    }
    void lengths(uint64_t a, uint64_t c)
    {
        uint8_t b[16];
        a *= 8; c *= 8;
        for (int i = 0; i < 8; ++i) { b[i] = (uint8_t)(a >> (56 - 8 * i)); b[8 + i] = (uint8_t)(c >> (56 - 8 * i)); }
        block(b);
    }
    void counter(const uint8_t *in, uint8_t *out, size_t n)
    {
        uint8_t c[16], s[16];
        memcpy(c, j0, 16);
        for (size_t at = 0; at < n; at += 16) {
            for (int i = 15; i >= 12 && ++c[i] == 0; --i) { }
            ok = asoft_aes256_block(key, c, s) && ok;
            for (size_t i = 0; i < 16 && at + i < n; ++i) out[at + i] = in[at + i] ^ s[i];
        }
        wipe(s, 16);
    }
    void tag(const uint8_t *cipher, size_t n, uint8_t out[16])
    {
        uint8_t s[16];
        memset(y, 0, 16);
        hash(cipher, n);
        lengths(0, n);
        ok = asoft_aes256_block(key, j0, s) && ok;
        for (int i = 0; i < 16; ++i) out[i] = y[i] ^ s[i];
    }
};

// ACMLib's transport encryption, version 2: 0x02 | 16-byte IV | AES-256-GCM text | 16-byte tag, no associated data,
// under HKDF-SHA256(the context's seed, salt the context's 16-byte external form, info "acm_transport").
constexpr uint32_t kTransportExtra = 0x21;

inline bool transportSeal(const uint8_t seed[32], const uint8_t id[16], const uint8_t *plain, uint32_t n, uint8_t *out)
{
    uint8_t key[32];
    hkdf(seed, 32, id, 16, "acm_transport", key);
    out[0] = 2;
    asoft_random(out + 1, 16);
    Gcm gcm(key, out + 1, 16);
    gcm.counter(plain, out + 17, n);
    gcm.tag(out + 17, n, out + 17 + n);
    wipe(key, sizeof key);
    return gcm.ok;
}

inline bool transportOpen(const uint8_t seed[32], const uint8_t id[16], const uint8_t *in, uint32_t n, uint8_t *out)
{
    if (n < kTransportExtra || in[0] != 2) return false;
    uint8_t key[32], tag[16];
    hkdf(seed, 32, id, 16, "acm_transport", key);
    n -= kTransportExtra;
    Gcm gcm(key, in + 1, 16);
    gcm.tag(in + 17, n, tag);
    const bool good = same(tag, in + 17 + n, 16) && gcm.ok;
    if (good) gcm.counter(in + 17, out, n);
    wipe(key, sizeof key);
    return good && gcm.ok;
}

// ---- the passcode ---------------------------------------------------------------------------------------------------

enum class Verdict { ok, wrong, blocked, bad };

// Unlocking with the front camera (README, "The front camera"). What the conclave of a real Duo answers, in its own order.
enum class Face : uint32_t { disabled, noToken, ready, lockedOut };
enum class FaceLockout : uint32_t { consecutiveFailures, systemLockout, spoofSuspected, passcodeLockout, reauthTimeout, none = 0xff };

struct Record {
    bool set, face;                                                     // face: turned on in Settings, with the passcode
    uint32_t rounds, failures, generation, grace;
    uint8_t salt[32], verifier[32];
};

// The time a further try is refused after `failures` wrong ones: the table Apple publishes for iOS (Platform Security,
// "Passcodes and passwords": 4 tries 1 minute, 5, 15, 60 minutes, 3 hours, 8 hours). iOS's tenth, the device disabled for
// good, is not taken over: this service never reports a limit, so nothing the guest does erases or bars the Data store.
inline uint32_t backoffSeconds(uint32_t failures)
{
    static const uint32_t table[] = {60, 300, 900, 3600, 10800, 28800};
    if (failures < 4) return 0;
    return table[failures - 4 < 5 ? failures - 4 : 5];
}

class Passcode {
public:
    bool loaded = false, damaged = false;

    // Reads the record once. A guest whose store has none (every store made before this feature) has no passcode.
    // True: a passcode is set, and the guest is before its first unlock.
    bool load()
    {
        uint8_t *slot = (uint8_t *)asoft_alloc(kSlotBytes);
        fRecord = Record{};
        fSequence = 0;
        bool any = false, bad = false;
        for (unsigned i = 0; slot && i < 2; ++i) {
            const int got = asoft_store_read(i, slot);
            Record r;
            uint64_t sequence = 0;
            if (got == 0) continue;
            if (got < 0 || !decode(slot, &r, &sequence)) { bad = bad || got < 0 || !blank(slot); continue; }
            if (!any || sequence > fSequence) { fRecord = r; fSequence = sequence; }
            any = true;
        }
        if (slot) { wipe(slot, kSlotBytes); asoft_free(slot, kSlotBytes); }
        damaged = bad && !any;
        fUnlocked = fEver = !fRecord.set;
        fToken = false;                                                 // a restart asks for the passcode first
        fMisses = 0;
        fBlockedUntil = fRecord.set ? seconds() + backoffSeconds(fRecord.failures) : 0;   // the wait starts again with each boot
        loaded = true;
        return fRecord.set;
    }

    bool isSet() const { return fRecord.set; }
    bool unlocked() const { return fUnlocked; }
    bool everUnlocked() const { return fEver; }
    bool changed() const { return fChanged; }                           // a change was committed in this boot
    uint32_t failures() const { return fRecord.failures; }
    uint32_t generation() const { return fRecord.generation; }
    uint32_t grace() const { return fRecord.grace; }
    uint64_t blockedUntil() const { return fBlockedUntil; }             // seconds of asoft_uptime_us
    static uint64_t seconds() { return asoft_uptime_us() / 1000000; }
    uint32_t backoff() const { const uint64_t now = seconds(); return fBlockedUntil > now ? (uint32_t)(fBlockedUntil - now) : 0; }

    // The count goes to the disk before the answer is known, so a guest stopped at the wrong moment cannot win a try.
    Verdict verify(const uint8_t *secret, uint32_t length)
    {
        if (!fRecord.set || length > kMaxSecret) return Verdict::bad;
        if (backoff()) return Verdict::blocked;
        if (!length) return Verdict::wrong;                             // not a try: iOS asks this way whether one is needed
        if (fRecord.failures < 0xffff) ++fRecord.failures;
        save();
        uint8_t got[32];
        pbkdf2(secret, length, fRecord.salt, sizeof fRecord.salt, fRecord.rounds, got);
        const bool match = same(got, fRecord.verifier, sizeof got);
        wipe(got, sizeof got);
        if (!match) { fBlockedUntil = seconds() + backoffSeconds(fRecord.failures); return Verdict::wrong; }
        fRecord.failures = 0;
        fBlockedUntil = 0;
        save();
        return Verdict::ok;
    }

    // True in *first when this is the first unlock of this boot.
    Verdict unlock(const uint8_t *secret, uint32_t length, bool *first)
    {
        const Verdict v = verify(secret, length);
        *first = v == Verdict::ok && !fEver;
        if (v == Verdict::ok) { fUnlocked = fEver = true; arm(); }
        return v;
    }

    // ---- the front camera: a flag in the record, and a token in memory that only the passcode gives
    bool faceOn() const { return fRecord.set && fRecord.face; }
    Face face(FaceLockout *why) const
    {
        *why = FaceLockout::none;
        if (!faceOn()) return Face::disabled;
        if (backoff()) *why = FaceLockout::passcodeLockout;
        else if (fMisses >= kMostMisses) *why = FaceLockout::consecutiveFailures;
        else if (fToken && seconds() - fTokenAt >= kTokenSeconds) *why = FaceLockout::reauthTimeout;
        if (*why != FaceLockout::none) return Face::lockedOut;
        return fToken && fEver ? Face::ready : Face::noToken;
    }
    uint32_t misses() const { return fMisses; }
    // The caller (the key store) has just seen the passcode proved, by verify or by a context that did.
    bool setFace(bool on)
    {
        if (!fRecord.set) return false;
        const bool before = fRecord.face;
        fRecord.face = on;
        if (before != on && !save()) { fRecord.face = before; return false; }
        dropFace();
        if (on) arm();
        return true;
    }
    void dropFace() { fToken = false; fMisses = 0; }
    bool unlockByFace()                                                 // after a match only; never the first unlock of a start
    {
        FaceLockout why;
        if (face(&why) != Face::ready) return false;
        fUnlocked = true;
        fMisses = 0;
        return true;
    }
    bool missFace()                                                     // somebody else's face. True: this one brought the lockout
    {
        FaceLockout why;
        if (face(&why) != Face::ready) return false;
        return ++fMisses >= kMostMisses;
    }

    bool lock()                                                         // true when it was not locked
    {
        if (!fRecord.set || !fUnlocked) return false;
        fUnlocked = false;
        return true;
    }

    // keybagd's change: prepare (aks_change_secret), then, unless it is a single-phase one, commit (aks_set_system).
    // Nothing is stored before commit. An empty new secret removes the passcode.
    Verdict prepare(const uint8_t *old, uint32_t oldLength, const uint8_t *now, uint32_t nowLength, uint32_t *handle)
    {
        fPending = false;
        if (nowLength > kMaxSecret) return Verdict::bad;
        if (fRecord.set) {
            const Verdict v = verify(old, oldLength);
            if (v != Verdict::ok) return v;
        }
        fNext = Record{};
        fNext.set = nowLength != 0;
        fNext.grace = fRecord.grace;
        fNext.face = fNext.set && fRecord.set && fRecord.face;
        if (fNext.set) {
            // iOS files a passcode's kind under a generation it counts itself: 0 for the first, one more for each change.
            fNext.generation = fRecord.set ? fRecord.generation + 1 : 0;
            fNext.rounds = calibrate();
            asoft_random(fNext.salt, sizeof fNext.salt);
            pbkdf2(now, nowLength, fNext.salt, sizeof fNext.salt, fNext.rounds, fNext.verifier);
        }
        fPending = true;
        fHandle = fHandle >= kFirstHandle && fHandle < kFirstHandle + 0xffff ? fHandle + 1 : kFirstHandle;
        *handle = fHandle;
        return Verdict::ok;
    }
    bool pending(uint32_t handle) const { return fPending && handle == fHandle; }
    void drop() { fPending = false; wipe(&fNext, sizeof fNext); }
    bool commit()
    {
        if (!fPending) return false;
        const Record before = fRecord;
        fRecord = fNext;
        if (!save()) { fRecord = before; return false; }                // the old passcode stays
        save();                                                         // the other slot too: the old verifier is gone
        drop();
        fUnlocked = fEver = true;
        dropFace();                                                     // the token is of the old passcode: the new one is asked once
        fBlockedUntil = 0;
        fChanged = true;
        return true;
    }
    bool setGrace(uint32_t value) { fRecord.grace = value; return save(); }

    bool remove()                                                       // the owner's way out: asoft-passcode-reset=1
    {
        if (!fRecord.set) return false;
        fNext = Record{};
        fPending = true;
        return commit();
    }

    static void encode(uint8_t *slot, const Record &r, uint64_t sequence)
    {
        memset(slot, 0, kSlotBytes);
        memcpy(slot, kMagic, 8);
        put32(slot + 8, 1);                                             // the format
        put32(slot + 12, (uint32_t)r.set | (uint32_t)r.face << 1);
        put64(slot + 16, sequence);
        put32(slot + 24, r.rounds);
        put32(slot + 28, r.failures);
        put32(slot + 32, r.generation);
        put32(slot + 36, r.grace);
        memcpy(slot + 64, r.salt, 32);
        memcpy(slot + 96, r.verifier, 32);
        digest(slot, slot + kSlotBytes - 32);
    }
    static bool decode(const uint8_t *slot, Record *r, uint64_t *sequence)
    {
        uint8_t sum[32];
        digest(slot, sum);
        if (memcmp(slot, kMagic, 8) || get32(slot + 8) != 1 || !same(sum, slot + kSlotBytes - 32, 32)) return false;
        *r = Record{};
        r->set = get32(slot + 12) & 1;
        r->face = r->set && (get32(slot + 12) & 2);
        r->rounds = get32(slot + 24);
        r->failures = get32(slot + 28);
        r->generation = get32(slot + 32);
        r->grace = get32(slot + 36);
        memcpy(r->salt, slot + 64, 32);
        memcpy(r->verifier, slot + 96, 32);
        *sequence = get64(slot + 16);
        return !r->set || (r->rounds && r->rounds <= kMostRounds);
    }

private:
    static constexpr uint32_t kFirstHandle = 0x0a500001;                // keybagd wants neither 0 nor -1
    static constexpr uint32_t kFewestRounds = 20000, kMostRounds = 2000000, kTargetUs = 100000;
    static constexpr const char *kMagic = "asoftPC1";
    static constexpr uint32_t kMostMisses = 5, kTokenSeconds = 48 * 3600;    // Apple's numbers for Face ID: 5 tries, 48 hours
    Record fRecord{}, fNext{};
    uint64_t fSequence = 0, fBlockedUntil = 0;
    uint32_t fHandle = 0;
    bool fUnlocked = true, fEver = true, fPending = false, fChanged = false, fToken = false;
    uint32_t fMisses = 0;
    uint64_t fTokenAt = 0;

    void arm() { fMisses = 0; fToken = faceOn(); fTokenAt = seconds(); }

    static void digest(const uint8_t *slot, uint8_t out[32])
    {
        asoft_sha256 h;
        asoft_sha256_init(&h);
        asoft_sha256_update(&h, slot, kSlotBytes - 32);
        asoft_sha256_final(&h, out);
    }
    static bool blank(const uint8_t *slot)
    {
        for (uint32_t i = 0; i < kSlotBytes; ++i) if (slot[i]) return false;
        return true;
    }
    // About a tenth of a second on this device.
    static uint32_t calibrate()
    {
        uint8_t out[32];
        const uint32_t probe = 5000;
        const uint64_t from = asoft_uptime_us();
        pbkdf2((const uint8_t *)"asoft", 5, (const uint8_t *)"asoft", 5, probe, out);
        const uint64_t took = asoft_uptime_us() - from;
        const uint64_t rounds = took ? (uint64_t)probe * kTargetUs / took : kMostRounds;
        return rounds < kFewestRounds ? kFewestRounds : rounds > kMostRounds ? kMostRounds : (uint32_t)rounds;
    }
    // Always over the older of the two slots: the newer one is whole until this one is on the disk.
    bool save()
    {
        uint8_t *slot = (uint8_t *)asoft_alloc(kSlotBytes);
        if (!slot) return false;
        encode(slot, fRecord, fSequence + 1);
        const bool ok = asoft_store_write((unsigned)((fSequence + 1) & 1), slot);
        wipe(slot, kSlotBytes);
        asoft_free(slot, kSlotBytes);
        if (ok) ++fSequence;
        return ok;
    }
};

// ---- AppleCredentialManager -----------------------------------------------------------------------------------------

// Contexts live in memory only, by a random 16-byte id that is also their external form. So do the environment variables
// iOS writes: LocalAuthentication's storage, kept until the restart. Stolen Device Protection is never on (its "ratchet" is
// idle), there is no biometric credential, and a policy that wants the passcode is satisfied only in a context with which
// the key store itself checked the right one (validate). A command or key not known here answers what ACMLib itself
// answers without the service (-5), so the rest of iOS takes the paths it took before; describe() names it for the log.
constexpr int32_t kAcmNoContext = -2, kAcmBad = -3, kAcmNoMemory = -4, kAcmTransport = -5, kAcmNoData = -7, kAcmNotAvailable = -14,
                  kAcmNoSpace = -20;

class Credentials {
public:
    static constexpr uint32_t kSecurePassphrase = 5, kPassphrase = 7, kRatchetOptions = 9, kSeed = 13, kEncryption = 14;
    static constexpr uint32_t kMaxContexts = 512, kMaxItems = 16, kMaxData = 0xe00, kMaxVariables = 48, kMaxVariable = 128;
    static constexpr uint32_t kRatchetEnabled = 0x2b, kPools = 0x45, kUptime = 0x47;    // environment variables with an answer of their own

    // One command of a client (`owner`: any non-zero number that is its own). *outLength: the room, then the answer's length.
    int32_t command(uint64_t owner, const uint8_t *in, uint32_t length, uint8_t *out, uint32_t *outLength)
    {
        const uint32_t room = *outLength;
        *outLength = 0;
        if (length < 8 || get32(in) != kMagic || in[7] != 2) return kAcmTransport;
        const uint8_t code = in[4];
        Reader r{in + 8, length - 8};
        switch (code) {
        case 0x01: case 0x24: case 0x34: {                              // create: id | log level | tracking number
            const uint32_t n = code == 1 ? 17 : 21;
            if (room < n) return kAcmBad;
            Context *c = add(owner);
            if (!c) return kAcmNoMemory;
            memcpy(out, c->id, 16);
            out[16] = kLogLevel;
            if (n == 21) put32(out + 17, c->tracking);
            *outLength = n;
            return 0;
        }
        case 0x12: case 0x25: {                                         // from an external form: exists | log level | tracking number
            const uint32_t n = code == 0x12 ? 5 : 9;
            const uint8_t *id = r.take(16);
            if (!id || room < n) return kAcmBad;
            Context *c = find(id);
            if (c && !attach(c, owner)) return kAcmNoMemory;
            put32(out, c != nullptr);
            out[4] = kLogLevel;
            if (n == 9) put32(out + 5, c ? c->tracking : 0);
            *outLength = n;
            return 0;
        }
        case 0x13: { const uint8_t *id = r.take(16); return id && find(id) ? 0 : kAcmBad; }     // its external form was taken
        case 0x02: {
            const uint8_t *id = r.take(16);
            Context **c = id ? slot(id) : nullptr;
            if (!c) return kAcmBad;
            destroy(c);
            return 0;
        }
        case 0x28: return setData(r);
        case 0x29: return getData(r, out, room, outLength);
        case 0x35: {                                                    // 1 | from | to | type | property
            uint32_t version = 0, type = 0, property = 0;
            const bool head = r.number(&version);
            const uint8_t *from = r.take(16), *to = r.take(16);
            if (!head || version != 1 || !from || !to || !r.number(&type) || !r.number(&property) || property) return kAcmBad;
            Context *a = find(from), *b = find(to);
            if (!a || !b || type == kSeed) return kAcmBad;
            const Item *item = a->item(type);
            return item ? store(b, type, item->data, item->length) : kAcmNoData;
        }
        case 0x03: return verifyPolicy(r, out, room, outLength);
        case 0x04: {                                                    // context | credential type | scope: is there one?
            uint32_t type = 0, scope = 0;
            const uint8_t *id = r.take(16);
            if (!id || !r.number(&type) || !r.number(&scope) || room < 4) return kAcmBad;
            const Context *c = find(id);
            put32(out, c && type == kPasscodeValidated && c->validated);
            *outLength = 4;
            return 0;
        }
        case 0x09: {                                                    // context | credential type | scope: remove them
            uint32_t type = 0, scope = 0;
            const uint8_t *id = r.take(16);
            if (!id || !r.number(&type) || !r.number(&scope)) return kAcmBad;
            Context *c = find(id);
            if (!c) return kAcmNoContext;
            if (type == kPasscodeValidated) c->validated = false;       // the only credential a context can have here
            return 0;
        }
        case 0x19: return getVariable(r, out, room, outLength);
        case 0x2c: return setVariable(r);
        case 0x33: return control(r, out, room, outLength);
        default: return kAcmTransport;
        }
    }

    // The passcode a context carries, for the key store. False: no such context. *length 0: it carries none.
    bool passphrase(const uint8_t *id, uint8_t *out, uint32_t *length)
    {
        Context *c = find(id);
        *length = 0;
        if (!c) return false;
        const Item *item = c->item(kPassphrase);
        if (!item) item = c->item(kSecurePassphrase);
        if (!item) return true;
        if (item->length > kMaxSecret) return false;
        if (item->length) memcpy(out, item->data, item->length);
        *length = item->length;
        return true;
    }

    // The key store found the passcode right that this context carries: what policies ask for. Not a client's to say.
    void validate(const uint8_t *id) { if (Context *c = find(id)) c->validated = true; }
    bool validated(const uint8_t *id) { const Context *c = find(id); return c && c->validated; }
    // The passcode changed: whoever proved the old one proved nothing.
    void forget() { for (Context *c : fContexts) if (c) c->validated = false; }

    // What a command was about, for one log line per command and key: a variable, a control code, a policy's name.
    static void describe(const uint8_t *in, uint32_t length, char key[40])
    {
        key[0] = 0;
        if (length < 8) return;
        Reader r{in + 8, length - 8};
        uint32_t a = 0, b = 0;
        switch (in[4]) {
        case 0x19: case 0x2c: if (r.number(&a)) label(key, "variable ", a); return;
        case 0x1a: if (r.number(&a)) label(key, "code ", a); return;
        case 0x05: case 0x06: if (r.take(16) && r.number(&a)) label(key, "credential ", a); return;
        case 0x28: case 0x29: if (r.take(16) && r.number(&a)) label(key, "data ", a); return;
        case 0x33:
            if (!r.take(16) || !parameters(r) || !r.number(&a) || !r.number(&a) || !r.number(&b)) return;
            label(key, "code ", a); label(key, " operation ", b);
            return;
        case 0x03: {
            const char *name = r.take(16) ? text(r) : nullptr;
            uint32_t n = 0;
            for (; name && name[n] && n < 39; ++n) key[n] = name[n] > ' ' && name[n] < 127 ? name[n] : '?';
            key[n] = 0;
            return;
        }
        default: return;
        }
    }

    // A client went away: contexts nobody holds any more go with it.
    void gone(uint64_t owner)
    {
        for (Context *&c : fContexts) {
            if (!c) continue;
            bool held = false, mine = false;
            for (uint32_t i = 0; i < c->ownerRoom; ++i) {
                if (c->owners[i] == owner) { c->owners[i] = 0; mine = true; }
                else held = held || c->owners[i];
            }
            if (mine && !held) destroy(&c);
        }
    }
    uint32_t count() const { uint32_t n = 0; for (Context *c : fContexts) n += c != nullptr; return n; }

private:
    static constexpr uint32_t kMagic = 0x53435244;                      // "DRCS" in memory
    static constexpr uint8_t kLogLevel = 70;                            // ACMLib logs errors only
    static constexpr uint32_t kPasscodeValidated = 1, kBiometryMatched = 3;              // credentials and requirements share these numbers
    static constexpr uint32_t kUnsatisfied = 1, kSatisfied = 2;
    static constexpr uint32_t kRatchetAnswer = 0x200;                   // LocalAuthentication takes no other length
    struct Item { uint32_t type, length; uint64_t changed; uint8_t *data; };
    struct Variable { uint32_t which, length; uint8_t data[kMaxVariable]; };    // length 0: free
    struct Context {
        uint8_t id[16], seed[32];
        uint32_t tracking, ownerRoom;
        bool validated;                                                 // the passcode was checked with this context, and right
        uint64_t *owners;
        Item items[kMaxItems];                                          // type 0: free
        Item *item(uint32_t type) { for (Item &i : items) if (i.type == type) return &i; return nullptr; }
    };
    struct Reader {
        const uint8_t *p; uint32_t left;
        const uint8_t *take(uint32_t n) { if (n > left) return nullptr; const uint8_t *q = p; p += n; left -= n; return q; }
        bool number(uint32_t *v) { const uint8_t *q = take(4); if (q) *v = get32(q); return q != nullptr; }
    };
    Context *fContexts[kMaxContexts] = {};
    uint32_t fTracking = 0;
    Variable fVariables[kMaxVariables] = {};

    Context **slot(const uint8_t *id)
    {
        for (Context *&c : fContexts) if (c && same(c->id, id, 16)) return &c;
        return nullptr;
    }
    Context *find(const uint8_t *id) { Context **c = slot(id); return c ? *c : nullptr; }
    Context *add(uint64_t owner)
    {
        for (Context *&c : fContexts) {
            if (c) continue;
            Context *made = (Context *)asoft_alloc(sizeof(Context));
            if (!made) return nullptr;
            asoft_random(made->id, 16);
            asoft_random(made->seed, 32);
            made->tracking = ++fTracking;
            if (!attach(made, owner)) { asoft_free(made, sizeof *made); return nullptr; }
            return c = made;
        }
        return nullptr;
    }
    static bool attach(Context *c, uint64_t owner)
    {
        for (uint32_t i = 0; i < c->ownerRoom; ++i) if (c->owners[i] == owner) return true;
        for (uint32_t i = 0; i < c->ownerRoom; ++i) if (!c->owners[i]) { c->owners[i] = owner; return true; }
        const uint32_t more = c->ownerRoom ? c->ownerRoom * 2 : 4;
        uint64_t *owners = (uint64_t *)asoft_alloc(more * sizeof *owners);
        if (!owners) return false;
        if (c->ownerRoom) { memcpy(owners, c->owners, c->ownerRoom * sizeof *owners); asoft_free(c->owners, c->ownerRoom * sizeof *owners); }
        owners[c->ownerRoom] = owner;
        c->owners = owners;
        c->ownerRoom = more;
        return true;
    }
    static void clear(Item *i)
    {
        if (i->data) { wipe(i->data, i->length); asoft_free(i->data, i->length); }
        *i = Item{};
    }
    static void destroy(Context **c)
    {
        for (Item &i : (*c)->items) clear(&i);
        if ((*c)->owners) asoft_free((*c)->owners, (*c)->ownerRoom * sizeof(uint64_t));
        wipe(*c, sizeof **c);
        asoft_free(*c, sizeof **c);
        *c = nullptr;
    }
    static int32_t store(Context *c, uint32_t type, const uint8_t *data, uint32_t length)
    {
        Item *i = c->item(type);
        if (!i) i = c->item(0);
        if (!i) return kAcmNoSpace;
        uint8_t *copy = nullptr;
        if (length) {
            copy = (uint8_t *)asoft_alloc(length);
            if (!copy) return kAcmNoMemory;
            memcpy(copy, data, length);
        }
        clear(i);
        *i = Item{type, length, asoft_uptime_us() / 1000, copy};
        return 0;
    }
    static void label(char key[40], const char *name, uint32_t value)
    {
        uint32_t n = (uint32_t)strlen(key);
        for (; *name && n < 28; ++name) key[n++] = *name;
        key[n++] = '0'; key[n++] = 'x';
        int shift = 28;
        while (shift && !(value >> shift & 15)) shift -= 4;
        for (; shift >= 0; shift -= 4) key[n++] = "0123456789abcdef"[value >> shift & 15];
        key[n] = 0;
    }
    static const char *text(Reader &r)                                  // up to 128 characters and their NUL
    {
        for (uint32_t n = 0; n < r.left && n <= 128; ++n) if (!r.p[n]) return (const char *)r.take(n + 1);
        return nullptr;
    }
    static bool parameters(Reader &r)                                   // count, then {type, length, bytes}: passed over
    {
        uint32_t count = 0, type = 0, length = 0;
        if (!r.number(&count) || count > 10) return false;
        while (count--) if (!r.number(&type) || !r.number(&length) || !r.take(length)) return false;
        return true;
    }

    // context | policy name | preflight | greatest age | parameters -> satisfied | requirement {type, state, priority, length, bytes}.
    // Never satisfied by a passcode nobody checked. DTO policies are Stolen Device Protection's: the context says with its
    // data 9 (byte 8, LACPolicyOption 1062, "fall back to no authentication") that nothing is to be asked while that is off,
    // as it always is here. What changes the passcode still wants the old one: selector 15 checks it.
    int32_t verifyPolicy(Reader r, uint8_t *out, uint32_t room, uint32_t *outLength)
    {
        static const char *const passcode[] = {"DeviceOwnerAuthentication", "DeviceOwner", "LBDeviceOwnerAuthentication", "TouchIdEnrollment",
                                               "BiometricRatchetAuthentication", "LocationBasedTrustComputer", "DeveloperModeSigning"};
        static const char *const biometry[] = {"DeviceOwnerAuthenticationWithBiometrics", "UserIdentificationWithBiometrics"};
        const uint8_t *id = r.take(16);
        const char *name = id ? text(r) : nullptr;
        uint32_t age = 0;
        if (!name || !r.take(1) || !r.number(&age) || !parameters(r)) return kAcmBad;
        uint32_t type = 0, bytes = 4;
        for (const char *known : passcode) if (!strcmp(name, known)) type = kPasscodeValidated;
        for (const char *known : biometry) if (!strcmp(name, known)) { type = kBiometryMatched; bytes = 0xdd; }
        if (!type) return kAcmTransport;
        static const uint8_t none[16] = {};
        Context *c = find(id);
        if (!c && !same(id, none, 16)) return kAcmNoContext;
        bool satisfied = type == kPasscodeValidated && c && c->validated;
        if (!satisfied && c && !strcmp(name, "BiometricRatchetAuthentication")) {
            const Item *options = c->item(kRatchetOptions);
            if (options && options->length == 0x14 && options->data[8]) satisfied = true;   // answered as a passcode requirement that is met: ACMLib refuses an "and" of nothing (-3)
        }
        const uint32_t whole = 4 + 16 + bytes;
        if (room < whole) return kAcmBad;
        memset(out, 0, whole);
        put32(out, satisfied);
        put32(out + 4, type);
        put32(out + 8, satisfied ? kSatisfied : kUnsatisfied);
        put32(out + 12, 1);
        put32(out + 16, bytes);
        *outLength = whole;
        return 0;
    }

    Variable *variable(uint32_t which) { for (Variable &v : fVariables) if (v.length && v.which == which) return &v; return nullptr; }
    int32_t getVariable(Reader r, uint8_t *out, uint32_t room, uint32_t *outLength)
    {
        uint32_t which = 0;
        if (!r.number(&which)) return kAcmBad;
        uint8_t own[26] = {};
        const uint8_t *data = own;
        uint32_t length = 8;
        if (which == kUptime) {                                         // ms since boot
            put64(own, asoft_uptime_us() / 1000);
        } else if (which == kPools) {                                   // 13 numbers of 16 bits: 0 room for contexts, 3 those in use
            const uint32_t used = count();
            own[0] = (uint8_t)kMaxContexts; own[1] = (uint8_t)(kMaxContexts >> 8);
            own[6] = (uint8_t)used; own[7] = (uint8_t)(used >> 8);
            length = sizeof own;
        } else {
            const Variable *v = variable(which);
            if (!v) return kAcmNoData;                                  // never set: LocalAuthentication reads "no value", not an error
            data = v->data;
            length = v->length;
        }
        if (room < length) return kAcmBad;
        memcpy(out, data, length);
        *outLength = length;
        return 0;
    }
    // which | access policy | length (0: remove) | context | keybag | bytes. Turning Stolen Device Protection on is refused.
    int32_t setVariable(Reader r)
    {
        uint32_t which = 0, access = 0, length = 0;
        if (!r.number(&which) || !r.number(&access) || !r.number(&length) || !r.take(32) || length > kMaxVariable) return kAcmBad;
        const uint8_t *data = r.take(length);
        if (!data) return kAcmBad;
        if (which == kPools || which == kUptime) return kAcmNotAvailable;
        if (which == kRatchetEnabled) for (uint32_t i = 0; i < length; ++i) if (data[i]) return kAcmNotAvailable;
        Variable *v = variable(which);
        if (!length) { if (v) wipe(v, sizeof *v); return 0; }
        for (Variable &free : fVariables) if (!v && !free.length) v = &free;
        if (!v) return kAcmNoSpace;
        wipe(v, sizeof *v);
        v->which = which;
        v->length = length;
        memcpy(v->data, data, length);
        return 0;
    }
    // context or zeros | parameters | length | {1, operation, 0} -> length | bytes. Operation 1 resets the ratchet, 2 reads its
    // configuration (0x100 bytes) and state (0x100 bytes): all zeros are "idle", no watchdog running, nothing armed.
    int32_t control(Reader r, uint8_t *out, uint32_t room, uint32_t *outLength)
    {
        uint32_t length = 0, code = 0, operation = 0;
        if (!r.take(16) || !parameters(r) || !r.number(&length) || length > r.left) return kAcmBad;
        if (length != 12 || !r.number(&code) || !r.number(&operation) || code != 1 || operation < 1 || operation > 2) return kAcmTransport;
        const uint32_t n = operation == 2 ? kRatchetAnswer : 0;
        if (room < 4 + n) return kAcmBad;
        memset(out, 0, 4 + n);
        put32(out, n);
        *outLength = 4 + n;
        return 0;
    }

    // count, then {type, length, bytes}: the only one read is 14, how the data is encrypted on its way (0 or 2).
    static bool encryption(Reader &r, uint8_t *version)
    {
        uint32_t count = 0;
        *version = 0;
        if (!r.left) return true;
        if (!r.number(&count) || count > 16) return false;
        while (count--) {
            uint32_t type = 0, length = 0;
            if (!r.number(&type) || !r.number(&length)) return false;
            const uint8_t *value = r.take(length);
            if (!value) return false;
            if (type != kEncryption) continue;
            if (length != 1 || (*value != 0 && *value != 2)) return false;
            *version = *value;
        }
        return true;
    }
    int32_t setData(Reader r)
    {
        uint32_t type = 0, length = 0;
        const uint8_t *id = r.take(16);
        if (!id || !r.number(&type) || !r.number(&length) || !type || type > 0xffff || type == kSeed) return kAcmBad;
        const uint8_t *data = r.take(length);
        uint8_t version = 0;
        if (!data || length > kMaxData + kTransportExtra || !encryption(r, &version)) return kAcmBad;
        Context *c = find(id);
        if (!c) return kAcmBad;
        if (!version || !length) return length > kMaxData ? kAcmBad : store(c, type, data, length);
        if (length < kTransportExtra) return kAcmBad;
        uint8_t *plain = (uint8_t *)asoft_alloc(length);
        if (!plain) return kAcmNoMemory;
        const int32_t rc = transportOpen(c->seed, c->id, data, length, plain) ? store(c, type, plain, length - kTransportExtra) : kAcmBad;
        wipe(plain, length);
        asoft_free(plain, length);
        return rc;
    }
    int32_t getData(Reader r, uint8_t *out, uint32_t room, uint32_t *outLength)
    {
        uint32_t which = 0;
        uint8_t version = 0;
        const uint8_t *id = r.take(16);
        const bool typed = r.number(&which);
        const uint8_t *ask = r.take(1);                                 // 1: only the length is wanted
        if (!id || !typed || !ask || !encryption(r, &version)) return kAcmBad;
        Context *c = find(id);
        if (!c) return kAcmBad;
        const uint32_t type = which & 0xffff, property = which >> 16;
        const Item *item = type && type != kSeed ? c->item(type) : nullptr;
        const uint8_t *data = item ? item->data : c->seed;
        uint32_t length = item ? item->length : 32;
        uint8_t stamp[8];
        if (!type || property > 1 || (type != kSeed && !item) || (type == kSeed && property)) return kAcmNoData;
        if (property) { put64(stamp, item->changed); data = stamp; length = 8; version = 0; }    // when it was set, ms since boot
        if (type == kSeed || !length) version = 0;
        const uint32_t whole = length + (version ? kTransportExtra : 0);
        if (*ask) {
            if (room < 4) return kAcmBad;
            put32(out, whole);
            *outLength = 4;
            return 0;
        }
        if (room < whole) return kAcmBad;
        if (version) { if (!transportSeal(c->seed, c->id, data, length, out)) return kAcmTransport; }
        else if (length) memcpy(out, data, length);
        *outLength = whole;
        return 0;
    }
};

// Known answers for the kernel's start (its own SHA-256 and AES are under test, too).
inline bool selfTest()
{
    static const uint8_t pb[32] = {0xc5, 0xe4, 0x78, 0xd5, 0x92, 0x88, 0xc8, 0x41, 0xaa, 0x53, 0x0d, 0xb6, 0x84, 0x5c, 0x4c, 0x8d,
                                   0x96, 0x28, 0x93, 0xa0, 0x01, 0xce, 0x4e, 0x11, 0xa4, 0x96, 0x38, 0x73, 0xaa, 0x98, 0x13, 0x4a};
    uint8_t out[80], back[16], id[16] = {1}, seed[32] = {2};
    pbkdf2((const uint8_t *)"password", 8, (const uint8_t *)"salt", 4, 4096, out);       // PBKDF2-HMAC-SHA256's usual vector
    if (memcmp(out, pb, 32)) return false;
    if (!transportSeal(seed, id, (const uint8_t *)"123456", 6, out) || !transportOpen(seed, id, out, 6 + kTransportExtra, back)) return false;
    if (memcmp(back, "123456", 6)) return false;
    out[20] ^= 1;
    return !transportOpen(seed, id, out, 6 + kTransportExtra, back);
}

}  // namespace asoft
#endif
