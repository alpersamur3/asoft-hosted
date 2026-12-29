// SPDX-License-Identifier: MIT
// ASoftware: the stand-in linked where UniXNU's recipe links Apple's source corecrypto, which may not be redistributed.
/*
 * What the kernel keeps of UniXNU's source corecrypto: nothing but the one symbol it references
 * (osfmk/prng/prng_random.c, source_corecrypto14_bootstrap) and the 32-byte field the kernel-collection emitter
 * seals. A boot collection that carries Apple's own com.apple.kec.corecrypto starts that kext as the only crypto
 * provider before this symbol is reached; a collection without it panics here instead of running a provider.
 */
typedef int kern_return_t;
struct kmod_info;

kern_return_t
corecrypto_kext_start(struct kmod_info *info, void *data)
{
	(void)info;
	(void)data;
	return 5; /* KERN_FAILURE */
}

__attribute__((used, section("__TEXT,__fips_hmacs")))
const unsigned char corecrypto_stub_fips_hmac_field[32] = { 0 };
