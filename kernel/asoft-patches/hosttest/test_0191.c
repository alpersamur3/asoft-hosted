/* The decision of 0191 on the host: check-in, other ids, non-platform, bootstrap port, switched off; one line per triple. */
#include <stdio.h>
#include "asoft_msg_filter.h"

static int checks, failed;
#define CHECK(x) do { checks++; if (!(x)) { failed++; printf("line %d: %s\n", __LINE__, #x); } } while (0)

int
main(void)
{
	CHECK(ASOFT_MSG_CHECK_IN == 0x77303074u);
	CHECK(asoft_msg_decide(1, 1, ASOFT_MSG_CHECK_IN, 0) == ASOFT_MSG_PASS);
	CHECK(asoft_msg_decide(1, 1, ASOFT_MSG_CHECK_IN, 1) == ASOFT_MSG_REFUSE_QUIET);    /* to the bootstrap port */
	CHECK(asoft_msg_decide(1, 0, ASOFT_MSG_CHECK_IN, 0) == ASOFT_MSG_AS_BEFORE);       /* not a platform binary */
	CHECK(asoft_msg_decide(1, 0, 100, 0) == ASOFT_MSG_AS_BEFORE);
	CHECK(asoft_msg_decide(0, 1, ASOFT_MSG_CHECK_IN, 0) == ASOFT_MSG_AS_BEFORE);       /* switched off */
	CHECK(asoft_msg_decide(0, 1, 100, 0) == ASOFT_MSG_AS_BEFORE);
	const unsigned int other[] = { 0, 100, 0x10000000, 0x78303074, 0x77303075, 0x30307477, 0xffffffff };
	for (unsigned int i = 0; i < sizeof(other) / sizeof(*other); i++) {
		CHECK(asoft_msg_decide(1, 1, other[i], 0) == ASOFT_MSG_REFUSE_QUIET);
		CHECK(asoft_msg_decide(1, 1, other[i], 1) == ASOFT_MSG_REFUSE_QUIET);
	}

	static unsigned long long seen[ASOFT_MSG_SEEN];
	static unsigned int count;
	CHECK(asoft_msg_first(seen, &count, "WebContent", 1, "a"));
	CHECK(!asoft_msg_first(seen, &count, "WebContent", 1, "a"));
	CHECK(asoft_msg_first(seen, &count, "WebContent", 2, "a"));
	CHECK(asoft_msg_first(seen, &count, "WebContent", 0x01000001, "a"));
	CHECK(asoft_msg_first(seen, &count, "WebContent", 1, "b"));
	CHECK(asoft_msg_first(seen, &count, "GPU", 1, "a"));
	CHECK(asoft_msg_first(seen, &count, "ab", 1, "c"));
	CHECK(asoft_msg_first(seen, &count, "a", 1, "bc"));      /* the ends of the names are kept apart */
	CHECK(asoft_msg_first(seen, &count, "", 0, ""));
	CHECK(!asoft_msg_first(seen, &count, "", 0, ""));
	int lines = 0;
	for (unsigned int i = 0; i < 200; i++) {
		lines += asoft_msg_first(seen, &count, "p", 1000 + i, "s");
	}
	CHECK(lines == ASOFT_MSG_SEEN - 8);
	CHECK(!asoft_msg_first(seen, &count, "WebContent", 1, "a"));
	CHECK(!asoft_msg_first(seen, &count, "new", 1, "a"));
	printf("0191 decision: %d checks, %d failed\n", checks, failed);
	return failed != 0;
}
