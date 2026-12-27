/*
 * Host test of hosted 0125 (kernel/tests/host.sh builds it): oneios_jobs_list_add, taken from
 * 0125-disable-jobs-add.patch's own lines into add.c. Checks: labels appended after a comma; "-" and an empty list take
 * the added labels alone; empty names skipped; a label that would not fit whole is left out with the rest (the list
 * stays a list of whole labels, NUL-terminated); the count of labels added.
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "add.c"

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

int
main(void)
{
	char l[64];

	strcpy(l, "com.apple.a,com.apple.b");
	CHECK(oneios_jobs_list_add(l, sizeof(l), "com.apple.c,com.apple.d") == 2);
	CHECK(strcmp(l, "com.apple.a,com.apple.b,com.apple.c,com.apple.d") == 0);

	strcpy(l, "-");
	CHECK(oneios_jobs_list_add(l, sizeof(l), "x.y") == 1 && strcmp(l, "x.y") == 0);

	l[0] = '\0';
	CHECK(oneios_jobs_list_add(l, sizeof(l), ",,x.y,,z.w,") == 2 && strcmp(l, "x.y,z.w") == 0);

	strcpy(l, "a");
	CHECK(oneios_jobs_list_add(l, sizeof(l), "") == 0 && strcmp(l, "a") == 0);

	char small[12];
	strcpy(small, "aaaa");                       /* 4 used; ",bbbbbb" makes 11 + NUL = 12: fits */
	CHECK(oneios_jobs_list_add(small, sizeof(small), "bbbbbb,cc") == 1);
	CHECK(strcmp(small, "aaaa,bbbbbb") == 0);    /* ",cc" would make 14: left out */
	strcpy(small, "aaaa");
	CHECK(oneios_jobs_list_add(small, sizeof(small), "bbbbbbb") == 0 && strcmp(small, "aaaa") == 0);

	if (failures == 0) {
		printf("0125: oneios_jobs_list_add: 7 cases\n");
	}
	return failures != 0;
}
