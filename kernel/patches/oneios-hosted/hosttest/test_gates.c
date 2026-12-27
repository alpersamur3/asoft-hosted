/*
 * Host test of the iOS 16 gates of kernel 0148 (port policy) and 0149 (arm64e slices): their default functions, taken from the patches'
 * own + lines, with a stand-in for PE_parse_boot_argn. Without any of the iOS 16 boot arguments (an iOS 27, macOS or watchOS boot)
 * the port policy is NOT relaxed and arm64e slices ARE graded; oneios-legacy-registered-ports=1 (an iOS 16 image set) flips both;
 * the switches of their own win either way.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
static const char *bootargs = "";
static int PE_parse_boot_argn(const char *name, void *out, size_t size)
{
	char key[80]; snprintf(key, sizeof key, "%s=", name);
	for (const char *p = bootargs; (p = strstr(p, key)); p++)
		if (p == bootargs || p[-1] == ' ') { int v = atoi(p + strlen(key)); memcpy(out, &v, size < sizeof v ? size : sizeof v); return 1; }
	return 0;
}
#define XNU_HOSTED 1
#include "gates.c"
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static void reset(const char *args) { bootargs = args; hosted_ios16_ports = -1; hosted_arm64e_slices = -1; }
int main(void)
{
	reset("-v debug=0x14e");                                       /* iOS 27, macOS, watchOS */
	CHECK(!hosted_ios16_port_policy() && hosted_arm64e_slices_on());
	reset("oneios-legacy-registered-ports=1");                      /* an iOS 16 image set */
	CHECK(hosted_ios16_port_policy() && !hosted_arm64e_slices_on());
	reset("oneios-legacy-registered-ports=0");
	CHECK(!hosted_ios16_port_policy() && hosted_arm64e_slices_on());
	reset("oneios-legacy-registered-ports=1 oneios-ios16-port-policy=0 oneios-arm64e-slices=1");
	CHECK(!hosted_ios16_port_policy() && hosted_arm64e_slices_on());
	reset("oneios-ios16-port-policy=1 oneios-arm64e-slices=0");
	CHECK(hosted_ios16_port_policy() && !hosted_arm64e_slices_on());
	if (failures) return 1;
	printf("test_gates: ok\n");
	return 0;
}
