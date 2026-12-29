/* Host test of the pure helpers in oneios_service_addon.inc (patches 0080, 0081, 0082 and 0083). */
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef strlcpy_defined_by_libc
__attribute__((unused)) static size_t
test_strlcpy(char *dst, const char *src, size_t size)
{
	size_t n = strlen(src);
	if (size) {
		size_t c = n >= size ? size - 1 : n;
		memcpy(dst, src, c);
		dst[c] = 0;
	}
	return n;
}
#define strlcpy test_strlcpy
#endif

#include "oneios_service_addon.inc"

static int checks, failed;
#define CHECK(cond) do { checks++; if (!(cond)) { failed++; printf("FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

/* A blob in the real NGPUADD2 format. */
struct blob { uint8_t *p; uint64_t n, cap; uint32_t count; };
static void
blob_init(struct blob *b)
{
	b->cap = 4096; b->p = calloc(1, b->cap); b->n = 24; b->count = 0;
	memcpy(b->p, "NGPUADD2", 8);
}
static void
blob_add(struct blob *b, const char *name, uint32_t mode, uint64_t size, uint64_t packed)
{
	uint32_t name_bytes = (uint32_t)strlen(name) + 1;
	uint64_t np = (name_bytes + 7) & ~7ULL, pp = (packed + 7) & ~7ULL;
	uint8_t *q = b->p + b->n;
	memcpy(q, &name_bytes, 4); memcpy(q + 4, &mode, 4); memcpy(q + 8, &size, 8); memcpy(q + 16, &packed, 8);
	memcpy(q + 24, name, name_bytes);
	memset(q + 24 + np, 0xaa, pp);
	b->n += 24 + np + pp;
	b->count++;
}
static void
blob_seal(struct blob *b)
{
	memcpy(b->p + 8, &b->count, 4);
	memcpy(b->p + 16, &b->n, 8);
}

/* Exactly-sized copy so ASan sees any read past the end. */
static int
has_enabled_exact(const struct blob *b, uint64_t bytes, uint32_t count, const char *name)
{
	uint8_t *copy = malloc(bytes ? bytes : 1);
	memcpy(copy, b->p, bytes);
	int r = oneios_service_addon_has_enabled(copy, bytes, count, name);
	free(copy);
	return r;
}

int
main(void)
{
	/* service leaf */
	char l47[64], l48[64];
	memset(l47, 'a', 47); l47[47] = 0;
	memset(l48, 'a', 48); l48[48] = 0;
	CHECK(!oneios_service_leaf("", 0));
	CHECK(oneios_service_leaf("a", 1));
	CHECK(oneios_service_leaf(l47, 47));
	CHECK(!oneios_service_leaf(l48, 48));
	CHECK(!oneios_service_leaf(".hidden", 7));
	CHECK(oneios_service_leaf("a.b-c_D9", 8));
	CHECK(!oneios_service_leaf("a b", 3));
	CHECK(!oneios_service_leaf("a/b", 3));
	CHECK(!oneios_service_leaf("a:b", 3));

	/* addon_valid */
	CHECK(oneios_service_addon_valid("oneios/services.d/sapd.conf", 0644, 10));
	CHECK(!oneios_service_addon_valid("oneios/services.d/sapd.conf", 0755, 10));
	CHECK(!oneios_service_addon_valid("oneios/services.d/sapd.conf", 0644, 0));
	CHECK(!oneios_service_addon_valid("oneios/services.d/.conf", 0644, 10));
	CHECK(!oneios_service_addon_valid("oneios/services.d/sapd", 0644, 10));
	CHECK(!oneios_service_addon_valid("oneios/services.d/a/b.conf", 0644, 10));
	CHECK(!oneios_service_addon_valid("oneios/services.d/.x.conf", 0644, 10));
	CHECK(oneios_service_addon_valid("oneios/enabled/sapd", 0644, 0));
	CHECK(!oneios_service_addon_valid("oneios/enabled/sapd", 0644, 1));
	CHECK(!oneios_service_addon_valid("oneios/enabled/sapd", 0755, 0));
	CHECK(!oneios_service_addon_valid("oneios/enabled/", 0644, 0));
	CHECK(!oneios_service_addon_valid("oneios/enabled/a/b", 0644, 0));
	CHECK(oneios_service_addon_valid("oneios/bin/oneios-init", 0755, 100));
	CHECK(!oneios_service_addon_valid("oneios/bin/oneios-init", 0644, 100));
	CHECK(!oneios_service_addon_valid("oneios/bin/oneios-init", 0755, 0));
	CHECK(!oneios_service_addon_valid("oneios/bin/other", 0755, 100));
	CHECK(oneios_service_addon_valid("oneios/sapd/lib/libhakios-mescal.dylib", 0755, 5));
	CHECK(oneios_service_addon_valid("oneios/sapd/conf.json", 0644, 5));
	CHECK(!oneios_service_addon_valid("oneios/sapd/conf.json", 0600, 5));
	CHECK(!oneios_service_addon_valid("oneios/sapd/.hidden", 0644, 5));
	CHECK(!oneios_service_addon_valid("oneios/sapd/lib/.hidden", 0644, 5));
	CHECK(!oneios_service_addon_valid("oneios/sapd/a//b", 0644, 5));
	CHECK(!oneios_service_addon_valid("oneios/sapd/", 0644, 5));
	CHECK(!oneios_service_addon_valid("oneios/sapd/a/", 0644, 5));
	CHECK(!oneios_service_addon_valid("oneios/sapd/a b", 0644, 5));
	CHECK(!oneios_service_addon_valid("oneios/other/x", 0644, 5));
	CHECK(!oneios_service_addon_valid("oneios/", 0644, 5));

	/* has_enabled on a real-format blob */
	struct blob b;
	blob_init(&b);
	blob_add(&b, "addons/x.bundle/Info.plist", 0644, 10, 7);
	blob_add(&b, "oneios/services.d/sapd.conf", 0644, 10, 9);
	blob_add(&b, "oneios/enabled/sapd", 0644, 0, 8);
	blob_add(&b, "oneios/enabled/other-service", 0644, 0, 1);
	blob_seal(&b);
	CHECK(has_enabled_exact(&b, b.n, b.count, "sapd"));
	CHECK(has_enabled_exact(&b, b.n, b.count, "other-service"));
	CHECK(!has_enabled_exact(&b, b.n, b.count, "sap"));
	CHECK(!has_enabled_exact(&b, b.n, b.count, "sapd2"));
	CHECK(!has_enabled_exact(&b, b.n, b.count, "services.d/sapd.conf"));
	CHECK(!has_enabled_exact(&b, b.n, b.count, ""));
	{
		char longname[100];
		memset(longname, 'x', 99); longname[99] = 0;
		CHECK(!has_enabled_exact(&b, b.n, b.count, longname));
	}
	/* count larger than the real entries: must stop at the end */
	CHECK(!has_enabled_exact(&b, b.n, b.count + 1000, "absent"));
	CHECK(has_enabled_exact(&b, b.n, b.count + 1000, "sapd"));
	/* truncated at every length: never reads past, never crashes */
	for (uint64_t cut = 0; cut < b.n; ++cut) {
		int r = has_enabled_exact(&b, cut, b.count, "other-service");
		CHECK(r == (cut >= b.n - 8));
	}
	CHECK(!has_enabled_exact(&b, 10, b.count, "sapd"));
	CHECK(!has_enabled_exact(&b, 0, 0, "sapd"));
	CHECK(!has_enabled_exact(&b, 24, 0, "sapd"));
	/* hostile: huge packed / name_bytes with no NUL */
	{
		struct blob h;
		blob_init(&h);
		blob_add(&h, "oneios/enabled/zzz", 0644, 0, 8);
		uint64_t huge = ~0ULL;
		memcpy(h.p + 24 + 16, &huge, 8);
		blob_seal(&h);
		CHECK(!has_enabled_exact(&h, h.n, h.count, "other"));
		uint32_t nb = 0xffffffffu;
		memcpy(h.p + 24, &nb, 4);
		CHECK(!has_enabled_exact(&h, h.n, h.count, "zzz"));
		nb = 0;
		memcpy(h.p + 24, &nb, 4);
		CHECK(!has_enabled_exact(&h, h.n, h.count, "zzz"));
		free(h.p);
	}
	free(b.p);

	/* list match */
	CHECK(oneios_list_has("appstored,weatherd", "appstored"));
	CHECK(oneios_list_has("appstored,weatherd", "weatherd"));
	CHECK(!oneios_list_has("appstored,weatherd", "weather"));
	CHECK(!oneios_list_has("appstored,weatherd", "appstore"));
	CHECK(!oneios_list_has("appstored,weatherd", "appstoredx"));
	CHECK(!oneios_list_has("appstored,weatherd", ""));
	CHECK(!oneios_list_has("", "appstored"));
	CHECK(!oneios_list_has("", ""));
	CHECK(oneios_list_has(",,a,,b,", "a"));
	CHECK(oneios_list_has(",,a,,b,", "b"));
	CHECK(!oneios_list_has(",,a,,b,", ""));
	CHECK(oneios_list_has("only", "only"));
	CHECK(!oneios_list_has("a,b", "a,b"));

	/* lib names */
	char l63[80], l64[80];
	memset(l63, 'x', 63); l63[63] = 0;
	memset(l64, 'x', 64); l64[64] = 0;
	CHECK(oneios_lib_name_ok("libhakios-mescal.dylib", 22));
	CHECK(oneios_lib_name_ok("a", 1));
	CHECK(oneios_lib_name_ok(l63, 63));
	CHECK(!oneios_lib_name_ok(l64, 64));
	CHECK(!oneios_lib_name_ok("", 0));
	CHECK(!oneios_lib_name_ok(".hidden.dylib", 13));
	CHECK(!oneios_lib_name_ok("a/b", 3));
	CHECK(!oneios_lib_name_ok("a:b", 3));
	CHECK(!oneios_lib_name_ok("a b", 3));
	CHECK(!oneios_lib_name_ok("a,b", 3));
	CHECK(oneios_lib_name_ok("A_b-1.dylib", 11));

	/* env build */
	char out[1024];
	CHECK(oneios_sapd_env_build("libhakios-mescal.dylib", out, sizeof(out)) == 0);
	CHECK(!strcmp(out, "DYLD_INSERT_LIBRARIES=/private/var/oneios/sapd/lib/libhakios-mescal.dylib"));
	CHECK(oneios_sapd_env_build("a.dylib,b.dylib", out, sizeof(out)) == 0);
	CHECK(!strcmp(out, "DYLD_INSERT_LIBRARIES=/private/var/oneios/sapd/lib/a.dylib:/private/var/oneios/sapd/lib/b.dylib"));
	CHECK(oneios_sapd_env_build("a,../b", out, sizeof(out)) == -1 && !out[0]);
	CHECK(oneios_sapd_env_build("a,.b", out, sizeof(out)) == -1);
	CHECK(oneios_sapd_env_build("", out, sizeof(out)) == -1 && !out[0]);
	CHECK(oneios_sapd_env_build("a,,b", out, sizeof(out)) == -1);
	CHECK(oneios_sapd_env_build("a,", out, sizeof(out)) == -1);
	CHECK(oneios_sapd_env_build(",a", out, sizeof(out)) == -1);
	{
		/* exact fit and one byte short, for one library and for two */
		const char *want = "DYLD_INSERT_LIBRARIES=/private/var/oneios/sapd/lib/a.dylib";
		size_t need = strlen(want) + 1;
		char *small = malloc(need);
		CHECK(oneios_sapd_env_build("a.dylib", small, need) == 0 && !strcmp(small, want));
		free(small);
		small = malloc(need - 1);
		CHECK(oneios_sapd_env_build("a.dylib", small, need - 1) == -1 && !small[0]);
		free(small);
		const char *want2 = "DYLD_INSERT_LIBRARIES=/private/var/oneios/sapd/lib/a:/private/var/oneios/sapd/lib/b";
		need = strlen(want2) + 1;
		small = malloc(need);
		CHECK(oneios_sapd_env_build("a,b", small, need) == 0 && !strcmp(small, want2));
		free(small);
		small = malloc(need - 1);
		CHECK(oneios_sapd_env_build("a,b", small, need - 1) == -1);
		free(small);
		char tiny[5];
		CHECK(oneios_sapd_env_build("a", tiny, sizeof(tiny)) == -1);
		CHECK(oneios_sapd_env_build("a", tiny, 0) == -1);
		CHECK(oneios_sapd_env_build("a", out, 1) == -1);
	}
	{
		/* many libraries overflowing 1024 */
		char many[900];
		many[0] = 0;
		for (int i = 0; i < 40; ++i) {
			strcat(many, i ? ",lib-number-x.dylib" : "lib-number-x.dylib");
		}
		CHECK(oneios_sapd_env_build(many, out, 1024) == -1 && !out[0]);
	}

	{
		/* 0083: the dyld policy bits */
		CHECK(ASOFT_AMFI_DYLD_ALLOW_PATH_VARS == 0x2 && ASOFT_AMFI_DYLD_ALLOW_FAILED_INSERT == 0x20);
		CHECK(asoft_sapd_policy_bits(0x0, 0, 0) == 0x0);
		CHECK(asoft_sapd_policy_bits(0x5, 0, 0) == 0x5);
		CHECK(asoft_sapd_policy_bits(0x5, 1, 0) == 0x0);
		CHECK(asoft_sapd_policy_bits(0x5, -1, 0) == 0x0);
		CHECK(asoft_sapd_policy_bits(0x0, 0, 1) == 0x22);
		CHECK(asoft_sapd_policy_bits(0x5, 0, 1) == 0x27);
		CHECK(asoft_sapd_policy_bits(0x22, 0, 1) == 0x22);
		CHECK(asoft_sapd_policy_bits(0x5, 1, 1) == 0x22);
		CHECK(asoft_sapd_policy_bits(0xffffffffffffffffULL, 0, 1) == 0xffffffffffffffffULL);
		CHECK(asoft_sapd_policy_bits(0x1000000000000000ULL, 0, 7) == 0x1000000000000022ULL);
	}
	{
		/* 0083: asoft_line_clean, on exactly-sized heap copies so ASan sees any overrun */
		char *s;
		size_t n;
		s = strdup("hello world\n");
		n = asoft_line_clean(s, strlen(s) + 1);
		CHECK(n == 11 && !strcmp(s, "hello world"));
		free(s);
		s = strdup("a\r\n\r\n");
		n = asoft_line_clean(s, strlen(s) + 1);
		CHECK(n == 1 && !strcmp(s, "a"));
		free(s);
		s = strdup("\n");
		n = asoft_line_clean(s, 2);
		CHECK(n == 0 && s[0] == 0);
		free(s);
		s = strdup("tab\there \x01\x7f\xc3\xa9 end");
		n = asoft_line_clean(s, strlen(s) + 1);
		CHECK(n == strlen(s) && !strcmp(s, "tab?here ???? end"));
		free(s);
		s = strdup("a\nb");
		n = asoft_line_clean(s, 4);
		CHECK(n == 3 && !strcmp(s, "a?b"));
		free(s);
		/* cap cuts the line: at most cap-1 bytes are kept, and a trailing newline at the cut is dropped */
		s = malloc(10);
		memcpy(s, "abcdefghi", 10);
		n = asoft_line_clean(s, 5);
		CHECK(n == 4 && !strcmp(s, "abcd"));
		free(s);
		s = malloc(8);
		memcpy(s, "abc\ndefg", 8);
		n = asoft_line_clean(s, 5);
		CHECK(n == 3 && !strcmp(s, "abc"));
		free(s);
		/* no NUL inside cap bytes (as a copyinstr that hit its limit): still terminated inside the buffer */
		s = malloc(4);
		memcpy(s, "wxyz", 4);
		n = asoft_line_clean(s, 4);
		CHECK(n == 3 && s[3] == 0 && !memcmp(s, "wxy", 3));
		free(s);
		/* cap 1: empty string, cap 0: nothing touched */
		s = malloc(1);
		s[0] = 'q';
		n = asoft_line_clean(s, 1);
		CHECK(n == 0 && s[0] == 0);
		s[0] = 'q';
		n = asoft_line_clean(s, 0);
		CHECK(n == 0 && s[0] == 'q');
		free(s);
		s = strdup("");
		n = asoft_line_clean(s, 1);
		CHECK(n == 0 && !s[0]);
		free(s);
	}
	{
		/* 0083: asoft_name_has_prefix */
		CHECK(asoft_name_has_prefix("libhakios-mescal.dylib", "libhakios"));
		CHECK(asoft_name_has_prefix("libhakios", "libhakios"));
		CHECK(!asoft_name_has_prefix("libhaki", "libhakios"));
		CHECK(!asoft_name_has_prefix("xlibhakios", "libhakios"));
		CHECK(!asoft_name_has_prefix("LIBHAKIOS", "libhakios"));
		CHECK(!asoft_name_has_prefix("", "libhakios"));
		CHECK(asoft_name_has_prefix("anything", ""));
		CHECK(asoft_name_has_prefix("", ""));
	}

	{
		/* 0085: asoft_path_in_sapd_lib */
		CHECK(asoft_path_in_sapd_lib("/private/var/oneios/sapd/lib/libhakios-mescal.dylib"));
		CHECK(asoft_path_in_sapd_lib("/oneios/sapd/lib/x"));
		CHECK(!asoft_path_in_sapd_lib("/oneios/sapd/lib/"));
		CHECK(!asoft_path_in_sapd_lib("/oneios/sapd/lib/sub/libhakios.dylib"));
		CHECK(!asoft_path_in_sapd_lib("/oneios/sapd/lib"));
		CHECK(!asoft_path_in_sapd_lib("/private/var/oneios/sapd/bin/libhakios.dylib"));
		CHECK(!asoft_path_in_sapd_lib(""));

		/* 0085: asoft_refusers_add */
		char b[32] = "";
		asoft_refusers_add(b, sizeof(b), "Sandbox", 1);
		CHECK(strcmp(b, "Sandbox 1") == 0);
		asoft_refusers_add(b, sizeof(b), "AMFI", 13);
		CHECK(strcmp(b, "Sandbox 1, AMFI 13") == 0);
		asoft_refusers_add(b, sizeof(b), "Quarantine", -2);
		CHECK(strcmp(b, "Sandbox 1, AMFI 13, Quarantine ") == 0);
		asoft_refusers_add(b, sizeof(b), "More", 5);
		CHECK(strcmp(b, "Sandbox 1, AMFI 13, Quarantine ") == 0);
		/* exact cuts: cap 6 holds 5 characters + NUL */
		char c[6] = "";
		asoft_refusers_add(c, sizeof(c), "Sandbox", 1);
		CHECK(strcmp(c, "Sandb") == 0);
		asoft_refusers_add(c, sizeof(c), "X", 1);
		CHECK(strcmp(c, "Sandb") == 0);
		/* cap 0 and cap 1 */
		char d[2] = { 'z', 'z' };
		asoft_refusers_add(d, 0, "A", 1);
		CHECK(d[0] == 'z' && d[1] == 'z');
		d[0] = '\0';
		asoft_refusers_add(d, 1, "A", 1);
		CHECK(d[0] == '\0' && d[1] == 'z');
		/* guard bytes after the buffer stay untouched */
		char g[16 + 4];
		memset(g, 'g', sizeof(g));
		g[0] = '\0';
		asoft_refusers_add(g, 16, "ABCDEFGH", 12345);
		CHECK(strcmp(g, "ABCDEFGH 12345") == 0);
		asoft_refusers_add(g, 16, "Z", 9);
		CHECK(strcmp(g, "ABCDEFGH 12345,") == 0);
		CHECK(g[16] == 'g' && g[19] == 'g');
		/* an unterminated full buffer is terminated, not read past */
		char u[4] = { 'a', 'b', 'c', 'd' };
		asoft_refusers_add(u, sizeof(u), "P", 1);
		CHECK(u[3] == '\0');
	}

	printf("%d checks, %d failed\n", checks, failed);
	return failed ? 1 : 0;
}
