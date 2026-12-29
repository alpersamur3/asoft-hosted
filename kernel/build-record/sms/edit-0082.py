#!/usr/bin/env python3
# Applies hosted 0082 (Messages' migration mark) to a copy of the build's bsd/kern/kern_exec.c.
#   edit-0082.py IN OUT
import sys

src = open(sys.argv[1], encoding='utf-8').read()

FUNC = r'''#if XNU_HOSTED
/*
 * OneiOS hosted (0082): Messages' own record that the data migration ran, for a Data store whose seed skipped it. The seed
 * tells DataMigrator that this build's data is migrated already (com.apple.migration LastSystemVersion and
 * DMLastMigrationResults), so no migrator plug-in runs at the first boot, MessagesDataMigrator's neither, and that plug-in is
 * what calls IMDSystemMigrationSetHasMigrated(): it keeps the build as kIMDPersistenceLastBuild in mobile's
 * com.apple.imdsmsrecordstore. IMDPersistence's IMDSystemMigrationOccurred() wants that value equal to ProductBuildVersion
 * (_CFCopySystemVersionDictionary) besides DMIsMigrationNeeded() false, and until then IMDNotificationsController
 * -postNotificationsWithContext: posts nothing ("We don't post notifications during system migration", printed only with
 * IMOSLogging on). Phone, 2026-12-06/07, 24A446: an incoming SMS was stored and counted on the badge, but no banner and no
 * sound came, also from a sender in Contacts, and the Data store's com.apple.imdsmsrecordstore.plist was an empty dictionary.
 * Here, before launchd (so before cfprefsd), the key is written with the build of /System/Library/CoreServices/
 * SystemVersion.plist when the domain's file is missing, an empty binary dictionary (42 bytes) or an XML dictionary without
 * it; a file that names the key, or holds other keys in binary form, is left alone. The file is mobile's (501:501, 0600).
 * oneios-messages-migrated=0: nothing done, nothing printed. One line:
 *   oneios-messages: kIMDPersistenceLastBuild 24A446: written (the domain was an empty dictionary)   or: there already: kept
 */
static int
oneios_messages_read(const char *path, char *text, size_t cap, size_t *length, vfs_context_t ctx)
{
	vnode_t vp = NULLVP;
	*length = 0;
	int error = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
	if (error) {
		return error;
	}
	off_t size = -1;
	int resid = 0;
	(void)vnode_size(vp, &size, ctx);
	if (size < 0 || (size_t)size >= cap) {
		error = EFBIG;
	} else if (size > 0) {
		error = vn_rdwr(UIO_READ, vp, (caddr_t)text, (int)size, 0, UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid,
		    vfs_context_proc(ctx));
	}
	vnode_close(vp, FREAD, ctx);
	if (!error && resid) {
		error = EIO;
	}
	if (!error) {
		*length = (size_t)size;
		text[*length] = 0;
	}
	return error;
}

/* Whether the bytes hold the text anywhere (a binary property list has NULs before its strings, so not strnstr). */
static bool
oneios_messages_has(const char *text, size_t length, const char *what)
{
	size_t n = strlen(what);
	for (size_t i = 0; n > 0 && i + n <= length; i++) {
		if (text[i] == what[0] && !memcmp(text + i, what, n)) {
			return true;
		}
	}
	return false;
}

static int
oneios_messages_owner(const char *path, vfs_context_t ctx)
{
	vnode_t vp = NULLVP;
	int error = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
	if (error) {
		return error;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_SET(&va, va_uid, 501);
	VATTR_SET(&va, va_gid, 501);
	VATTR_SET(&va, va_mode, 0600);
	error = vnode_setattr(vp, &va, ctx);
	int close_error = vnode_close(vp, FREAD, ctx);
	return error ? error : close_error;
}

static void
oneios_messages_migrated(void)
{
	static const char version[] = "/System/Library/CoreServices/SystemVersion.plist";
	static const char path[] = "/private/var/mobile/Library/Preferences/com.apple.imdsmsrecordstore.plist";
	static const char name[] = "kIMDPersistenceLastBuild";
	static const char head[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n<dict>\n";
	static const char tail[] = "</dict>\n</plist>\n";
	uint32_t enabled = 1;
	(void)PE_parse_boot_argn("oneios-messages-migrated", &enabled, sizeof(enabled));
	if (enabled == 0) {
		return;
	}
	vfs_context_t ctx = vfs_context_current();
	const size_t cap = 16 * 1024;
	char *text = kalloc_data(cap, Z_WAITOK | Z_ZERO);
	if (text == NULL) {
		return;
	}
	char build[24] = "", entry[96];
	size_t length = 0;
	int error = oneios_messages_read(version, text, cap, &length, ctx);
	char *at = error ? NULL : strnstr(text, "<key>ProductBuildVersion</key>", length);
	at = at ? strnstr(at, "<string>", length - (size_t)(at - text)) : NULL;
	if (at != NULL) {
		at += strlen("<string>");
		size_t n = 0;
		while (at + n < text + length && n < sizeof(build) - 1 && ((at[n] >= '0' && at[n] <= '9') ||
		    (at[n] >= 'A' && at[n] <= 'Z') || (at[n] >= 'a' && at[n] <= 'z'))) {
			n++;
		}
		if (n > 0 && at + n < text + length && at[n] == '<') {
			memcpy(build, at, n);
			build[n] = 0;
		}
	}
	if (build[0] == 0) {
		printf("oneios-messages: no ProductBuildVersion in %s (%d): nothing written\n", version, error);
		kfree_data(text, cap);
		return;
	}
	snprintf(entry, sizeof(entry), "\t<key>%s</key>\n\t<string>%s</string>\n", name, build);
	const size_t room = strlen(head) + strlen(entry) + strlen(tail) + 2;
	const char *said = NULL;
	bool fresh = false, write = false;
	error = oneios_messages_read(path, text, cap - room, &length, ctx);
	if (error == ENOENT) {
		fresh = write = true;
		said = "written (the domain had no file)";
	} else if (error) {
		said = "the file there is not readable: left alone";
	} else if (oneios_messages_has(text, length, name)) {
		said = oneios_messages_has(text, length, build) ? "there already: kept" : "there with another build: left alone";
	} else if (length == 42 && !memcmp(text, "bplist00\xd0", 9)) {
		fresh = write = true;
		said = "written (the domain was an empty dictionary)";
	} else if (length >= 6 && !memcmp(text, "bplist", 6)) {
		said = "the file there keeps other keys in binary form: left alone";
	} else {
		char *top = strnstr(text, "<plist", length);
		char *open = top ? strnstr(top, "<dict>", length - (size_t)(top - text)) : NULL;
		if (open != NULL) {
			char *in = open + strlen("<dict>");
			size_t add = strlen(entry);
			memmove(in + 1 + add, in, (size_t)(text + length - in));
			in[0] = '\n';
			memcpy(in + 1, entry, add);
			length += 1 + add;
			write = true;
			said = "written (added to the domain's XML)";
		} else if (top != NULL && strnstr(top, "<dict/>", length - (size_t)(top - text))) {
			fresh = write = true;
			said = "written (the domain was an empty XML dictionary)";
		} else {
			said = "the file there has no top dictionary: left alone";
		}
	}
	if (fresh) {
		length = strlcpy(text, head, cap);
		length = strlcat(text, entry, cap);
		length = strlcat(text, tail, cap);
	}
	if (write) {
		error = native_gpu_addon_write(path, (const uint8_t *)text, length, 0600, ctx);
		if (error <= 0) {
			error = oneios_messages_owner(path, ctx);
		}
		if (error > 0) {
			printf("oneios-messages: %s %s: not written (%d)\n", name, build, error);
			said = NULL;
		}
	}
	if (said != NULL) {
		printf("oneios-messages: %s %s: %s\n", name, build, said);
	}
	kfree_data(text, cap);
}
#endif /* XNU_HOSTED */
'''

ANCHOR = '#if XNU_HOSTED\n/*\n * OneiOS hosted (0057): the swap files\' folder.'
assert src.count(ANCHOR) == 1, 'anchor 0057'
src = src.replace(ANCHOR, FUNC + ANCHOR)

CALL = '\toneios_jobs_disable();' + ' ' * 24 + '/* 0053 */\n'
assert src.count(CALL) == 1, 'call 0053'
src = src.replace(CALL, CALL + '\toneios_messages_migrated();' + ' ' * 19 + '/* 0082 */\n')

open(sys.argv[2], 'w', encoding='utf-8', newline='\n').write(src)
print('ok')
