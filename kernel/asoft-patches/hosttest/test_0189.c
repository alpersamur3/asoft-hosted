/* The decision of 0189 on the host: platform or not, the target port, listed or not, switched off; one line per process. */
#include <stdio.h>
#include "asoft_sandbox_allow.h"

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("line %d: %s\n", __LINE__, #x); } } while (0)

int
main(void)
{
	/* the three listed calls, platform */
	CHECK(asoft_sbx_listed(1, ASOFT_SBX_MIG, 3215, 1, 1));
	CHECK(asoft_sbx_listed(1, ASOFT_SBX_TRAP, 95, 1, 0));
	CHECK(asoft_sbx_listed(1, ASOFT_SBX_MIG, 1000, 1, ASOFT_SBX_TO_CLOCK));
	/* clock_get_time only on a clock port: not on the own task port, not on another port */
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 1000, 1, ASOFT_SBX_TO_OWN_TASK));
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 1000, 1, ASOFT_SBX_TO_OTHER));
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 1000, 0, ASOFT_SBX_TO_CLOCK));
	CHECK(!asoft_sbx_listed(0, ASOFT_SBX_MIG, 1000, 1, ASOFT_SBX_TO_CLOCK));
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 3215, 1, ASOFT_SBX_TO_CLOCK));
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 1001, 1, ASOFT_SBX_TO_CLOCK));    /* clock_get_attributes */
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_TRAP, 1000, 1, ASOFT_SBX_TO_CLOCK));
	/* another task's space */
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 3215, 1, 0));
	/* not a platform binary */
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 3215, 0, 1));
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_TRAP, 95, 0, 0));
	/* switched off */
	CHECK(!asoft_sbx_listed(0, ASOFT_SBX_MIG, 3215, 1, 1));
	CHECK(!asoft_sbx_listed(0, ASOFT_SBX_TRAP, 95, 1, 0));
	/* not listed: the neighbours, the other table's number, what the log also refuses */
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 3214, 1, 1));    /* mach_port_insert_right */
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 3216, 1, 1));
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 2881, 1, 1));    /* io_service_get_matching_services_bin */
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_MIG, 95, 1, 1));
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_TRAP, 3215, 1, 1));
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_TRAP, 93, 1, 0));     /* mk_timer_arm */
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_TRAP, 44, 1, 0));     /* task_name_for_pid */
	CHECK(!asoft_sbx_listed(1, ASOFT_SBX_TRAP, 45, 1, 0));     /* task_for_pid */
	CHECK(!asoft_sbx_listed(1, 2, 95, 1, 1));
	/* over all numbers: the trap alone for another port, with the own task port 3215 too, with a clock port 1000 too */
	static const int expect[3] = { 1, 2, 2 };
	for (int target = 0; target < 3; target++) {
		int listed = 0;
		for (int kind = 0; kind < 2; kind++) {
			for (int n = 0; n < 60000; n++) {
				listed += asoft_sbx_listed(1, kind, n, 1, target);
			}
		}
		CHECK(listed == expect[target]);
	}
	/* one line per process and call */
	static unsigned long long seen[ASOFT_SBX_SEEN];
	static unsigned int count;
	CHECK(asoft_sbx_first(seen, &count, 119, ASOFT_SBX_MIG, 3215));
	CHECK(!asoft_sbx_first(seen, &count, 119, ASOFT_SBX_MIG, 3215));
	CHECK(asoft_sbx_first(seen, &count, 119, ASOFT_SBX_TRAP, 95));
	CHECK(asoft_sbx_first(seen, &count, 251, ASOFT_SBX_MIG, 3215));
	int lines = 0;
	for (int pid = 1000; pid < 1200; pid++) {
		lines += asoft_sbx_first(seen, &count, pid, ASOFT_SBX_TRAP, 95);
	}
	CHECK(lines == ASOFT_SBX_SEEN - 3);
	CHECK(!asoft_sbx_first(seen, &count, 119, ASOFT_SBX_MIG, 3215));
	printf("0189 decision: %d checks, %d failed\n", checks, failed);
	return failed != 0;
}
