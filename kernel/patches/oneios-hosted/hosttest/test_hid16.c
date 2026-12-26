/*
 * Host test of kernel 0145's rewrite of iOS 27 digitizer events into iOS 16's IOKit layout (hosttest/ios16.sh builds it):
 * hosted_hid16_element and its helpers, taken from the patch's own + lines into hid16.c. Cases from the A56 fork's dumped touch
 * entry (OneiOS tests/test_hid16.c, Akshay CM); pressure, auxiliary pressure, twist and the six orientation values are IOFixed here
 * (20H392's IOHIDEventGetFloatValueWithOptions scales them by 2^-16), where upstream expected floats.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "hid16.c"

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void putd(uint8_t *p, double d) { uint64_t v; memcpy(&v, &d, 8); put64(p, v); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void header(uint8_t *p, uint64_t sender, uint32_t count)
{
	put64(p, 0x1122334455667788ull); put64(p + 8, sender); put32(p + 16, 0); put32(p + 20, 0); put32(p + 24, count);
}

static void digitizer(uint8_t *ev, double x, double y, uint32_t identity)
{
	put32(ev, 0xa0); put32(ev + 4, 11); put32(ev + 8, 0x3); put32(ev + 12, 1);
	putd(ev + 16, x); putd(ev + 24, y); putd(ev + 32, 0.0);
	put32(ev + 40, 0); put32(ev + 44, 2); put32(ev + 48, identity); put32(ev + 52, 0x804); put32(ev + 56, 0); put32(ev + 60, 0);
	putd(ev + 64, 0.25); putd(ev + 72, 0.0); putd(ev + 80, -1.5);
	put32(ev + 88, 2);
	putd(ev + 96, 5.0); putd(ev + 104, 5.0); putd(ev + 112, 0.0); putd(ev + 120, 0.0); putd(ev + 128, 0.0); putd(ev + 136, 0.0);
	put32(ev + 144, 7); put32(ev + 148, 8); put32(ev + 152, 9);
}

int main(void)
{
	enum { H = 28, IN = 0xa0, OUT = 0x68, LEN = 0x178 };
	uint8_t e[LEN];
	memset(e, 0xee, sizeof(e));
	header(e, 0x100000abcull, 2);
	digitizer(e + H, 0.50002, 0.43588, 2);
	header(e + H + IN, 0x100000abcull, 1);
	digitizer(e + H + IN + H, 0.50002, 0.43588, 2);
	uint8_t hdr[H];
	memcpy(hdr, e, H);
	CHECK(hosted_hid16_element(e, LEN));
	CHECK(memcmp(e, hdr, H) == 0);
	for (unsigned i = 0; i < 2; i++) {
		const uint8_t *o = e + H + i * OUT;
		CHECK(get32(o) == OUT && get32(o + 4) == 11 && get32(o + 8) == 0x3 && get32(o + 12) == 1);
		CHECK(get32(o + 16) == 32769);                          /* 0.50002 * 65536 = 32769.3 */
		CHECK(get32(o + 20) == 28565);
		CHECK(get32(o + 24) == 0);
		CHECK(get32(o + 32) == 2 && get32(o + 36) == 2 && get32(o + 40) == 0x804);
		CHECK(get32(o + 52) == 16384 && get32(o + 56) == 0 && (int32_t)get32(o + 60) == -98304);   /* 0.25, 0, -1.5 as IOFixed */
		CHECK(get32(o + 64) == 2);
		CHECK(get32(o + 68) == 5 * 65536 && get32(o + 72) == 5 * 65536 && get32(o + 76) == 0 && get32(o + 92) == 7 && get32(o + 96) == 8 && get32(o + 100) == 9);
	}
	bool zero = true;
	for (unsigned i = H + 2 * OUT; i < LEN; i++) zero = zero && e[i] == 0;
	CHECK(zero);
	uint8_t once[LEN];
	memcpy(once, e, LEN);
	CHECK(!hosted_hid16_element(e, LEN));
	CHECK(memcmp(e, once, LEN) == 0);
	uint8_t k[LEN];
	header(k, 1, 2); digitizer(k + H, 0.5, 0.5, 1); header(k + H + IN, 1, 1); digitizer(k + H + IN + H, 0.5, 0.5, 1);
	put32(k + H + 4, 3);
	memcpy(once, k, LEN);
	CHECK(!hosted_hid16_element(k, LEN) && memcmp(k, once, LEN) == 0);
	put32(k + H + 4, 11); put64(k + H + IN + 8, 2);
	memcpy(once, k, LEN);
	CHECK(!hosted_hid16_element(k, LEN) && memcmp(k, once, LEN) == 0);
	CHECK(!hosted_hid16_element(k, H + IN - 1));
	uint64_t b; double d = -0.5;
	memcpy(&b, &d, 8);
	CHECK((int32_t)hosted_hid16_fixed(b) == -32768);
	d = 1e12; memcpy(&b, &d, 8);
	CHECK(hosted_hid16_fixed(b) == 0x7fffffffu);
	d = 1e-30; memcpy(&b, &d, 8);
	CHECK(hosted_hid16_fixed(b) == 0);
	if (failures) { printf("test_hid16: %d failures\n", failures); return 1; }
	printf("test_hid16: ok\n");
	return 0;
}
