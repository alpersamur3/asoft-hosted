/* The decision of 0190 on the host: the number, platform or not, switched off; one line per process name. */
#include <stdio.h>
#include "asoft_sandbox_unix.h"

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("line %d: %s\n", __LINE__, #x); } } while (0)

int
main(void)
{
	CHECK(asoft_sbx_unix_listed(1, 498, 1));
	CHECK(!asoft_sbx_unix_listed(1, 498, 0));      /* not a platform binary */
	CHECK(!asoft_sbx_unix_listed(0, 498, 1));      /* switched off */
	CHECK(!asoft_sbx_unix_listed(0, 498, 0));
	CHECK(!asoft_sbx_unix_listed(1, 496, 1));      /* mach_eventlink_signal */
	CHECK(!asoft_sbx_unix_listed(1, 497, 1));      /* mach_eventlink_wait_until */
	CHECK(!asoft_sbx_unix_listed(1, 499, 1));      /* work_interval_ctl */
	int listed = 0;
	for (int n = -1; n < 70000; n++) {
		listed += asoft_sbx_unix_listed(1, n, 1);
	}
	CHECK(listed == 1);
	/* one line per process name */
	static unsigned long long seen[ASOFT_SBX_UNIX_SEEN];
	static unsigned int count;
	CHECK(asoft_sbx_unix_first(seen, &count, "backboardd"));
	CHECK(!asoft_sbx_unix_first(seen, &count, "backboardd"));
	CHECK(asoft_sbx_unix_first(seen, &count, "audiomxd"));
	CHECK(asoft_sbx_unix_first(seen, &count, "backboard"));
	CHECK(asoft_sbx_unix_first(seen, &count, ""));
	CHECK(!asoft_sbx_unix_first(seen, &count, ""));
	int lines = 0;
	for (int i = 0; i < 200; i++) {
		char name[16];
		snprintf(name, sizeof(name), "p%d", i);
		lines += asoft_sbx_unix_first(seen, &count, name);
	}
	CHECK(lines == ASOFT_SBX_UNIX_SEEN - 4);
	CHECK(!asoft_sbx_unix_first(seen, &count, "backboardd"));
	CHECK(!asoft_sbx_unix_first(seen, &count, "new"));
	printf("0190 decision: %d checks, %d failed\n", checks, failed);
	return failed != 0;
}
