/*
 * OneiOS hosted, 0081 (upstream OneiOS 0121): the pure parts of the service boot add-on. Included once by kern_exec.c inside
 * #if XNU_HOSTED. Only strlen/strcmp/strncmp/memcpy/snprintf/strlcpy and the fixed-width types are used here, so a host
 * test can include this file after <string.h>, <stdint.h> and <stdio.h> (and a strlcpy of its own where libc has none).
 */

/* A service name accepted by oneios-init (NAME_MAX_LEN is 48 there), checked without a temporary copy. */
__attribute__((unused)) static int
oneios_service_leaf(const char *name, size_t length)
{
	if (length == 0 || length >= 48 || name[0] == '.') {
		return 0;
	}
	for (size_t i = 0; i < length; ++i) {
		const char c = name[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) {
			return 0;
		}
	}
	return 1;
}

/* 0081 (upstream 0121): only these four OneiOS-owned areas, with modes oneios-init and the payload loader can safely use. */
__attribute__((unused)) static int
oneios_service_addon_valid(const char *name, uint32_t mode, uint64_t size)
{
	const char *relative = name + sizeof("oneios/") - 1;
	if (!strncmp(relative, "services.d/", sizeof("services.d/") - 1)) {
		const char *leaf = relative + sizeof("services.d/") - 1;
		const size_t length = strlen(leaf);
		if (length <= sizeof(".conf") - 1 || strcmp(leaf + length - (sizeof(".conf") - 1), ".conf") ||
		    !oneios_service_leaf(leaf, length - (sizeof(".conf") - 1))) {
			return 0;
		}
		return mode == 0644 && size != 0;
	}
	if (!strncmp(relative, "enabled/", sizeof("enabled/") - 1)) {
		const char *leaf = relative + sizeof("enabled/") - 1;
		return oneios_service_leaf(leaf, strlen(leaf)) && mode == 0644 && size == 0;
	}
	if (!strcmp(relative, "bin/oneios-init")) {
		return mode == 0755 && size != 0;
	}

	if (!strncmp(relative, "sapd/", sizeof("sapd/") - 1)) {
		const char *part = relative + sizeof("sapd/") - 1;
		if (!*part || (mode != 0644 && mode != 0755)) {
			return 0;
		}
		for (const char *c = part;; ++c) {
			if (*c != '/' && *c != 0) {
				if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
				    *c == '-' || *c == '_' || *c == '.')) {
					return 0;
				}
				continue;
			}
			if (c == part || part[0] == '.') {
				return 0;
			}
			if (*c == 0) {
				return 1;
			}
			part = c + 1;
		}
	}
	return 0;
}

/*
 * Does this add-on (the NGPUADD2 blob of `bytes` bytes, `count` entries) contain oneios/enabled/NAME? The caller has already
 * validated the whole blob in native_gpu_addon_install; this walk still checks every length against `bytes` so that it can
 * never read past the add-on on its own (the host test feeds it truncated blobs).
 */
__attribute__((unused)) static int
oneios_service_addon_has_enabled(const uint8_t *addon, uint64_t bytes, uint32_t count, const char *name)
{
	char wanted[80];
	const int written = snprintf(wanted, sizeof(wanted), "oneios/enabled/%s", name);
	if (written < 0 || (size_t)written >= sizeof(wanted) || bytes < 24) {
		return 0;
	}
	uint64_t at = 24;
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t name_bytes = 0;
		uint64_t packed = 0;
		if (bytes - at < 24) {
			return 0;
		}
		memcpy(&name_bytes, addon + at, 4);
		memcpy(&packed, addon + at + 16, 8);
		at += 24;
		const uint64_t name_padded = ((uint64_t)name_bytes + 7) & ~7ULL;
		if (name_bytes == 0 || bytes - at < name_padded || packed > bytes) {
			return 0;
		}
		const char *candidate = (const char *)(addon + at);
		/* The name is NUL-terminated inside its own name_bytes, so the strcmp below stops within the blob. */
		if (candidate[name_bytes - 1] == 0 && !strcmp(candidate, wanted)) {
			return 1;
		}
		const uint64_t packed_padded = (packed + 7) & ~7ULL;
		at += name_padded;
		if (bytes - at < packed_padded) {
			return 0;
		}
		at += packed_padded;
	}
	return 0;
}

/*
 * 0082 (upstream OneiOS 0124): list helpers of the sapd DYLD insert. Also pure, so the host test covers them.
 */

/* Is `leaf` one of the comma-separated items of `list`? Exact match, empty items are ignored, nothing is allocated. */
__attribute__((unused)) static int
oneios_list_has(const char *list, const char *leaf)
{
	const size_t length = strlen(leaf);
	if (length == 0) {
		return 0;
	}
	const char *item = list;
	while (*item) {
		const char *end = item;
		while (*end && *end != ',') {
			++end;
		}
		if ((size_t)(end - item) == length && !strncmp(item, leaf, length)) {
			return 1;
		}
		item = *end ? end + 1 : end;
	}
	return 0;
}

/* A library leaf name below /private/var/oneios/sapd/lib: 1..63 characters of [A-Za-z0-9._-], not starting with '.'. */
__attribute__((unused)) static int
oneios_lib_name_ok(const char *name, size_t length)
{
	if (length == 0 || length > 63 || name[0] == '.') {
		return 0;
	}
	for (size_t i = 0; i < length; ++i) {
		const char c = name[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) {
			return 0;
		}
	}
	return 1;
}

/*
 * DYLD_INSERT_LIBRARIES=/private/var/oneios/sapd/lib/NAME[:...] for the comma-separated leaf names in `libs`. Returns 0 and
 * fills `out`, or -1 (out holds an empty string) for an empty list, a bad or empty name, or a result that does not fit.
 */
__attribute__((unused)) static int
oneios_sapd_env_build(const char *libs, char *out, size_t out_size)
{
	static const char prefix[] = "DYLD_INSERT_LIBRARIES=", directory[] = "/private/var/oneios/sapd/lib/";
	size_t used = 0;
	unsigned names = 0;
	if (out_size == 0) {
		return -1;
	}
	out[0] = 0;
	if (out_size < sizeof(prefix)) {
		return -1;
	}
	memcpy(out, prefix, sizeof(prefix));
	used = sizeof(prefix) - 1;
	const char *item = libs;
	for (;;) {
		const char *end = item;
		while (*end && *end != ',') {
			++end;
		}
		const size_t length = (size_t)(end - item);
		if (!oneios_lib_name_ok(item, length)) {
			out[0] = 0;
			return -1;
		}
		/* separator + directory + name + NUL must fit */
		const size_t need = (names ? 1 : 0) + (sizeof(directory) - 1) + length + 1;
		if (out_size - used < need) {
			out[0] = 0;
			return -1;
		}
		if (names) {
			out[used++] = ':';
		}
		memcpy(out + used, directory, sizeof(directory) - 1);
		used += sizeof(directory) - 1;
		memcpy(out + used, item, length);
		used += length;
		out[used] = 0;
		++names;
		if (!*end) {
			break;
		}
		item = end + 1;
	}
	return 0;
}

/*
 * OneiOS hosted (0083, ours): pure helpers of the sapd diagnostics (the dyld policy override, the hook's kernel log channel
 * and the library-file name filter). Also host-tested. Only these helpers need size_t and uint64_t.
 */

/*
 * The answer AMFI gives to dyld's __mac_syscall("AMFI", 90, ...) is a bit set. Two bits matter for the DYLD insert:
 * bit 1 (0x2) = environment variables with paths (DYLD_INSERT_LIBRARIES and friends) are allowed,
 * bit 5 (0x20) = a failed library insertion does not kill the process.
 */
#define ASOFT_AMFI_DYLD_ALLOW_PATH_VARS         0x2ULL
#define ASOFT_AMFI_DYLD_ALLOW_FAILED_INSERT     0x20ULL

/*
 * The dyld policy answer to hand to a gated process. override == 0: AMFI's own answer (0 if AMFI failed, as dyld does).
 * Otherwise AMFI's answer (0 if it failed) with the two bits above forced on.
 */
__attribute__((unused)) static uint64_t
asoft_sapd_policy_bits(uint64_t amfi, int error, int override)
{
	const uint64_t base = error ? 0 : amfi;
	if (override == 0) {
		return base;
	}
	return base | ASOFT_AMFI_DYLD_ALLOW_PATH_VARS | ASOFT_AMFI_DYLD_ALLOW_FAILED_INSERT;
}

/*
 * Make a user-supplied line safe to print, in place: stop at the first NUL or after cap-1 bytes, drop trailing '\n' and '\r',
 * replace every byte outside 0x20..0x7e with '?', NUL-terminate. Returns the length. cap == 0 touches nothing.
 */
__attribute__((unused)) static size_t
asoft_line_clean(char *s, size_t cap)
{
	size_t n = 0;
	if (cap == 0) {
		return 0;
	}
	while (n < cap - 1 && s[n] != '\0') {
		++n;
	}
	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
		--n;
	}
	for (size_t i = 0; i < n; ++i) {
		const unsigned char c = (unsigned char)s[i];
		if (c < 0x20 || c > 0x7e) {
			s[i] = '?';
		}
	}
	s[n] = '\0';
	return n;
}

/* Does `name` start with `prefix`? An empty prefix matches everything. */
__attribute__((unused)) static int
asoft_name_has_prefix(const char *name, const char *prefix)
{
	return strncmp(name, prefix, strlen(prefix)) == 0;
}

/*
 * OneiOS hosted (0085, ours): is `path` a file directly inside the sapd hook-library directory? True iff it contains
 * "/oneios/sapd/lib/" followed by at least one more character and no further '/'.
 */
__attribute__((unused)) static int
asoft_path_in_sapd_lib(const char *path)
{
	static const char dir[] = "/oneios/sapd/lib/";
	const size_t dir_length = sizeof(dir) - 1;

	for (const char *p = path; *p != '\0'; ++p) {
		if (*p == '/' && strncmp(p, dir, dir_length) == 0) {
			const char *tail = p + dir_length;
			if (*tail == '\0') {
				continue;
			}
			int slash = 0;
			for (const char *q = tail; *q != '\0'; ++q) {
				if (*q == '/') {
					slash = 1;
					break;
				}
			}
			if (!slash) {
				return 1;
			}
		}
	}
	return 0;
}

/*
 * Append "POLICY E" to the NUL-terminated list in buf (cap bytes in all), after ", " when the list is not empty.
 * Never writes past cap; a piece that does not fit is cut (the list stays NUL-terminated). cap == 0 touches nothing.
 */
__attribute__((unused)) static void
asoft_refusers_add(char *buf, size_t cap, const char *policy, int error)
{
	size_t length = 0;

	if (cap == 0) {
		return;
	}
	while (length < cap && buf[length] != '\0') {
		++length;
	}
	if (length >= cap) {
		buf[cap - 1] = '\0';
		return;
	}
	if (cap - length <= 1) {
		return;
	}
	snprintf(buf + length, cap - length, "%s%s %d", length != 0 ? ", " : "", policy, error);
}
