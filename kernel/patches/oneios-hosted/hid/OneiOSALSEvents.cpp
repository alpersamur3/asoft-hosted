// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel (sensors-als, 2026-11-25): the light sensor's events as an iPhone's SPU ambient light sensor sends them.
//
// With oneios-als-spu=1 the light sensor's HID device (drivers/brightness/OneiOSALSDevice.cpp) is an Apple vendor {0xff00, 4}
// device on the SPU transport, and the collection's IOHIDEventDriver takes it (a personality of OneiOSHidInput.cpp). That driver
// makes no ambient light event of any report (IOHIDFamily-2238.120.5's IOHIDEventDriver.cpp has no such parser), so the device
// carries the lux in the three fields of an accelerometer (X the lux's low 15 bits, Y the rest, Z the millilux below one lux;
// drivers/brightness/oneios_als_hid.h), which the driver turns into an accelerometer event, and this file's wrapper of that one
// driver's dispatchEvent turns each such event into an ambient light event before it goes on: IOHIDEvent::setType(12) gives the
// event the ambient light sensor's data (initWithType frees the old data and allocates the new type's, IOHIDEvent.cpp), then the
// level (0xC0000), raw channel 0 (0xC0001) and the illuminance (0xC000B, the field Jesvi-iOS's inject_sensors.c gives
// CoreBrightness; ios-redfin's 0971 sets it with setIntegerValue in its kernel) are the lux. Every other event of the driver goes on
// unchanged.
//
// The wrapper is NativeHidInput's edge wrapper (UniXNU ShengHidInput 24f1f3f, NativeHidInput.cpp namespace edge, BSD-2-Clause-Patent)
// for a second driver: a copy of the driver's vtable with slot 198 (dispatchEvent) replaced, each slot checked against the table of
// IOHIDEventDriver's 220 discriminators that NativeHidInput carries (exported by staged/hid_motion.rs: oneios_hid_driver_slots)
// before the copy is used, and only for IOHIDEventDriver itself. IOHIDEvent's virtuals at the pin: getType 18, setType 19,
// setIntegerValue 24, getFixedValue 25 (NativeHidInput's numbering; setType follows getType in IOHIDEvent.h). Their discriminators
// are clang's of each slot's mangled name; the formula gives NativeHidInput's proven 0x8758, 0x02c5, 0x130e and 0xf637 for the
// others, and 0x856b for setType.
//
// Unknown until a phone boot [U]: whether CoreBrightness takes this service (its usage pair, Built-In, VendorID 0x5ac and
// ALSCurveInfo are what Jesvi-iOS found it checks on iOS 16.5) and reads the level or the illuminance on 24A446.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <string.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSMetaClass.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

#include "oneios_als_hid.h"

extern "C" {
// [0] 1 another class, 2 a slot that did not check out, 3 wrapped, 4 no slot table; [1] slots copied; [2] the first slot that did not
// check out. Events: [0] sensor events converted/augmented, [1] other events passed on; last values.
volatile uint32_t oneios_als_spu_install[3];
volatile uint64_t oneios_als_spu_events[2];
volatile uint32_t oneios_als_spu_last_lux;
volatile uint32_t oneios_prox_spu_install[3];
volatile uint64_t oneios_prox_spu_events[2];
volatile uint32_t oneios_prox_spu_last_near;
volatile uint32_t oneios_baro_spu_install[3];
volatile uint64_t oneios_baro_spu_events[2];
volatile uint32_t oneios_baro_spu_last_pa;
const uint16_t *oneios_hid_driver_slots(unsigned *count) __attribute__((weak));
int oneios_als_spu_wrap(IORegistryEntry *driver);
int oneios_prox_spu_wrap(IORegistryEntry *driver);
int oneios_baro_spu_wrap(IORegistryEntry *driver);
}

namespace {
enum { kDispatch = 198, kGetType = 18, kSetType = 19, kGetInteger = 23, kSetInteger = 24, kGetFixed = 25, kSetFixed = 26 };
enum : uint32_t {
	kIsBuiltIn = 0x4,
	kAmbientLight = 12, kAccelerometer = 13, kProximity = 14, kAtmosphericPressure = 31,
	kAccelX = 0xD0000, kAccelY = 0xD0001, kAccelZ = 0xD0002,
	kLevel = 0xC0000, kChannel0 = 0xC0001, kIlluminance = 0xC000B,
	kProxMask = 0xE0000, kProxLevel = 0xE0001, kProxNearMask = 0x42, /* LargeBodyContact (0x02) | Receiver (0x40) */
	kPressureLevel = 0x1F0000, kPressureSequence = 0x1F0001,
};

typedef void (*DispatchFn)(IOService *, OSObject *, IOOptionBits);

#if __has_feature(ptrauth_calls)
enum : uint16_t { kDivDispatch = 0x1134, kDivGetType = 0x8758, kDivSetType = 0x856b, kDivGetInteger = 0x02c5,
	              kDivSetInteger = 0x130e, kDivGetFixed = 0xf637, kDivSetFixed = 0x6e23, kVptrDiscriminator = 0xcda1 };
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent7setTypeEj") == kDivSetType, "setType's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent7getTypeEv") == kDivGetType, "getType's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent15getIntegerValueEjj") == kDivGetInteger, "getIntegerValue's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent15setIntegerValueEjij") == kDivSetInteger, "setIntegerValue's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent13getFixedValueEjj") == kDivGetFixed, "getFixedValue's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent13setFixedValueEjij") == kDivSetFixed, "setFixedValue's discriminator");
static DispatchFn originalAlsDispatch, originalProxDispatch, originalBaroDispatch;
static void **
vtableOf(void *object)
{
	return reinterpret_cast<void **>(ptrauth_auth_data(*reinterpret_cast<void **>(object), ptrauth_key_process_independent_data,
	    ptrauth_blend_discriminator(object, kVptrDiscriminator)));
}
template <typename R, typename... A>
static R
call(void *object, unsigned slot, uint16_t diversity, A... args)
{
	void **entry = vtableOf(object) + slot;
	void *function = ptrauth_auth_and_resign(*entry, ptrauth_key_function_pointer, ptrauth_blend_discriminator(entry, diversity),
	    ptrauth_key_function_pointer, 0);
	return reinterpret_cast<R (*)(void *, A...)>(function)(object, args...);
}
#else
enum : uint16_t { kDivDispatch = 0, kDivGetType = 0, kDivSetType = 0, kDivGetInteger = 0, kDivSetInteger = 0, kDivGetFixed = 0, kDivSetFixed = 0 };
static uintptr_t originalAlsDispatch, originalProxDispatch, originalBaroDispatch;
template <typename R, typename... A>
static R
call(void *object, unsigned slot, uint16_t, A... args)
{
	return reinterpret_cast<R (*)(void *, A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object, args...);
}
#endif

// A field of the accelerometer event, as the device's whole number (unit exponent 0: the IOFixed is value << 16).
static uint32_t
whole(void *event, uint32_t field)
{
	int32_t fixed = call<int32_t, uint32_t, IOOptionBits>(event, kGetFixed, kDivGetFixed, field, 0);
	return fixed <= 0 ? 0 : (uint32_t)((fixed + 0x8000) >> 16);
}

static void
dispatchAls(IOService *self, OSObject *event, IOOptionBits options)
{
	if (event && call<uint32_t>(event, kGetType, kDivGetType) == kAccelerometer) {
		// The accelerometer event has no children (handleAccelReport makes it alone), so setType loses none.
		const uint32_t lux = oneios_als_spu_lux(whole(event, kAccelX), whole(event, kAccelY));
		const uint32_t rest = whole(event, kAccelZ);
		call<void, uint32_t>(event, kSetType, kDivSetType, kAmbientLight);
		call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, kIsBuiltIn, 1, 0);
		call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, kLevel, (int32_t)lux, 0);
		call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, kChannel0, (int32_t)lux, 0);
		call<void, uint32_t, int32_t, IOOptionBits>(event, kSetFixed, kDivSetFixed, kIlluminance,
		    oneios_als_spu_illuminance_fixed16(lux, rest), 0);
		oneios_als_spu_last_lux = lux;
		oneios_als_spu_events[0] = oneios_als_spu_events[0] + 1;
	} else {
		oneios_als_spu_events[1] = oneios_als_spu_events[1] + 1;
	}
#if __has_feature(ptrauth_calls)
	originalAlsDispatch(self, event, options);
#else
	reinterpret_cast<DispatchFn>(originalAlsDispatch)(self, event, options);
#endif
}

static void
dispatchProx(IOService *self, OSObject *event, IOOptionBits options)
{
	if (event && call<uint32_t>(event, kGetType, kDivGetType) == kProximity) {
		const int32_t level = call<int32_t, uint32_t, IOOptionBits>(event, kGetInteger, kDivGetInteger, kProxLevel, 0);
		call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, kIsBuiltIn, 1, 0);
		call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, kProxMask,
		    level != 0 ? (int32_t)kProxNearMask : 0, 0);
		oneios_prox_spu_last_near = level != 0 ? 1u : 0u;
		oneios_prox_spu_events[0] = oneios_prox_spu_events[0] + 1;
	} else {
		oneios_prox_spu_events[1] = oneios_prox_spu_events[1] + 1;
	}
#if __has_feature(ptrauth_calls)
	originalProxDispatch(self, event, options);
#else
	reinterpret_cast<DispatchFn>(originalProxDispatch)(self, event, options);
#endif
}

static void
dispatchBaro(IOService *self, OSObject *event, IOOptionBits options)
{
	if (event && call<uint32_t>(event, kGetType, kDivGetType) == kAccelerometer) {
		const uint32_t pa = oneios_baro_spu_pascals(whole(event, kAccelX), whole(event, kAccelY));
		const uint32_t seq = whole(event, kAccelZ);
		call<void, uint32_t>(event, kSetType, kDivSetType, kAtmosphericPressure);
		call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, kIsBuiltIn, 1, 0);
		call<void, uint32_t, int32_t, IOOptionBits>(event, kSetFixed, kDivSetFixed, kPressureLevel,
		    oneios_baro_kpa_fixed16(pa), 0);
		call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, kPressureSequence, (int32_t)seq, 0);
		oneios_baro_spu_last_pa = pa;
		oneios_baro_spu_events[0] = oneios_baro_spu_events[0] + 1;
	} else {
		oneios_baro_spu_events[1] = oneios_baro_spu_events[1] + 1;
	}
#if __has_feature(ptrauth_calls)
	originalBaroDispatch(self, event, options);
#else
	reinterpret_cast<DispatchFn>(originalBaroDispatch)(self, event, options);
#endif
}

static int
wrapDriver(IORegistryEntry *driver, DispatchFn hook,
#if __has_feature(ptrauth_calls)
    DispatchFn *originalOut,
#else
    uintptr_t *originalOut,
#endif
    volatile uint32_t install[3])
{
	if (!driver) {
		return 0;
	}
	const OSMetaClass *meta = driver->getMetaClass();
	const char *name = meta ? meta->getClassName() : nullptr;
	if (!name || strcmp(name, "IOHIDEventDriver")) {
		install[0] = 1;
		return 0;
	}
#if __has_feature(ptrauth_calls)
	unsigned count = 0;
	const uint16_t *diversity = oneios_hid_driver_slots ? oneios_hid_driver_slots(&count) : nullptr;
	if (!diversity || count <= kDispatch || diversity[kDispatch] != kDivDispatch) {
		install[0] = 4;
		return 0;
	}
	void **table = vtableOf(driver);
	void *wrapped = ptrauth_strip(reinterpret_cast<void *>(hook), ptrauth_key_function_pointer);
	if (ptrauth_strip(table[kDispatch], ptrauth_key_function_pointer) == wrapped) {
		return (int)count; // this driver's table is the copy already
	}
	void **copy = static_cast<void **>(IOMalloc(count * sizeof(void *)));
	if (!copy) {
		return 0;
	}
	void *original = nullptr;
	install[2] = count;
	for (unsigned i = 0; i < count; ++i) {
		void *entry = table[i];
		void *function = entry ? ptrauth_strip(entry, ptrauth_key_function_pointer) : nullptr;
		if (!entry || ptrauth_sign_unauthenticated(function, ptrauth_key_function_pointer,
		    ptrauth_blend_discriminator(&table[i], diversity[i])) != entry) {
			install[0] = 2;
			install[2] = i;
			IOFree(copy, count * sizeof(void *));
			return 0;
		}
		if (i == kDispatch) {
			original = function;
			function = wrapped;
		}
		copy[i] = ptrauth_sign_unauthenticated(function, ptrauth_key_function_pointer, ptrauth_blend_discriminator(&copy[i], diversity[i]));
	}
	*originalOut = reinterpret_cast<DispatchFn>(
		ptrauth_sign_unauthenticated(original, ptrauth_key_function_pointer, 0));
	__asm__ volatile ("dmb ish" ::: "memory");
	*reinterpret_cast<void **>(driver) = ptrauth_sign_unauthenticated(copy, ptrauth_key_process_independent_data,
	    ptrauth_blend_discriminator(driver, kVptrDiscriminator));
	install[0] = 3;
	install[1] = count;
	return (int)count;
#else
	enum { kSlots = 256 };
	uintptr_t *table = *reinterpret_cast<uintptr_t **>(driver);
	if (table[kDispatch] == (uintptr_t)hook) {
		return kSlots;
	}
	uintptr_t *copy = static_cast<uintptr_t *>(IOMalloc(kSlots * sizeof(uintptr_t)));
	if (!copy) {
		return 0;
	}
	memcpy(copy, table, kSlots * sizeof(uintptr_t));
	*originalOut = copy[kDispatch];
	copy[kDispatch] = (uintptr_t)hook;
	__asm__ volatile ("dmb ish" ::: "memory");
	*reinterpret_cast<uintptr_t **>(driver) = copy;
	install[0] = 3;
	install[1] = kSlots;
	return kSlots;
#endif
}
} // namespace

// The driver below each SPU sensor device gets a wrapped copy of its table. Returns the slots copied, or 0.
extern "C" int
oneios_als_spu_wrap(IORegistryEntry *driver)
{
	return wrapDriver(driver, &dispatchAls, &originalAlsDispatch, oneios_als_spu_install);
}

extern "C" int
oneios_prox_spu_wrap(IORegistryEntry *driver)
{
	return wrapDriver(driver, &dispatchProx, &originalProxDispatch, oneios_prox_spu_install);
}

extern "C" int
oneios_baro_spu_wrap(IORegistryEntry *driver)
{
	return wrapDriver(driver, &dispatchBaro, &originalBaroDispatch, oneios_baro_spu_install);
}
