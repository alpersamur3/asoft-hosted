/* The decision of 0192 on the host: mlock and munlock join 0190's number for platform binaries; one line per name+number. */
#include <stdio.h>
#include "asoft_sandbox_unix.h"

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("line %d: %s\n", __LINE__, #x); } } while (0)

int
main(void)
{
	const int yes[] = { 203, 204, 498 };
	for (int i = 0; i < 3; i++) {
		CHECK(asoft_sbx_unix_listed(1, yes[i], 1));
		CHECK(!asoft_sbx_unix_listed(1, yes[i], 0));
		CHECK(!asoft_sbx_unix_listed(0, yes[i], 1));
	}
	CHECK(!asoft_sbx_unix_listed(1, 202, 1));
	CHECK(!asoft_sbx_unix_listed(1, 205, 1));
	CHECK(!asoft_sbx_unix_listed(1, 324, 1));      /* mlockall stays with the profile */
	int listed = 0;
	for (int n = -1; n < 70000; n++) {
		listed += asoft_sbx_unix_listed(1, n, 1);
	}
	CHECK(listed == 3);

	static unsigned long long seen[ASOFT_SBX_UNIX_SEEN];
	static unsigned int count;
	CHECK(asoft_sbx_unix_first_of(seen, &count, "biometrickitd", 203));
	CHECK(!asoft_sbx_unix_first_of(seen, &count, "biometrickitd", 203));
	CHECK(asoft_sbx_unix_first_of(seen, &count, "biometrickitd", 204));
	CHECK(asoft_sbx_unix_first_of(seen, &count, "backboardd", 203));
	CHECK(asoft_sbx_unix_first_of(seen, &count, "backboardd", 498));
	const char *longname = "a-name-that-is-much-longer-than-the-sixty-four-bytes-of-the-key-buffer-xxxxxxxx";
	CHECK(asoft_sbx_unix_first_of(seen, &count, longname, 203));
	CHECK(!asoft_sbx_unix_first_of(seen, &count, longname, 203));
	printf("0192 decision: %d checks, %d failed\n", checks, failed);
	return failed != 0;
}
