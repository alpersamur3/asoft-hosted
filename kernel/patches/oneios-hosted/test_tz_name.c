/*
 * Host test of 0103's pure parts (the zone name check and the seed-default check of macOS's time zone from asoft_tz):
 * the two functions are cut out of the patch between its ASOFT_TZ_PURE markers, so the test runs the patch's own text.
 *   cc -std=c11 -Wall -Wextra -Werror -I DIR test_tz_name.c   (DIR holds tz_pure.inc, made by kernel/tests/host.sh)
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define ASOFT_TZ_MAX 64
#include "tz_pure.inc"

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

int
main(void)
{
	CHECK(asoft_tz_name_ok("Europe/Istanbul"));
	CHECK(asoft_tz_name_ok("UTC"));
	CHECK(asoft_tz_name_ok("Etc/GMT+3"));
	CHECK(asoft_tz_name_ok("America/Argentina/Buenos_Aires"));
	CHECK(asoft_tz_name_ok("America/Port-au-Prince"));
	CHECK(!asoft_tz_name_ok(""));
	CHECK(!asoft_tz_name_ok("/Europe/Istanbul"));
	CHECK(!asoft_tz_name_ok("Europe/"));
	CHECK(!asoft_tz_name_ok("Europe//Istanbul"));
	CHECK(!asoft_tz_name_ok("../etc/passwd"));
	CHECK(!asoft_tz_name_ok("Europe/../../x"));
	CHECK(!asoft_tz_name_ok("Europe/.hidden"));
	CHECK(!asoft_tz_name_ok("Europe/Istan bul"));
	CHECK(!asoft_tz_name_ok("Europe/Istanbul\n"));
	CHECK(!asoft_tz_name_ok("Europe/Istanbul;rm"));
	char longname[ASOFT_TZ_MAX + 8];
	memset(longname, 'a', sizeof(longname) - 1);
	longname[sizeof(longname) - 1] = '\0';
	CHECK(!asoft_tz_name_ok(longname));
	longname[ASOFT_TZ_MAX - 1] = '\0';
	CHECK(asoft_tz_name_ok(longname));
	longname[ASOFT_TZ_MAX] = '\0';

	CHECK(asoft_tz_is_seed_default("/var/db/timezone/zoneinfo/US/Pacific"));
	CHECK(asoft_tz_is_seed_default("/var/db/timezone/zoneinfo/America/Los_Angeles"));
	CHECK(!asoft_tz_is_seed_default("/var/db/timezone/zoneinfo/Europe/Istanbul"));
	CHECK(!asoft_tz_is_seed_default("/var/db/timezone/zoneinfo/US/Pacific-New"));
	CHECK(!asoft_tz_is_seed_default(""));
	CHECK(!asoft_tz_is_seed_default("Pacific"));
	if (failures) {
		return 1;
	}
	printf("tz name tests passed\n");
	return 0;
}
