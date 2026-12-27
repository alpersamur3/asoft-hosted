// SPDX-License-Identifier: MIT
// Host tests of imageset.c on generated stand-in files (no Apple files): the manifest reader, chunk
// verification, the trust cache sidecar from IM4P files, the seed helper disk.
// With ONEIOS_IMAGE_SET=DIR it also reads a real set's manifest, hash lists and trust caches.
#define _GNU_SOURCE
#include "imageset.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int checks, failed;
#define CHECK(cond) do { checks++; if (!(cond)) { failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static char dir[256];

static void put(const char *name, const void *data, size_t size)
{
  char path[512];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  FILE *f = fopen(path, "wb");
  if (!f || fwrite(data, 1, size, f) != size) { perror(path); exit(2); }
  fclose(f);
}

static void hex(const uint8_t *d, size_t n, char *out) { for (size_t i = 0; i < n; i++) sprintf(out + i * 2, "%02x", d[i]); }

static void digest_of(const void *data, size_t size, char *out)
{
  uint8_t d[32];
  xh_sha256 s;
  xh_sha256_init(&s);
  xh_sha256_update(&s, data, size);
  xh_sha256_final(&s, d);
  hex(d, 32, out);
}

// An IM4P around a version 2 trust cache module with `count` entries whose first byte is `first + i`.
static size_t im4p(uint8_t *out, const char *type, unsigned count, uint8_t first)
{
  size_t payload = 24 + count * 24, body = 6 + 6 + 3 + 4 + payload;
  uint8_t *p = out;
  *p++ = 0x30; *p++ = 0x82; *p++ = (uint8_t)(body >> 8); *p++ = (uint8_t)body;
  *p++ = 0x16; *p++ = 4; memcpy(p, "IM4P", 4); p += 4;
  *p++ = 0x16; *p++ = 4; memcpy(p, type, 4); p += 4;
  *p++ = 0x16; *p++ = 1; *p++ = '1';
  *p++ = 0x04; *p++ = 0x82; *p++ = (uint8_t)(payload >> 8); *p++ = (uint8_t)payload;
  memset(p, 0, payload);
  p[0] = 2; memset(p + 4, 0xab, 16); p[20] = (uint8_t)count;
  for (unsigned i = 0; i < count; i++) { p[24 + i * 24] = (uint8_t)(first + i); p[24 + i * 24 + 20] = 2; }
  return (size_t)(p + payload - out);
}

static size_t manifest_length;
static char manifest[8192];
static void entry(const char *path, const void *data, size_t size, const char *more)
{
  char digest[65];
  digest_of(data, size, digest);
  put(path, data, size);
  manifest_length += (size_t)snprintf(manifest + manifest_length, sizeof manifest - manifest_length,
                                      "%s\n    {\"path\": \"%s\", \"size\": %zu, \"sha256\": \"%s\"%s}", strstr(manifest, "\"path\"") ? "," : "", path, size, digest, more);
}

static unsigned le(const uint8_t *p) { return (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24; }

// The add-on's CDHash list (<kernel>.gpuaddon.cdhashes): the same cases as upstream OneiOS' cdhash_list test, then more.
static void test_cdhash_parser(void)
{
  uint8_t (*hashes)[20] = NULL;
  size_t n = 0;
  const char *why = NULL;
  static const char list[] = "# ios addon, 2026-11-23\n"
    "4baf7dbb8b7faf1312e87d5b81ea830b5578b3fd addons/NativeAdrenoMetal.bundle/NativeAdrenoMetal\r\n"
    "\n"
    "1936cc1bb5954173c0b267f6c1d25d2684dee656 addons/NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib\n";
  CHECK(xh_cdhashes_parse((const uint8_t *)list, sizeof list - 1, &hashes, &n, &why) == 0 && n == 2 && hashes);
  if (hashes && n == 2) CHECK(hashes[0][0] == 0x4b && hashes[0][1] == 0xaf && hashes[0][2] == 0x7d && hashes[0][3] == 0xbb && hashes[1][19] == 0x56);
  free(hashes);
  // an empty file parses (the caller refuses a list with no CDHash), a bare CDHash needs no file name, a name may hold spaces and tabs
  hashes = NULL;
  CHECK(xh_cdhashes_parse((const uint8_t *)"", 0, &hashes, &n, &why) == 0 && n == 0 && !hashes);
  CHECK(xh_cdhashes_parse((const uint8_t *)"# only a comment\n\n  \r\n", 21, &hashes, &n, &why) == 0 && n == 0);
  static const char loose[] = "  4baf7dbb8b7faf1312e87d5b81ea830b5578b3fd\n\t1936CC1BB5954173C0B267F6C1D25D2684DEE656\tdir/a name with spaces";
  CHECK(xh_cdhashes_parse((const uint8_t *)loose, sizeof loose - 1, &hashes, &n, &why) == 0 && n == 2 && hashes && hashes[1][0] == 0x19);
  free(hashes);
  static const char *const bad[] = {
    "4baf7dbb8b7faf1312e87d5b81ea830b5578b3 addons/x\n",                       // 38 digits
    "4baf7dbb8b7faf1312e87d5b81ea830b5578b3fdaa addons/x\n",                   // 42 digits
    "zzaf7dbb8b7faf1312e87d5b81ea830b5578b3fd addons/x\n",                     // not hex
    "4baf7dbb8b7faf1312e87d5b81ea830b5578b3fd addons/x\nnot a hash\n",         // the second line
    "4baf7dbb8b7faf1312e87d5b81ea830b5578b3fd\xff\n",                          // not text
    "\xff\xfe\n",
    "# caf\xc3(\n",                                                            // a cut UTF-8 sequence in a comment
    "# \xed\xa0\x80\n",                                                        // a surrogate
    "# a NUL\n\0",                                                            // a NUL (the size below counts it)
  };
  static const size_t bad_size[] = { 49, 51, 49, 62, 42, 3, 8, 6, 9 };
  for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
    hashes = (uint8_t (*)[20])1;
    n = 7;
    why = NULL;
    CHECK(xh_cdhashes_parse((const uint8_t *)bad[i], bad_size[i], &hashes, &n, &why) == -1 && !hashes && n == 0 && why);
  }
  static const char utf8[] = "# caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80\n4baf7dbb8b7faf1312e87d5b81ea830b5578b3fd x\n";
  CHECK(xh_cdhashes_parse((const uint8_t *)utf8, sizeof utf8 - 1, &hashes, &n, &why) == 0 && n == 1);
  free(hashes);
}

// The list file as the boot reads it: absent, good, and every way to refuse the add-on.
static void test_addon_files(void)
{
  char path[600];
  uint8_t (*hashes)[20] = NULL;
  size_t n = 0;
  const char *why = NULL;
  snprintf(path, sizeof path, "%s/kernel.gpuaddon.cdhashes", dir);
  CHECK(xh_addon_cdhashes(path, &hashes, &n, &why) == XH_CDHASHES_ABSENT && !hashes && n == 0);
  static const char good[] = "# the add-on\n4baf7dbb8b7faf1312e87d5b81ea830b5578b3fd a\n1936cc1bb5954173c0b267f6c1d25d2684dee656 b\n";
  put("kernel.gpuaddon.cdhashes", good, sizeof good - 1);
  CHECK(xh_addon_cdhashes(path, &hashes, &n, &why) == XH_CDHASHES_OK && n == 2 && hashes && hashes[0][0] == 0x4b && hashes[1][0] == 0x19);
  free(hashes);
  static const char *const refused[] = { "", "# a comment and nothing else\n", "\n\n", "4baf7dbb8b7faf1312e87d5b81ea830b5578b3 a\n", "\xff\xfe\n" };
  for (unsigned i = 0; i < sizeof refused / sizeof *refused; i++) {
    put("kernel.gpuaddon.cdhashes", refused[i], strlen(refused[i]));
    hashes = NULL;
    why = NULL;
    CHECK(xh_addon_cdhashes(path, &hashes, &n, &why) == XH_CDHASHES_BAD && !hashes && n == 0 && why && *why);
  }
  // 64 KiB is the most that is read: a comment of 65536 bytes is empty, one byte more is too big
  static char big[XH_CDHASHES_MAX + 1];
  memset(big, '#', sizeof big);
  big[XH_CDHASHES_MAX - 1] = '\n';
  put("kernel.gpuaddon.cdhashes", big, XH_CDHASHES_MAX);
  CHECK(xh_addon_cdhashes(path, &hashes, &n, &why) == XH_CDHASHES_BAD && why && !strcmp(why, "lists no CDHashes"));
  big[XH_CDHASHES_MAX] = '\n';
  put("kernel.gpuaddon.cdhashes", big, sizeof big);
  CHECK(xh_addon_cdhashes(path, &hashes, &n, &why) == XH_CDHASHES_BAD && why && strstr(why, "64 KiB"));
  // a directory is not a list
  unlink(path);
  CHECK(mkdir(path, 0700) == 0);
  CHECK(xh_addon_cdhashes(path, &hashes, &n, &why) == XH_CDHASHES_BAD && why);
  rmdir(path);
  CHECK(xh_addon_cdhashes(path, &hashes, &n, &why) == XH_CDHASHES_ABSENT);
}

// A sidecar of `count` one-entry modules, the first byte of module i's CDHash being i + 1.
static size_t sidecar_of(uint8_t *out, unsigned count)
{
  size_t at = 4 + count * 4;
  memset(out, 0, at);
  out[0] = (uint8_t)count;
  for (unsigned i = 0; i < count; i++) {
    out[4 + i * 4] = (uint8_t)at; out[5 + i * 4] = (uint8_t)(at >> 8);
    uint8_t *m = out + at;
    memset(m, 0, 48);
    m[0] = 2; memset(m + 4, 0xcd, 16); m[20] = 1; m[24] = (uint8_t)(i + 1); m[44] = 2;
    at += 48;
  }
  return at;
}

// The sidecar the kernel is given when the add-on's CDHashes join the trust caches: from the image set (`set`, `plain` = the sidecar
// it makes without them) and from a shipped sidecar.
static void test_trusting(const xh_imageset *set, xl_blob plain)
{
  const char *error = NULL;
  uint8_t extra[3][20];
  memset(extra, 0, sizeof extra);
  extra[0][19] = 5; extra[1][0] = 0x01; extra[1][19] = 0x01; extra[2][0] = 0x7f;      // [1] is one of owner-trust.json's
  // with nothing to add the blob is the one that was always made
  xl_blob same = xh_imageset_trustcaches_trusting(set, NULL, 0, &error);
  CHECK(same.data && same.size == plain.size && !memcmp(same.data, plain.data, plain.size));
  free((void *)same.data);
  // a CDHash the owner module has already changes nothing
  same = xh_imageset_trustcaches_trusting(set, extra + 1, 1, &error);
  CHECK(same.data && same.size == plain.size && !memcmp(same.data, plain.data, plain.size));
  free((void *)same.data);
  // owner-trust.json's two plus three of the list, one of them twice: 00..05 01..01 7f.. ff..aa, 4 modules still, the owner's last
  xl_blob more = xh_imageset_trustcaches_trusting(set, extra, 3, &error);
  CHECK(more.data && xl_trustcaches_valid(more.data, more.size));
  if (more.data && more.size == plain.size + 48) {
    CHECK(more.data[0] == 4 && !memcmp(more.data, plain.data, plain.size - 72));       // Apple's three modules as they were
    const uint8_t *owner = more.data + more.size - (24 + 96);
    CHECK(le(more.data + 4 + 3 * 4) == (unsigned)(owner - more.data) && owner[0] == 2 && le(owner + 20) == 4);
    CHECK(owner[24] == 0x00 && owner[24 + 19] == 5 && owner[48] == 0x01 && owner[72] == 0x7f && owner[96] == 0xff && owner[96 + 19] == 0xaa);
    CHECK(owner[44] == 2 && owner[68] == 2 && owner[92] == 2 && owner[116] == 2 && memcmp(owner + 4, plain.data + plain.size - 72 + 4, 16));
  } else CHECK(!"the owner module grows by two entries");
  free((void *)more.data);

  // a shipped sidecar: Apple's three modules and the owner's, then a standalone module of the list appended
  xl_blob added = xh_trustcaches_sidecar_trusting(plain.data, plain.size, extra, 3, &error);
  CHECK(added.data && xl_trustcaches_valid(added.data, added.size));
  if (added.data && added.size == plain.size + 4 + 24 + 72) {
    CHECK(added.data[0] == 5);
    for (unsigned i = 0; i < 4; i++) {         // the four modules as they were, only their offsets moved by the new slot
      size_t from = le(plain.data + 4 + i * 4), to = i + 1 < 4 ? le(plain.data + 8 + i * 4) : plain.size;
      CHECK(le(added.data + 4 + i * 4) == from + 4 && !memcmp(added.data + from + 4, plain.data + from, to - from));
    }
    const uint8_t *module = added.data + le(added.data + 4 + 4 * 4);
    CHECK(added.data + added.size - module == 24 + 72 && module[0] == 2 && le(module + 20) == 3);
    CHECK(module[24] == 0x00 && module[24 + 19] == 5 && module[48] == 0x01 && module[72] == 0x7f && module[44] == 2);
  } else CHECK(!"a sidecar grows by a module of three entries");
  // nothing to add: a copy; and a second pass over its own result adds one more module
  xl_blob copy = xh_trustcaches_sidecar_trusting(plain.data, plain.size, NULL, 0, &error);
  CHECK(copy.data && copy.data != plain.data && copy.size == plain.size && !memcmp(copy.data, plain.data, plain.size));
  free((void *)copy.data);
  if (added.data) {
    xl_blob twice = xh_trustcaches_sidecar_trusting(added.data, added.size, extra, 1, &error);
    CHECK(twice.data && twice.data[0] == 6 && xl_trustcaches_valid(twice.data, twice.size));
    free((void *)twice.data);
  }
  free((void *)added.data);
  // a sidecar that is not one
  uint8_t *broken = malloc(plain.size);
  memcpy(broken, plain.data, plain.size);
  broken[0] = 0;
  error = NULL;
  xl_blob refused = xh_trustcaches_sidecar_trusting(broken, plain.size, extra, 3, &error);
  CHECK(!refused.data && error && strstr(error, "malformed"));
  memcpy(broken, plain.data, plain.size);
  error = NULL;
  refused = xh_trustcaches_sidecar_trusting(broken, plain.size - 1, extra, 3, &error);       // cut short
  CHECK(!refused.data && error && strstr(error, "malformed"));
  error = NULL;
  refused = xh_trustcaches_sidecar_trusting(broken, 3, extra, 3, &error);
  CHECK(!refused.data && error);
  free(broken);
  // 127 modules take one more, 128 are the most there are
  static uint8_t full[4 + 128 * 4 + 128 * 48];
  size_t size = sidecar_of(full, 127);
  CHECK(xl_trustcaches_valid(full, size));
  xl_blob last = xh_trustcaches_sidecar_trusting(full, size, extra, 3, &error);
  CHECK(last.data && last.data[0] == 128 && xl_trustcaches_valid(last.data, last.size));
  if (last.data) {
    xl_blob over = xh_trustcaches_sidecar_trusting(last.data, last.size, extra, 3, &error);
    CHECK(!over.data && error && strstr(error, "128 modules"));
    xl_blob none = xh_trustcaches_sidecar_trusting(last.data, last.size, NULL, 0, &error);     // nothing to add is not refused
    CHECK(none.data && none.size == last.size);
    free((void *)none.data);
  }
  free((void *)last.data);
  size = sidecar_of(full, 128);
  error = NULL;
  xl_blob over = xh_trustcaches_sidecar_trusting(full, size, extra, 3, &error);
  CHECK(xl_trustcaches_valid(full, size) && !over.data && error && strstr(error, "128 modules"));
}

// A set without owner-trust.json: no owner module of its own, one made of the list's CDHashes alone.
static void test_trusting_no_owner(const xh_imageset *set)
{
  const char *error = NULL;
  uint8_t extra[2][20];
  memset(extra, 0, sizeof extra);
  extra[0][0] = 0x90; extra[1][0] = 0x20;
  xl_blob plain = xh_imageset_trustcaches(set, &error);
  CHECK(plain.data && plain.data[0] == 3 && plain.size == 4 + 12 + (24 + 72) + (24 + 48) + (24 + 24));
  xl_blob same = xh_imageset_trustcaches_trusting(set, NULL, 0, &error);
  CHECK(plain.data && same.data && same.size == plain.size && !memcmp(same.data, plain.data, plain.size));
  xl_blob more = xh_imageset_trustcaches_trusting(set, extra, 2, &error);
  CHECK(more.data && more.data[0] == 4 && more.size == plain.size + 4 + 24 + 48 && xl_trustcaches_valid(more.data, more.size));
  if (more.data && more.size == plain.size + 4 + 24 + 48) {
    const uint8_t *owner = more.data + more.size - (24 + 48);
    CHECK(owner[0] == 2 && le(owner + 20) == 2 && owner[24] == 0x20 && owner[48] == 0x90 && owner[44] == 2 && owner[68] == 2);
  }
  free((void *)plain.data);
  free((void *)same.data);
  free((void *)more.data);
}

int main(void)
{
  const char *error = NULL;
  static const uint8_t abc[32] = { 0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
                                   0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad };
  uint8_t d[32];
  xh_sha256 s;
  xh_sha256_init(&s); xh_sha256_update(&s, "abc", 3); xh_sha256_final(&s, d);
  CHECK(!memcmp(d, abc, 32));
  // the same in pieces, across the block boundary
  static uint8_t million[1000000];
  memset(million, 'a', sizeof million);
  xh_sha256_init(&s);
  for (size_t at = 0; at < sizeof million; at += 977) xh_sha256_update(&s, million + at, sizeof million - at < 977 ? sizeof million - at : 977);
  xh_sha256_final(&s, d);
  CHECK(d[0] == 0xcd && d[1] == 0xc7 && d[2] == 0x6e && d[31] == 0xd0);
  test_cdhash_parser();

  snprintf(dir, sizeof dir, "%s/test-imageset-XXXXXX", getenv("TMPDIR") && *getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
  if (!mkdtemp(dir)) { perror("mkdtemp"); return 2; }
  char sub[512];
  snprintf(sub, sizeof sub, "%s/trust", dir); mkdir(sub, 0700);
  snprintf(sub, sizeof sub, "%s/overlay", dir); mkdir(sub, 0700);
  snprintf(sub, sizeof sub, "%s/overlay/userland", dir); mkdir(sub, 0700);
  snprintf(sub, sizeof sub, "%s/overlay/userland/bin", dir); mkdir(sub, 0700);
  test_addon_files();

  // An image of two and a half chunks, and its hash list.
  enum { CHUNK = 1 << 20, IMAGE = CHUNK * 2 + CHUNK / 2 };
  uint8_t *image = malloc(IMAGE), list[32 + 3 * 32] = "OIHL1";
  for (size_t i = 0; i < IMAGE; i++) image[i] = (uint8_t)(i * 2654435761u >> 24);
  list[8] = 0; list[9] = 0; list[10] = 0x10; list[11] = 0;           // 1 MiB
  list[12] = 1;
  list[16] = 0; list[17] = 0; list[18] = 0x28;                        // 0x280000
  list[24] = 3;
  for (unsigned c = 0; c < 3; c++) {
    xh_sha256_init(&s);
    xh_sha256_update(&s, image + (size_t)c * CHUNK, c == 2 ? CHUNK / 2 : CHUNK);
    xh_sha256_final(&s, list + 32 + c * 32);
  }
  uint8_t trust[3][1024], helper[700];
  size_t trust_size[3] = { im4p(trust[0], "trst", 3, 0x10), im4p(trust[1], "trcs", 2, 0x40), im4p(trust[2], "trca", 1, 0x80) };
  memset(helper, 0x5a, sizeof helper);
  static const char owner[] = "{\"schema\": 1, \"cdhashes\": [\"ff000000000000000000000000000000000000aa\", \"0100000000000000000000000000000000000001\","
                              " \"ff000000000000000000000000000000000000aa\"], \"files\": []}";
  manifest_length = (size_t)snprintf(manifest, sizeof manifest,
    "{\n  \"format\": 1, \"name\": \"oneios-image\", \"build\": \"24A446\",\n  \"data\": {\"seed\": \"data.seed\", \"volume_uuid\": \"1B7DB2B7-5ECA-4FDA-98AF-55DF8632E355\","
    " \"volume_name\": \"Data\", \"case_sensitive\": true, \"store_gib\": 16},\n  \"tweaks\": {\"info\": {\"nested\": [1, {\"x\": \"a\\\"b\"}]}},\n  \"files\": [");
  entry("data.seed", "seed", 4, ", \"role\": \"data-seed\", \"format\": \"tar\"");
  entry("os.img", image, IMAGE, ", \"role\": \"os\", \"hashes\": \"os.img.hashes\", \"apfs\": {\"container_offset\": 0, \"volumes\": [{\"name\": \"OS\", \"uuid\": \"BBA627F7-F5DC-47E9-BD09-F4186021465B\", \"sealed\": false}]}");
  entry("os.img.hashes", list, sizeof list, ", \"role\": \"hashes\"");
  entry("overlay/userland/bin/oneios-seed", helper, sizeof helper, ", \"role\": \"overlay\"");
  entry("overlay/userland/owner-trust.json", owner, sizeof owner - 1, ", \"role\": \"overlay\"");
  entry("trust/app.trustcache", trust[2], trust_size[2], ", \"role\": \"trust-app\"");
  entry("trust/static.trustcache", trust[0], trust_size[0], ", \"role\": \"trust-static\"");
  entry("trust/system.trustcache", trust[1], trust_size[1], ", \"role\": \"trust-system\"");
  manifest_length += (size_t)snprintf(manifest + manifest_length, sizeof manifest - manifest_length, "\n  ]\n}\n");
  put("manifest.json", manifest, manifest_length);

  static xh_imageset set;
  CHECK(xh_imageset_load(dir, &set, &error) == 0);
  CHECK(set.nfiles == 8 && !strcmp(set.build, "24A446") && set.store_gib == 16 && !strcmp(set.data_name, "Data"));
  CHECK(!strcmp(set.data_uuid, "1B7DB2B7-5ECA-4FDA-98AF-55DF8632E355"));
  char path[600];
  snprintf(path, sizeof path, "%s/os.img", dir);
  const xh_imageset_file *os = xh_imageset_find(&set, path);
  CHECK(os && os == xh_imageset_role(&set, "os") && os->size == IMAGE && !strcmp(os->volume_uuid, "BBA627F7-F5DC-47E9-BD09-F4186021465B"));
  CHECK(!xh_imageset_find(&set, "nothing.img") && xh_imageset_role(&set, "data-seed"));

  // chunk verification: the image as written, then with one byte of the last chunk changed
  xh_verify *v = os ? xh_verify_open(&set, os, &error) : NULL;
  CHECK(v != NULL);
  int fd = open(path, O_RDWR);
  if (v) {
    CHECK(xh_verify_range(v, fd, 0, 512) == 0);
    CHECK(xh_verify_range(v, fd, CHUNK - 512, 1024) == 0);              // across two chunks
    CHECK(xh_verify_range(v, fd, IMAGE - 512, 1024) == -1);             // past the end
    CHECK(xh_verify_range(v, fd, IMAGE, 0) == 0);
    uint8_t flipped = (uint8_t)~image[IMAGE - 1];
    CHECK(pwrite(fd, &flipped, 1, IMAGE - 1) == 1);
    CHECK(xh_verify_range(v, fd, 2 * CHUNK, 512) == -1);                // the changed chunk is refused
    CHECK(xh_verify_range(v, fd, 0, 2 * CHUNK) == 0);                   // the others still pass
    CHECK(pwrite(fd, &image[IMAGE - 1], 1, IMAGE - 1) == 1);
    CHECK(xh_verify_range(v, fd, 2 * CHUNK, CHUNK / 2) == 0);
    CHECK(!memcmp(xh_verify_digest(v), xh_imageset_find(&set, "os.img.hashes")->sha256, 32));
    xh_verify_close(v);
  }
  close(fd);
  // a hash list that is not the manifest's
  list[40] ^= 1;
  put("os.img.hashes", list, sizeof list);
  CHECK(!xh_verify_open(&set, os, &error) && error);
  list[40] ^= 1;
  put("os.img.hashes", list, sizeof list);

  // the trust cache sidecar: three of Apple's modules and the owner's (two CDHashes, the repeated one once)
  xl_blob blob = xh_imageset_trustcaches(&set, &error);
  CHECK(blob.data && xl_trustcaches_valid(blob.data, blob.size));
  if (blob.data) {
    CHECK(blob.data[0] == 4 && blob.size == 4 + 16 + (24 + 72) + (24 + 48) + (24 + 24) + (24 + 48));
    const uint8_t *mine = blob.data + blob.size - 72;
    CHECK(mine[0] == 2 && mine[20] == 2 && mine[24] == 0x01 && mine[48] == 0xff && mine[44] == 2);
    test_trusting(&set, blob);
    free((void *)blob.data);
  }
  // the same set without owner-trust.json (its manifest line cut out)
  {
    static char saved[sizeof manifest];
    memcpy(saved, manifest, sizeof manifest);
    size_t saved_length = manifest_length;
    char *line = strstr(manifest, ",\n    {\"path\": \"overlay/userland/owner-trust.json\"");
    char *close = line ? strchr(line, '}') : NULL;
    CHECK(line && close);
    if (line && close) {
      memmove(line, close + 1, strlen(close + 1) + 1);
      manifest_length = strlen(manifest);
      put("manifest.json", manifest, manifest_length);
      static xh_imageset bare;
      CHECK(xh_imageset_load(dir, &bare, &error) == 0 && !xh_imageset_find(&bare, "overlay/userland/owner-trust.json"));
      test_trusting_no_owner(&bare);
    }
    memcpy(manifest, saved, sizeof manifest);
    manifest_length = saved_length;
    put("manifest.json", manifest, manifest_length);
  }
  // a watch's set: no SystemOS or AppOS and so no system/app trust cache, and the device and the board in the manifest
  {
    static char saved[sizeof manifest];
    memcpy(saved, manifest, sizeof manifest);
    size_t saved_length = manifest_length;
    const char *cut[] = { ",\n    {\"path\": \"trust/app.trustcache\"", ",\n    {\"path\": \"trust/system.trustcache\"" };
    for (unsigned i = 0; i < 2; i++) {
      char *line = strstr(manifest, cut[i]), *close = line ? strchr(line, '}') : NULL;
      CHECK(line && close);
      if (line && close) memmove(line, close + 1, strlen(close + 1) + 1);
    }
    char *at = strstr(manifest, "\"build\": \"24A446\",");
    CHECK(at != NULL);
    if (at) {
      static const char add[] = "\"device\": \"Watch7,1\", \"board\": \"n207sap\", ";
      memmove(at + sizeof add - 1, at, strlen(at) + 1);
      memcpy(at, add, sizeof add - 1);
    }
    manifest_length = strlen(manifest);
    put("manifest.json", manifest, manifest_length);
    static xh_imageset watch;
    CHECK(xh_imageset_load(dir, &watch, &error) == 0 && watch.nfiles == 6);
    CHECK(!strcmp(watch.device, "Watch7,1") && !strcmp(watch.board, "n207sap") && !xh_imageset_find(&watch, "trust/app.trustcache"));
    xl_blob one = xh_imageset_trustcaches(&watch, &error);
    CHECK(one.data && one.data[0] == 2 + 0);           // the static module and the owner module of owner-trust.json
    free((void *)one.data);
    // and the iOS set has no device in its manifest: ""
    CHECK(!set.device[0] && !set.board[0]);
    memcpy(manifest, saved, sizeof manifest);
    manifest_length = saved_length;
    put("manifest.json", manifest, manifest_length);
  }
  const uint8_t *payload;
  size_t length;
  CHECK(xh_im4p_payload(trust[0], trust_size[0], "trst", &payload, &length) && length == 96 && payload[0] == 2);
  CHECK(!xh_im4p_payload(trust[0], trust_size[0], "trca", &payload, &length));
  CHECK(!xh_im4p_payload(trust[0], trust_size[0] - 1, "trst", &payload, &length));     // cut short
  CHECK(!xh_im4p_payload(trust[0], 3, "trst", &payload, &length));
  // a trust cache that is not the manifest's
  trust[1][trust_size[1] - 1] ^= 1;
  put("trust/system.trustcache", trust[1], trust_size[1]);
  blob = xh_imageset_trustcaches(&set, &error);
  CHECK(!blob.data && error);

  // the device tree properties
  xl_adt_node *node = xl_adt_new("virtio-mmio-0");
  xh_imageset_describe(node, &(xh_disk_identity){ .role = "os", .verified = abc, .volume_uuid = os ? os->volume_uuid : "" });
  CHECK(xl_adt_get(node, "oneios,role") && xl_adt_get(node, "oneios,verified") && xl_adt_get(node, "oneios,verified")->length == 32);
  CHECK(xl_adt_get(node, "oneios,volume-uuid") && !xl_adt_get(node, "oneios,bytes"));
  xl_adt_free(node);

  // manifests that must be refused, and a folder without one
  static const char *const refused[] = {
    "{\"format\": 2, \"name\": \"oneios-image\", \"build\": \"x\", \"files\": []}",
    "{\"format\": 1, \"name\": \"other\", \"build\": \"x\", \"files\": []}",
    "{\"format\": 1, \"name\": \"oneios-image\", \"build\": \"x\", \"files\": []}",
    "{\"format\": 1, \"name\": \"oneios-image\", \"build\": \"x\", \"files\": [{\"path\": \"../etc\", \"size\": 1, \"sha256\": \"00\"}]}",
    "{\"format\": 1, \"name\": \"oneios-image\", \"build\": \"x\", \"files\": [{\"path\": \"a\", \"size\": 1, \"sha256\": \"zz\"}]}",
    "{\"format\": 1, \"name\": \"oneios-image\", \"build\": \"x\", \"files\": [",
    "",
  };
  for (unsigned i = 0; i < sizeof refused / sizeof *refused; i++) {
    put("manifest.json", refused[i], strlen(refused[i]));
    error = NULL;
    CHECK(xh_imageset_load(dir, &set, &error) == -1 && error);
  }
  snprintf(path, sizeof path, "%s/manifest.json", dir);
  unlink(path);
  CHECK(xh_imageset_load(dir, &set, &error) == 1);
  free(image);

  // A real set, when one is given: every hash list opens, the first and last chunk of each image verify,
  // and Apple's trust caches make a sidecar the loader takes.
  const char *real = getenv("ONEIOS_IMAGE_SET");
  if (real && *real) {
    CHECK(xh_imageset_load(real, &set, &error) == 0);
    static const char *const roles[] = { "os", "systemos", "app" };
    for (unsigned i = 0; i < 3; i++) {
      const xh_imageset_file *f = xh_imageset_role(&set, roles[i]);
      if (!f && i > 0 && !strncmp(set.device, "Watch", 5)) continue;        // a watch has no SystemOS or AppOS
      CHECK(f && *f->volume_uuid);
      if (!f) continue;
      snprintf(path, sizeof path, "%s/%s", real, f->path);
      fd = open(path, O_RDONLY);
      v = xh_verify_open(&set, f, &error);
      CHECK(fd >= 0 && v);
      if (fd >= 0 && v) {
        CHECK(xh_verify_range(v, fd, 0, 4096) == 0);
        CHECK(xh_verify_range(v, fd, f->size - 4096, 4096) == 0);
      }
      xh_verify_close(v);
      if (fd >= 0) close(fd);
      printf("real set: %s volume %s, first and last chunk verified\n", f->path, f->volume_uuid);
    }
    printf("real set: build %s, device \"%s\", board \"%s\"\n", set.build, set.device, set.board);
    blob = xh_imageset_trustcaches(&set, &error);
    CHECK(blob.data && xl_trustcaches_valid(blob.data, blob.size));
    if (blob.data) printf("real set: trust cache sidecar, %u modules, %zu bytes\n", (unsigned)blob.data[0], blob.size);
    else printf("real set: trust caches: %s\n", error);
    free((void *)blob.data);
  }

  char command[400];
  snprintf(command, sizeof command, "rm -rf '%s'", dir);
  if (system(command)) failed++;
  printf("test_imageset: %d checks, %d failed\n", checks, failed);
  return failed != 0;
}
