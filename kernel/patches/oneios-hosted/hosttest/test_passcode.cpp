// Host test of keystore/AsoftPasscode.h: the passcode's state machine, its record under power cuts, the credential
// contexts, and the crypto against OpenSSL. The kernel's side (AsoftPasscode.cpp) is not in it.
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/sha.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
struct asoft_sha256 { SHA256_CTX c; };
#include "../keystore/AsoftPasscode.h"

#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

void asoft_sha256_init(asoft_sha256 *h) { SHA256_Init(&h->c); }
void asoft_sha256_update(asoft_sha256 *h, const void *p, size_t n) { SHA256_Update(&h->c, p, n); }
void asoft_sha256_final(asoft_sha256 *h, uint8_t out[32]) { SHA256_Final(out, &h->c); }
bool asoft_aes256_block(const uint8_t key[32], const uint8_t in[16], uint8_t out[16])
{
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new(); int n = 0;
    EVP_EncryptInit_ex(c, EVP_aes_256_ecb(), nullptr, key, nullptr); EVP_CIPHER_CTX_set_padding(c, 0);
    const bool ok = EVP_EncryptUpdate(c, out, &n, in, 16) && n == 16;
    EVP_CIPHER_CTX_free(c);
    return ok;
}
static uint32_t seedling = 1;
void asoft_random(void *p, size_t n) { for (size_t i = 0; i < n; ++i) { seedling = seedling * 1103515245u + 12345u; ((uint8_t *)p)[i] = (uint8_t)(seedling >> 16); } }
static uint64_t now_us = 1000000, step_us = 25000;                      // each look at the clock costs 25 ms: calibration gives 20000 rounds
uint64_t asoft_uptime_us() { now_us += step_us; return now_us; }
static void later(uint64_t s) { now_us += s * 1000000; }
static long live;
void *asoft_alloc(size_t n) { ++live; return calloc(1, n); }
void asoft_free(void *p, size_t) { if (p) --live; free(p); }

// The file. cut >= 0: the power goes after that many bytes written from now on; nothing after it reaches the disk.
struct Disk { bool exists = false; std::vector<uint8_t> bytes; };
static Disk disk;
static long cut = -1, writes, written;
static bool refuse;                                                     // every write fails (a full or read-only volume)
int asoft_store_read(unsigned slot, uint8_t *b)
{
    memset(b, 0, asoft::kSlotBytes);
    if (!disk.exists) return 0;
    for (size_t i = 0; i < asoft::kSlotBytes; ++i) { const size_t at = slot * asoft::kSlotBytes + i; if (at < disk.bytes.size()) b[i] = disk.bytes[at]; }
    return 1;
}
bool asoft_store_write(unsigned slot, const uint8_t *b)
{
    if (refuse) return false;
    ++writes;
    if (cut == 0) return false;
    disk.exists = true;
    if (disk.bytes.size() < (slot + 1) * asoft::kSlotBytes) disk.bytes.resize((slot + 1) * asoft::kSlotBytes);
    for (size_t i = 0; i < asoft::kSlotBytes; ++i) {
        if (cut == 0) return false;
        disk.bytes[slot * asoft::kSlotBytes + i] = b[i];
        ++written;
        if (cut > 0) --cut;
    }
    return true;
}

using asoft::Passcode; using asoft::Verdict; using asoft::Credentials;
static const uint8_t *u(const char *s) { return (const uint8_t *)s; }
static Verdict change(Passcode &p, const char *from, const char *to)
{
    uint32_t handle = 0;
    const Verdict v = p.prepare(u(from), strlen(from), u(to), strlen(to), &handle);
    if (v != Verdict::ok) return v;
    CHECK(handle != 0 && handle != 0xffffffffu && p.pending(handle) && !p.pending(handle + 1) && !p.pending(0));
    return p.commit() ? Verdict::ok : Verdict::bad;
}
static Verdict unlock(Passcode &p, const char *s, bool *first = nullptr)
{
    bool f = false; const Verdict v = p.unlock(u(s), strlen(s), &f);
    if (first) *first = f;
    return v;
}
static void fresh() { disk = Disk{}; cut = -1; refuse = false; writes = written = 0; }
static bool onDisk(const char *s)
{
    const std::string all(disk.bytes.begin(), disk.bytes.end());
    return all.find(s) != std::string::npos;
}

static void crypto()
{
    CHECK(asoft::selfTest());
    for (int round = 0; round < 40; ++round) {
        uint8_t key[32], id[16], salt[32], mine[32], theirs[32], text[200], sealed[240], opened[240], tag[16];
        const int n = round * 5, kn = 1 + round * 3;
        std::vector<uint8_t> secret(kn);
        asoft_random(key, 32); asoft_random(id, 16); asoft_random(salt, 32); asoft_random(text, sizeof text); asoft_random(secret.data(), kn);
        asoft::pbkdf2(secret.data(), kn, salt, 32, 1 + round * 7, mine);
        PKCS5_PBKDF2_HMAC((const char *)secret.data(), kn, salt, 32, 1 + round * 7, EVP_sha256(), 32, theirs);
        CHECK(!memcmp(mine, theirs, 32));
        asoft::hkdf(key, 32, id, 16, "acm_transport", mine);
        EVP_PKEY_CTX *k = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr); size_t kl = 32;
        EVP_PKEY_derive_init(k); EVP_PKEY_CTX_set_hkdf_md(k, EVP_sha256()); EVP_PKEY_CTX_set1_hkdf_salt(k, id, 16);
        EVP_PKEY_CTX_set1_hkdf_key(k, key, 32); EVP_PKEY_CTX_add1_hkdf_info(k, u("acm_transport"), 13);
        CHECK(EVP_PKEY_derive(k, theirs, &kl) == 1 && !memcmp(mine, theirs, 32));
        EVP_PKEY_CTX_free(k);
        // Sealed here, opened by OpenSSL; then the other way round.
        CHECK(asoft::transportSeal(key, id, text, n, sealed) && sealed[0] == 2);
        EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new(); int m = 0, f = 0;
        EVP_DecryptInit_ex(c, EVP_aes_256_gcm(), nullptr, nullptr, nullptr); EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, 16, nullptr);
        EVP_DecryptInit_ex(c, nullptr, nullptr, theirs, sealed + 1); EVP_DecryptUpdate(c, opened, &m, sealed + 17, n);
        EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, 16, sealed + 17 + n);
        CHECK(EVP_DecryptFinal_ex(c, opened + m, &f) == 1 && m == n && !memcmp(opened, text, n));
        EVP_CIPHER_CTX_reset(c);
        EVP_EncryptInit_ex(c, EVP_aes_256_gcm(), nullptr, nullptr, nullptr); EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_IVLEN, 16, nullptr);
        sealed[0] = 2; asoft_random(sealed + 1, 16);
        EVP_EncryptInit_ex(c, nullptr, nullptr, theirs, sealed + 1); EVP_EncryptUpdate(c, sealed + 17, &m, text, n); EVP_EncryptFinal_ex(c, sealed + 17 + m, &f);
        EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, 16, tag); memcpy(sealed + 17 + n, tag, 16);
        EVP_CIPHER_CTX_free(c);
        CHECK(asoft::transportOpen(key, id, sealed, n + 0x21, opened) && !memcmp(opened, text, n));
        for (int bit = 0; bit < (n + 0x21) * 8; bit += 13) {
            sealed[bit / 8] ^= 1 << bit % 8;
            CHECK(!asoft::transportOpen(key, id, sealed, n + 0x21, opened));
            sealed[bit / 8] ^= 1 << bit % 8;
        }
        CHECK(!asoft::transportOpen(key, id, sealed, 0x20, opened));
    }
}

static void life()
{
    fresh();
    { Passcode p; CHECK(!p.load() && !p.isSet() && p.unlocked() && p.everUnlocked() && !p.damaged && !p.changed());     // a store of an older kernel
      CHECK(!p.lock() && p.unlocked() && writes == 0 && !disk.exists);                                                 // unused: nothing is written
      CHECK(unlock(p, "1") == Verdict::bad && writes == 0);
      uint32_t h; CHECK(p.prepare(nullptr, 0, u("123456"), 6, &h) == Verdict::ok && !p.isSet() && writes == 0);
      p.drop(); CHECK(!p.pending(h) && !p.commit() && writes == 0); }                                                   // given up before the commit
    { Passcode p; p.load();
      CHECK(change(p, "", "123456") == Verdict::ok && p.isSet() && p.generation() == 0 && p.unlocked() && p.changed());
      CHECK(!onDisk("123456"));
      CHECK(p.lock() && !p.lock() && !p.unlocked() && p.everUnlocked());
      bool first; CHECK(unlock(p, "123457", &first) == Verdict::wrong && !first && p.failures() == 1 && !p.unlocked());
      CHECK(unlock(p, "") == Verdict::wrong && p.failures() == 1);
      CHECK(unlock(p, "123456", &first) == Verdict::ok && !first && p.failures() == 0 && p.unlocked()); }
    { Passcode p; CHECK(p.load() && p.isSet() && !p.unlocked() && !p.everUnlocked() && !p.changed());                    // a restart: before the first unlock
      CHECK(p.verify(u("123456"), 6) == Verdict::ok && !p.unlocked() && !p.everUnlocked());                             // a check does not unlock
      bool first; CHECK(unlock(p, "123456", &first) == Verdict::ok && first && p.everUnlocked());
      CHECK(change(p, "999999", "4321") == Verdict::wrong && p.failures() == 1);
      CHECK(change(p, "123456", "4321") == Verdict::ok && p.generation() == 1 && p.failures() == 0);
      CHECK(p.verify(u("123456"), 6) == Verdict::wrong && p.verify(u("4321"), 4) == Verdict::ok);
      const std::string longer(300, 'x'), tooLong(0x401, 'x');
      CHECK(change(p, "4321", tooLong.c_str()) == Verdict::bad && p.verify(u("4321"), 4) == Verdict::ok);
      CHECK(change(p, "4321", longer.c_str()) == Verdict::ok && p.generation() == 2 && p.verify(u(longer.c_str()), 300) == Verdict::ok);
      CHECK(p.setGrace(300));
      CHECK(change(p, longer.c_str(), "a b\xc3\xa7") == Verdict::ok && p.grace() == 300); }
    { Passcode p; CHECK(p.load() && p.generation() == 3 && p.grace() == 300);
      CHECK(change(p, "nope", "") == Verdict::wrong && p.isSet());
      CHECK(change(p, "a b\xc3\xa7", "") == Verdict::ok && !p.isSet() && p.unlocked()); }
    for (unsigned s = 0; s < 2; ++s) {                                  // removed: neither slot keeps an old verifier
        uint8_t b[asoft::kSlotBytes]; asoft::Record r; uint64_t q; asoft_store_read(s, b);
        CHECK(Passcode::decode(b, &r, &q) && !r.set);
        for (int i = 64; i < 128; ++i) CHECK(b[i] == 0);
    }
    { Passcode p; CHECK(!p.load() && p.unlocked()); CHECK(change(p, "", "0000") == Verdict::ok && p.generation() == 0); }
    { Passcode p; CHECK(p.load() && p.remove() && !p.isSet() && p.unlocked() && !p.remove()); }                         // asoft-passcode-reset=1
    { Passcode p; CHECK(!p.load()); }
}

// The front camera: on only with the passcode, a token only from the passcode, never the first unlock of a start.
static void faces()
{
    using asoft::Face; using asoft::FaceLockout;
    FaceLockout why;
    fresh();
    { Passcode p; p.load(); CHECK(p.face(&why) == Face::disabled && !p.setFace(true) && !p.unlockByFace());
      change(p, "", "1111"); CHECK(p.face(&why) == Face::disabled); p.lock(); CHECK(!p.unlockByFace() && !p.unlocked());
      CHECK(unlock(p, "1111") == Verdict::ok && p.setFace(true) && p.face(&why) == Face::ready && why == FaceLockout::none);
      p.lock(); CHECK(p.unlockByFace() && p.unlocked());
      p.lock(); p.dropFace(); CHECK(p.face(&why) == Face::noToken && !p.unlockByFace() && !p.unlocked());
      CHECK(unlock(p, "2222") == Verdict::wrong && !p.unlockByFace());                                                   // a wrong passcode gives none
      CHECK(unlock(p, "1111") == Verdict::ok && p.face(&why) == Face::ready); p.lock();
      for (int i = 0; i < 4; ++i) CHECK(!p.missFace());
      CHECK(p.unlockByFace() && p.misses() == 0); p.lock();
      for (int i = 0; i < 4; ++i) CHECK(!p.missFace());
      CHECK(p.missFace() && !p.missFace() && p.face(&why) == Face::lockedOut && why == FaceLockout::consecutiveFailures);
      CHECK(!p.unlockByFace() && !p.unlocked() && unlock(p, "1111") == Verdict::ok && p.face(&why) == Face::ready); p.lock();
      later(48 * 3600 + 1); CHECK(p.face(&why) == Face::lockedOut && why == FaceLockout::reauthTimeout && !p.unlockByFace());
      CHECK(unlock(p, "1111") == Verdict::ok && p.face(&why) == Face::ready); p.lock();
      for (int i = 0; i < 4; ++i) unlock(p, "2222");
      CHECK(p.face(&why) == Face::lockedOut && why == FaceLockout::passcodeLockout && !p.unlockByFace()); later(61); unlock(p, "1111"); }
    { Passcode p; CHECK(p.load() && p.faceOn() && p.face(&why) == Face::noToken && !p.unlockByFace() && !p.unlocked());   // after a restart
      CHECK(unlock(p, "1111") == Verdict::ok && p.face(&why) == Face::ready);
      CHECK(change(p, "1111", "3333") == Verdict::ok && p.faceOn() && p.face(&why) == Face::noToken); p.lock();
      CHECK(!p.unlockByFace() && unlock(p, "3333") == Verdict::ok && p.face(&why) == Face::ready);
      CHECK(p.setFace(false) && p.face(&why) == Face::disabled); p.lock(); CHECK(!p.unlockByFace()); }
    { Passcode p; CHECK(p.load() && !p.faceOn()); unlock(p, "3333"); refuse = true; CHECK(!p.setFace(true) && !p.faceOn()); refuse = false;
      CHECK(p.setFace(true)); CHECK(change(p, "3333", "") == Verdict::ok && !p.faceOn() && p.face(&why) == Face::disabled);
      CHECK(change(p, "", "4444") == Verdict::ok && !p.faceOn()); }                                                      // a new first passcode starts without it
}

static void waits()
{
    fresh();
    const uint32_t want[] = {0, 0, 0, 60, 300, 900, 3600, 10800, 28800, 28800, 28800};
    { Passcode p; p.load(); change(p, "", "1111"); p.lock();
      for (uint32_t i = 0; i < 11; ++i) {
          CHECK(unlock(p, "2222") == Verdict::wrong && p.failures() == i + 1);
          CHECK(want[i] ? p.backoff() + 1 >= want[i] && p.backoff() <= want[i] : p.backoff() == 0);
          if (want[i]) {
              CHECK(unlock(p, "1111") == Verdict::blocked && p.failures() == i + 1);                                     // even the right one, and not counted
              later(want[i] - 3); CHECK(unlock(p, "1111") == Verdict::blocked); later(4);
          }
      } }
    { Passcode p; CHECK(p.load() && p.failures() == 11 && p.backoff() + 1 >= 28800);                                      // a restart does not shorten the wait
      CHECK(unlock(p, "1111") == Verdict::blocked); later(28801);
      CHECK(unlock(p, "1111") == Verdict::ok && p.failures() == 0 && p.backoff() == 0); }
    { Passcode p; p.load(); CHECK(p.failures() == 0 && p.backoff() == 0);
      cut = 0; CHECK(unlock(p, "2222") == Verdict::wrong && p.failures() == 1);                                          // the count holds in memory
      cut = -1; }
    // A guest stopped right after a try's first write has lost the try.
    { Passcode p; p.load(); cut = asoft::kSlotBytes; unlock(p, "1111"); cut = -1; }
    { Passcode p; p.load(); CHECK(p.failures() == 1); CHECK(unlock(p, "1111") == Verdict::ok); }
}

// The power goes after every possible number of bytes of a change: the old or the new passcode is whole afterwards.
static void cuts(const char *from, const char *to)
{
    fresh();
    { Passcode p; p.load(); if (*from) change(p, "", from); }
    const Disk before = disk;
    written = 0;
    { Passcode p; p.load(); CHECK(change(p, from, to) == Verdict::ok); }
    const long total = written;
    CHECK(total >= 2 * (long)asoft::kSlotBytes);
    long old = 0, fresh_ = 0;
    for (long at = 0; at <= total; at += at % asoft::kSlotBytes < 140 || at % asoft::kSlotBytes > asoft::kSlotBytes - 40 ? 1 : 97) {
        disk = before; cut = at;
        { Passcode p; p.load(); change(p, from, to); }
        cut = -1;
        Passcode p; p.load();
        CHECK(!p.damaged || !*from);                                  // the very first write torn: no whole record, and none before it
        const bool isOld = *from ? p.isSet() && p.verify(u(from), strlen(from)) == Verdict::ok : !p.isSet();
        const bool isNew = *to ? p.isSet() && p.verify(u(to), strlen(to)) == Verdict::ok : !p.isSet();
        CHECK(isOld != isNew);
        old += isOld; fresh_ += isNew;
        if (at == 0) CHECK(isOld);
        if (at == total) CHECK(isNew);
    }
    CHECK(old && fresh_);
}

static void damage()
{
    fresh();
    { Passcode p; p.load(); change(p, "", "1111"); }
    const Disk whole = disk;
    for (unsigned s = 0; s < 2; ++s) {
        disk = whole; disk.bytes[s * asoft::kSlotBytes + 70] ^= 1;
        Passcode p; CHECK(p.load() && !p.damaged && p.verify(u("1111"), 4) == Verdict::ok);
    }
    disk = whole; disk.bytes[70] ^= 1; disk.bytes[asoft::kSlotBytes + 70] ^= 1;
    { Passcode p; CHECK(!p.load() && p.damaged && p.unlocked()); CHECK(change(p, "", "2222") == Verdict::ok); }
    { Passcode p; CHECK(p.load() && !p.damaged && p.verify(u("2222"), 4) == Verdict::ok); }
    disk = whole; disk.bytes.resize(100); { Passcode p; CHECK(!p.load() && p.damaged); }
    disk = Disk{true, {}}; { Passcode p; CHECK(!p.load() && !p.damaged); }                                               // an empty file
    fresh();
    { Passcode p; p.load(); refuse = true; CHECK(change(p, "", "1111") == Verdict::bad && !p.isSet() && p.unlocked()); refuse = false; }
    { Passcode p; p.load(); change(p, "", "1111"); refuse = true;
      CHECK(change(p, "1111", "") == Verdict::bad && p.isSet() && p.verify(u("1111"), 4) == Verdict::ok); refuse = false; }
}

struct Call {
    std::vector<uint8_t> in;
    Call(uint8_t code, uint8_t flags = 0) : in{0x44, 0x52, 0x43, 0x53, code, 0, flags, 2} { }
    Call &n(uint32_t v) { for (int i = 0; i < 4; ++i) in.push_back(v >> 8 * i); return *this; }
    Call &b(const void *p, size_t l) { in.insert(in.end(), (const uint8_t *)p, (const uint8_t *)p + l); return *this; }
    int32_t to(Credentials &c, uint64_t owner, std::vector<uint8_t> *out, uint32_t room = 4096)
    {
        std::vector<uint8_t> o(room); uint32_t l = room;
        const int32_t rc = c.command(owner, in.data(), in.size(), o.data(), &l);
        CHECK(l <= room); o.resize(l); if (out) *out = o;
        return rc;
    }
};

static void contexts()
{
    const long before = live;
    auto *c = new Credentials;
    std::vector<uint8_t> a, b, out, seed;
    CHECK(Call(0x24).to(*c, 1, &a) == 0 && a.size() == 21 && Call(1).to(*c, 1, &b) == 0 && b.size() == 17);
    CHECK(memcmp(a.data(), b.data(), 16));
    CHECK(Call(0x25).b(a.data(), 16).to(*c, 2, &out) == 0 && out.size() == 9 && out[0] == 1);
    uint8_t unknown[16] = {9};
    CHECK(Call(0x25).b(unknown, 16).to(*c, 2, &out) == 0 && out[0] == 0);
    uint8_t got[asoft::kMaxSecret]; uint32_t length = 7;
    CHECK(c->passphrase(a.data(), got, &length) && length == 0 && !c->passphrase(unknown, got, &length));
    CHECK(Call(0x29).b(a.data(), 16).n(7).b("\0", 1).n(0).to(*c, 1, &out) == asoft::kAcmNoData);
    CHECK(Call(0x29).b(a.data(), 16).n(13).b("\0", 1).n(0).to(*c, 1, &seed) == 0 && seed.size() == 32);
    // As Settings does it: the seed read, the passcode sent encrypted, read back encrypted by another client.
    uint8_t sealed[64], plain[64];
    CHECK(asoft::transportSeal(seed.data(), a.data(), u("123456"), 6, sealed));
    CHECK(Call(0x28).b(a.data(), 16).n(7).n(6 + 0x21).b(sealed, 6 + 0x21).n(1).n(14).n(1).b("\2", 1).to(*c, 1, nullptr) == 0);
    CHECK(c->passphrase(a.data(), got, &length) && length == 6 && !memcmp(got, "123456", 6));
    CHECK(Call(0x29).b(a.data(), 16).n(7).b("\1", 1).n(1).n(14).n(1).b("\2", 1).to(*c, 2, &out) == 0 && out.size() == 4 && asoft::get32(out.data()) == 6 + 0x21);
    CHECK(Call(0x29).b(a.data(), 16).n(7).b("\0", 1).n(1).n(14).n(1).b("\2", 1).to(*c, 2, &out) == 0 && out.size() == 6 + 0x21);
    CHECK(asoft::transportOpen(seed.data(), a.data(), out.data(), out.size(), plain) && !memcmp(plain, "123456", 6));
    CHECK(Call(0x29).b(a.data(), 16).n(7).b("\0", 1).n(0).to(*c, 2, &out) == 0 && out.size() == 6 && !memcmp(out.data(), "123456", 6));
    std::vector<uint8_t> clock;
    CHECK(Call(0x29).b(a.data(), 16).n(7 | 1 << 16).b("\0", 1).n(0).to(*c, 2, &out) == 0 && out.size() == 8);
    CHECK(Call(0x19).n(0x47).to(*c, 2, &clock) == 0 && clock.size() == 8 && asoft::get64(clock.data()) > asoft::get64(out.data())
          && asoft::get64(clock.data()) - asoft::get64(out.data()) < 60000);
    sealed[20] ^= 1;
    CHECK(Call(0x28).b(a.data(), 16).n(7).n(6 + 0x21).b(sealed, 6 + 0x21).n(1).n(14).n(1).b("\2", 1).to(*c, 1, nullptr) == asoft::kAcmBad);
    // Copied to another context as secure passphrase; an empty one is no passcode.
    CHECK(Call(0x28).b(b.data(), 16).n(5).n(4).b("4321", 4).to(*c, 1, nullptr) == 0);
    CHECK(c->passphrase(b.data(), got, &length) && length == 4);
    CHECK(Call(0x35).n(1).b(a.data(), 16).b(b.data(), 16).n(7).n(0).to(*c, 1, nullptr) == 0);
    CHECK(c->passphrase(b.data(), got, &length) && length == 6);
    CHECK(Call(0x28).b(b.data(), 16).n(7).n(0).n(1).n(14).n(1).b("\0", 1).to(*c, 1, nullptr) == 0);
    CHECK(c->passphrase(b.data(), got, &length) && length == 0);
    CHECK(Call(0x1a).n(5).to(*c, 1, nullptr) == asoft::kAcmTransport);                                                   // every other command: as without the service
    // Kept while one client holds it.
    c->gone(1); CHECK(c->count() == 1 && c->passphrase(a.data(), got, &length));
    c->gone(2); CHECK(c->count() == 0 && !c->passphrase(a.data(), got, &length));
    CHECK(Call(0x24).to(*c, 3, &a) == 0 && Call(2).b(a.data(), 16).to(*c, 3, nullptr) == 0 && c->count() == 0);
    for (uint32_t i = 0; i < Credentials::kMaxContexts; ++i) CHECK(Call(0x24).to(*c, 4 + i % 9, nullptr) == 0);
    CHECK(Call(0x24).to(*c, 4, nullptr) == asoft::kAcmNoMemory);
    for (uint32_t i = 0; i < 9; ++i) c->gone(4 + i);
    CHECK(c->count() == 0);
    // Whatever a client sends: no read or write outside (the sanitizers look).
    std::vector<uint8_t> id; Call(0x24).to(*c, 1, &id);
    for (int i = 0; i < 200000; ++i) {
        static const uint8_t codes[] = {1, 2, 3, 4, 9, 0x2c, 0x33, 0x12, 0x13, 0x19, 0x24, 0x25, 0x28, 0x29, 0x34, 0x35, 0x55};
        uint8_t r[80]; asoft_random(r, sizeof r);
        Call m(codes[r[0] % sizeof codes], r[1]);
        if (r[2] & 1) m.n(1);
        if (r[2] & 6) m.b(id.data(), 16);
        if (r[2] & 8) m.b(id.data(), 16);
        if (r[2] & 16) m.n(r[3] % 16).n(r[4] % 50);
        m.b(r + 5, r[5] % 70);
        m.in.resize(r[2] & 32 ? m.in.size() : m.in.size() * (r[6] % 101) / 100);
        char key[40]; memset(key, 1, sizeof key);
        Credentials::describe(m.in.data(), m.in.size(), key);
        CHECK(memchr(key, 0, sizeof key));
        m.to(*c, 1 + r[7] % 3, nullptr, r[2] & 64 ? r[8] % 40 : 4096);
        if (i % 1000 == 0) { c->gone(1); c->gone(2); c->gone(3); Call(0x24).to(*c, 1, &id); }
    }
    c->gone(1); c->gone(2); c->gone(3);
    CHECK(c->count() == 0);
    delete c;
    CHECK(live == before);
}

// LocalAuthentication's storage, Stolen Device Protection's state and the policies, in the bytes ACMLib sends.
static Call policy(const uint8_t *id, const char *name, uint8_t preflight = 1)
{
    // LACACMHelper gives parameters: here the user (type 1 or 4, four bytes) and one without a value.
    return Call(3).b(id, 16).b(name, strlen(name) + 1).b(&preflight, 1).n(0).n(2).n(4).n(4).n(501).n(9).n(0);
}
static Call variable(uint32_t which, const void *value, uint32_t length)
{
    static const uint8_t zero[32] = {};
    return Call(0x2c).n(which).n(2).n(length).b(zero, 32).b(value, length);
}
static Call ratchet(uint32_t operation)
{
    static const uint8_t zero[16] = {};
    return Call(0x33).b(zero, 16).n(0).n(12).n(1).n(operation).n(0);
}

static void localAuthentication()
{
    const long before = live;
    auto *c = new Credentials;
    std::vector<uint8_t> a, b, out;
    CHECK(Call(0x24).to(*c, 1, &a) == 0 && Call(0x24).to(*c, 1, &b) == 0);
    // Variables: never set is "no value"; set, changed, removed; 128 bytes at most.
    for (uint32_t which : {0x0du, 0x2bu, 0x3du, 0x3eu, 0x49u, 0x2au}) CHECK(Call(0x19).n(which).to(*c, 1, &out, 128) == asoft::kAcmNoData && out.empty());
    CHECK(variable(0x3d, "\1", 1).to(*c, 1, &out, 0) == 0 && Call(0x19).n(0x3d).to(*c, 2, &out, 128) == 0 && out.size() == 1 && out[0] == 1);
    CHECK(variable(0x3d, "\2\3", 2).to(*c, 1, nullptr) == 0 && Call(0x19).n(0x3d).to(*c, 2, &out, 128) == 0 && out.size() == 2 && out[1] == 3);
    CHECK(Call(0x19).n(0x3d).to(*c, 2, &out, 1) == asoft::kAcmBad);
    CHECK(variable(0x3d, "", 0).to(*c, 1, nullptr) == 0 && Call(0x19).n(0x3d).to(*c, 2, &out) == asoft::kAcmNoData);
    CHECK(variable(0x3d, "", 0).to(*c, 1, nullptr) == 0);                                                  // removed twice
    uint8_t big[129]; memset(big, 7, sizeof big);
    CHECK(variable(0x43, big, 128).to(*c, 1, nullptr) == 0 && variable(0x43, big, 129).to(*c, 1, nullptr) == asoft::kAcmBad);
    CHECK(Call(0x19).n(0x43).to(*c, 1, &out, 128) == 0 && out.size() == 128 && out[127] == 7);
    // Stolen Device Protection cannot be turned on; writing "off" is fine.
    CHECK(variable(0x2b, "\1", 1).to(*c, 1, nullptr) == asoft::kAcmNotAvailable && Call(0x19).n(0x2b).to(*c, 1, &out) == asoft::kAcmNoData);
    CHECK(variable(0x2b, "\0", 1).to(*c, 1, nullptr) == 0 && Call(0x19).n(0x2b).to(*c, 1, &out) == 0 && out.size() == 1 && !out[0]);
    CHECK(Call(0x19).n(0x45).to(*c, 1, &out, 128) == 0 && out.size() == 26 && out[1] == 2 && out[6] == 2);  // 512 contexts, 2 in use
    CHECK(variable(0x45, "\1", 1).to(*c, 1, nullptr) == asoft::kAcmNotAvailable && variable(0x47, "\1", 1).to(*c, 1, nullptr) == asoft::kAcmNotAvailable);
    int32_t rc = 0; uint32_t stored = 0;
    for (uint32_t i = 0; i < 100 && !(rc = variable(0x100 + i, "x", 1).to(*c, 1, nullptr)); ++i) ++stored;
    CHECK(rc == asoft::kAcmNoSpace && stored == Credentials::kMaxVariables - 2);
    // The ratchet: 0x200 bytes and idle; its reset; nothing else.
    CHECK(ratchet(2).to(*c, 1, &out, 0x404) == 0 && out.size() == 0x204 && asoft::get32(out.data()) == 0x200);
    for (size_t i = 4; i < out.size(); ++i) CHECK(!out[i]);
    CHECK(ratchet(2).to(*c, 1, &out, 0x203) == asoft::kAcmBad && ratchet(1).to(*c, 1, &out) == 0 && out.size() == 4 && !out[0]);
    CHECK(ratchet(3).to(*c, 1, nullptr) == asoft::kAcmTransport);
    char key[40];
    Call odd = ratchet(3);
    Credentials::describe(odd.in.data(), odd.in.size(), key); CHECK(!strcmp(key, "code 0x1 operation 0x3"));
    odd = Call(0x19).n(0xffffffff); Credentials::describe(odd.in.data(), odd.in.size(), key); CHECK(!strcmp(key, "variable 0xffffffff"));
    odd = policy(a.data(), "PraguePrerequisite"); Credentials::describe(odd.in.data(), odd.in.size(), key); CHECK(!strcmp(key, "PraguePrerequisite"));

    // Policies. Nobody proved anything: not satisfied, and what is asked for is the passcode (type 1, state 1).
    const auto answer = [&](const uint8_t *id, const char *name) { return policy(id, name).to(*c, 1, &out) ? -1 : (int)asoft::get32(out.data()); };
    const auto asks = [&] { return asoft::get32(out.data() + 4) * 10 + asoft::get32(out.data() + 8); };
    for (const char *name : {"DeviceOwnerAuthentication", "DeviceOwner", "TouchIdEnrollment", "BiometricRatchetAuthentication", "LBDeviceOwnerAuthentication"})
        CHECK(answer(a.data(), name) == 0 && out.size() == 24 && asks() == 11 && asoft::get32(out.data() + 16) == 4);
    CHECK(answer(a.data(), "DeviceOwnerAuthenticationWithBiometrics") == 0 && asks() == 31 && asoft::get32(out.data() + 16) == 0xdd && out.size() == 20 + 0xdd);
    CHECK(answer(a.data(), "Prague") == -1 && policy(a.data(), "Prague").to(*c, 1, nullptr) == asoft::kAcmTransport);
    uint8_t unknown[16] = {9}, none[16] = {};
    CHECK(policy(unknown, "DeviceOwner").to(*c, 1, nullptr) == asoft::kAcmNoContext && answer(none, "DeviceOwner") == 0);
    CHECK(Call(3).b(a.data(), 16).b("DeviceOwner", 11).to(*c, 1, nullptr) == asoft::kAcmBad);              // no NUL
    // A passcode in the context is not a proof; the key store's word is, in that context only.
    CHECK(Call(0x28).b(a.data(), 16).n(7).n(4).b("1111", 4).to(*c, 1, nullptr) == 0 && answer(a.data(), "DeviceOwnerAuthentication") == 0);
    CHECK(Call(5).b(a.data(), 16).n(1).b(big, 0x1c).n(0).to(*c, 1, nullptr) == asoft::kAcmTransport && answer(a.data(), "DeviceOwnerAuthentication") == 0);
    CHECK(Call(4).b(a.data(), 16).n(1).n(1).to(*c, 1, &out) == 0 && out.size() == 4 && !out[0]);
    c->validate(a.data()); c->validate(unknown);
    CHECK(answer(a.data(), "DeviceOwnerAuthentication") == 1 && asks() == 12 && answer(b.data(), "DeviceOwnerAuthentication") == 0);
    CHECK(answer(a.data(), "DeviceOwnerAuthenticationWithBiometrics") == 0);
    CHECK(Call(4).b(a.data(), 16).n(1).n(1).to(*c, 1, &out) == 0 && out[0] == 1);
    CHECK(Call(9).b(a.data(), 16).n(3).n(1).to(*c, 1, nullptr) == 0 && answer(a.data(), "DeviceOwner") == 1);
    CHECK(Call(9).b(a.data(), 16).n(1).n(1).to(*c, 1, nullptr) == 0 && answer(a.data(), "DeviceOwner") == 0);
    c->validate(a.data()); c->forget();
    CHECK(answer(a.data(), "DeviceOwner") == 0);
    // The tap in Settings: coreauthd puts "no authentication while the protection is off" (byte 8 of 0x14) into the context.
    uint8_t options[0x14] = {}; options[9] = 1;
    CHECK(Call(0x28).b(b.data(), 16).n(9).n(0x14).b(options, 0x14).n(0).to(*c, 1, nullptr) == 0 && answer(b.data(), "BiometricRatchetAuthentication") == 0);
    options[8] = 1;
    CHECK(Call(0x28).b(b.data(), 16).n(9).n(0x14).b(options, 0x14).n(0).to(*c, 1, nullptr) == 0);
    CHECK(answer(b.data(), "BiometricRatchetAuthentication") == 1 && asks() == 12 && out.size() == 24 && asoft::get32(out.data() + 16) == 4);
    CHECK(answer(b.data(), "DeviceOwnerAuthentication") == 0 && answer(b.data(), "LBDeviceOwnerAuthentication") == 0);
    CHECK(answer(a.data(), "BiometricRatchetAuthentication") == 0);
    c->gone(1);
    CHECK(c->count() == 0);
    delete c;
    CHECK(live == before);
}

int main()
{
    crypto();
    life();
    faces();
    waits();
    cuts("", "1111");
    cuts("1111", "2222");
    cuts("2222", "");
    damage();
    contexts();
    localAuthentication();
    CHECK(live == 0);
    if (failures) return 1;
    printf("test_passcode: ok\n");
    return 0;
}
