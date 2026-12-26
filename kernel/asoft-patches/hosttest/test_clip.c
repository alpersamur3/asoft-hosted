/* Host test of kernel 0151's clip (hosttest/ios16.sh): the function from the patch's own + lines. */
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "clip.c"
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
int main(void)
{
	char b[1024];
	strcpy(b, "debug=0x14e -v wdt=-1 oneios-hid16=1 oneios-ls-keep=3");
	asoft_bootargs_clip_to(b, 608);                      /* fits: unchanged */
	CHECK(!strcmp(b, "debug=0x14e -v wdt=-1 oneios-hid16=1 oneios-ls-keep=3"));
	asoft_bootargs_clip_to(b, 25);                        /* 24 characters at most, cut at a word */
	CHECK(!strcmp(b, "debug=0x14e -v wdt=-1"));
	strcpy(b, "debug=0x14e -v wdt=-1");
	asoft_bootargs_clip_to(b, 22);                        /* exactly fits with its NUL */
	CHECK(!strcmp(b, "debug=0x14e -v wdt=-1"));
	asoft_bootargs_clip_to(b, 21);
	CHECK(!strcmp(b, "debug=0x14e -v"));
	strcpy(b, "averyveryverylongword rest");
	asoft_bootargs_clip_to(b, 10);                        /* no space to cut at: cut in the word */
	CHECK(!strcmp(b, "averyvery"));
	strcpy(b, "abc def");
	asoft_bootargs_clip_to(b, 0);                         /* no buffer: nothing */
	CHECK(!strcmp(b, "abc def"));
	char big[1100]; memset(big, 'a', 903); for (int i = 9; i < 903; i += 10) big[i] = ' '; big[903] = 0;
	asoft_bootargs_clip_to(big, 608);
	CHECK(strlen(big) <= 607 && strlen(big) > 590);
	if (failures) return 1;
	printf("test_clip: ok\n");
	return 0;
}
