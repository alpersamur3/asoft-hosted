// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel (visionOS head pose trial, 2026-12-21): a head pose event made in the kernel and sent through the touch
// screen's IOHIDEventDriver, to find out whether backboardd's RSVirtualHMDInput (VisionVirtualPlatform/routeHIDEvents on) takes it.
//
// Included by OneiOSHidInput.cpp (the tool compiles that one file) after eventDriver(); started by oneios_hid_thread with the
// touch screen's device. Nothing runs unless one of the boot arguments asoft-headpose-live=1 or asoft-headpose=<yaw degrees> is
// there; with both, live wins.
//
//   asoft-headpose-live=1        the phone's orientation, and its position when there is one, as xnuhost passes it on (OneiOSSideKeys.inc collects it): one event per
//                                new sample, from the latest, at most 120 a second; with no new sample one repeat a second;
//                                nothing before the first. The event's time is the sample's. Starts when the event driver is
//                                found. Every 600 events one line.
//
// The others are the trial's, a pose set by hand, sent 10 times a second from 30 s after the event driver is found:
//
//   asoft-headpose=<deg>        yaw of the pose (about the vertical axis), whole degrees, may be negative
//   asoft-headpose-pitch=<deg>  pitch (about the horizontal axis), default 0
//   asoft-headpose-sweep=1      every 10 s the yaw grows by 5 degrees and goes back to 0 at 60
//   asoft-headpose-order=0..3   which quaternion component goes to which of the four fields 0xa0008..0xa000b:
//                                 0 x y z w   1 w x y z (default: what RSVirtualHMDInput's reader and the head event's creator
//                                 imply: the creator stores (w, x, y, z), the reader gives (x, y, z, w) back as a simd quaternion)
//                                 2 z w x y   3 y z w x
//
// The event is what RCPHIDEventCreateHeadEvent makes: VendorDefined (page 0xff00, usage 0x72, version 0xd) with a Translation
// child (the position in metres, 0 in the trial) and an Orientation child of orientationType 3 (quaternion). The Translation's
// data block is 0x28 bytes, x y z as doubles at +0x10, +0x18, +0x20; setFixedValue divides by 65536 exactly and keeps them (seen
// on the S25, 1.0 = 3ff00000 00000000), so the position needs no write into the block; it is read back all the same. visionOS's HID.framework reads the orientation
// event's data block as 0x24 bytes: size, type (10), options, depth/reserved (+0x00..+0x0f), then w x y z as IOFixed at
// +0x10..+0x1c and the u32 orientationType at +0x20. In fields: orientationType is 0xa0003 (0xa0000 is the polar radius), and
// 0xa0008..0xa000b are w x y z. It is built with IOHIDEvent's virtual functions, which this
// kernel has no header for: each slot is reached as OneiOSALSEvents.cpp reaches IOHIDEvent's (the table's slot re-signed with
// its discriminator must be the very entry, and the object's vtable pointer must carry the family's discriminator), and
// is checked before the first call, without any authentication that could trap. A slot or an allocation that does not check
// out stops the trial with one log line; nothing panics. Fixed point only: no floating point in this file.
//
// Every line starts with "oneios-headpose:".
#include <kern/clock.h>
#include <kern/sched_prim.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

extern "C" {
// [0] stage: 1 waiting for the event driver, 2 waiting 30 s, 3 sending, 0x80|n stopped at step n; [1] events sent.
volatile uint32_t oneios_headpose_state[2];
// OneiOSSideKeys.inc (in the transport's object): the live samples.
extern volatile uint32_t oneios_headpose_seq;
bool oneios_headpose_read(uint32_t *seq, int32_t v[7], uint64_t *time);
}

// No overflow checks of the build's sanitizer here (its minimal runtime handlers are not necessarily in the kernel; this file
// computes with 64-bit products that cannot overflow and with sums of small numbers).
#pragma clang attribute push (__attribute__((no_sanitize("undefined"))), apply_to = function)
namespace headpose {
// IOHIDEvent's virtual slots, counted from IOHIDEvent.h (pin IOHIDFamily-2238.120.5) after OSObject's 15 [U: only the last six
// are proven by NativeHidInput/OneiOSALSEvents.cpp; appendChild and setTimeStamp are counted from the header and checked below].
enum { kAppendChild = 15, kSetTimeStamp = 17, kGetType = 18, kSetType = 19, kGetInteger = 23, kSetInteger = 24, kGetFixed = 25,
       kSetFixed = 26, kDispatch = 198 };
enum : uint32_t {
	kTypeVendorDefined = 1, kTypeTranslation = 4, kTypeOrientation = 10,
	kVendorPage = 0x10000, kVendorUsage = 0x10001, kVendorVersion = 0x10002,
	kTransX = 0x40000, kTransY = 0x40001, kTransZ = 0x40002,
	kOrientType = 0xa0003, kQuat0 = 0xa0008,
};

#if __has_feature(ptrauth_calls)
enum : uint16_t { kDivDispatch = 0x1134, kDivGetType = 0x8758, kDivSetType = 0x856b, kDivGetInteger = 0x02c5,
	              kDivSetInteger = 0x130e, kDivGetFixed = 0xf637, kDivSetFixed = 0x6e23, kVptrDiscriminator = 0xcda1 };
enum : uint16_t {
	kDivAppendChild = __builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent11appendChildEPS_"),
	kDivSetTimeStamp = __builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent12setTimeStampEy"),
};
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent7setTypeEj") == kDivSetType, "setType's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent7getTypeEv") == kDivGetType, "getType's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent15getIntegerValueEjj") == kDivGetInteger, "getIntegerValue's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent15setIntegerValueEjij") == kDivSetInteger, "setIntegerValue's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent13getFixedValueEjj") == kDivGetFixed, "getFixedValue's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN10IOHIDEvent13setFixedValueEjij") == kDivSetFixed, "setFixedValue's discriminator");
static_assert(__builtin_ptrauth_string_discriminator("_ZN17IOHIDEventService13dispatchEventEP10IOHIDEventj") == kDivDispatch, "dispatchEvent's discriminator");

// The table of an object whose vtable pointer carries the family's discriminator, or null. No authentication: a pointer that does
// not check out is reported, never trapped on.
static void **
tableOf(void *object)
{
	void *raw = *reinterpret_cast<void **>(object);
	void *plain = ptrauth_strip(raw, ptrauth_key_process_independent_data);
	if (!plain || ptrauth_sign_unauthenticated(plain, ptrauth_key_process_independent_data,
	    ptrauth_blend_discriminator(object, kVptrDiscriminator)) != raw) {
		return nullptr;
	}
	return reinterpret_cast<void **>(plain);
}

static bool
slotOk(void *object, unsigned slot, uint16_t diversity)
{
	void **table = tableOf(object);
	if (!table) {
		return false;
	}
	void *entry = table[slot];
	void *function = entry ? ptrauth_strip(entry, ptrauth_key_function_pointer) : nullptr;
	return function && ptrauth_sign_unauthenticated(function, ptrauth_key_function_pointer,
	    ptrauth_blend_discriminator(&table[slot], diversity)) == entry;
}

// Only after slotOk said yes.
template <typename R, typename... A>
static R
call(void *object, unsigned slot, uint16_t diversity, A... args)
{
	void **entry = tableOf(object) + slot;
	void *function = ptrauth_auth_and_resign(*entry, ptrauth_key_function_pointer, ptrauth_blend_discriminator(entry, diversity),
	    ptrauth_key_function_pointer, 0);
	return reinterpret_cast<R (*)(void *, A...)>(function)(object, args...);
}
#else
enum : uint16_t { kDivDispatch = 0, kDivGetType = 0, kDivSetType = 0, kDivGetInteger = 0, kDivSetInteger = 0, kDivGetFixed = 0,
	              kDivSetFixed = 0, kDivAppendChild = 0, kDivSetTimeStamp = 0 };
static bool
slotOk(void *object, unsigned slot, uint16_t)
{
	return object && (*reinterpret_cast<uintptr_t **>(object))[slot];
}
template <typename R, typename... A>
static R
call(void *object, unsigned slot, uint16_t, A... args)
{
	return reinterpret_cast<R (*)(void *, A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object, args...);
}
#endif

// sin of a whole degree, IOFixed (16.16).
static const int32_t kSin[92] = {
	0, 1144, 2287, 3430, 4572, 5712, 6850, 7987, 9121, 10252, 11380, 12505, 13626, 14742, 15855, 16962, 18064, 19161, 20252, 21336,
	22415, 23486, 24550, 25607, 26656, 27697, 28729, 29753, 30767, 31772, 32768, 33754, 34729, 35693, 36647, 37590, 38521, 39441,
	40348, 41243, 42126, 42995, 43852, 44695, 45525, 46341, 47143, 47930, 48703, 49461, 50203, 50931, 51643, 52339, 53020, 53684,
	54332, 54963, 55578, 56175, 56756, 57319, 57865, 58393, 58903, 59396, 59870, 60326, 60764, 61183, 61584, 61966, 62328, 62672,
	62997, 63303, 63589, 63856, 64104, 64332, 64540, 64729, 64898, 65048, 65177, 65287, 65376, 65446, 65496, 65526, 65536, 65526};

// sin of an angle in degrees (16.16), result 16.16, by the table with linear steps (error below 1e-4).
static int32_t
sinDeg(int64_t degrees)
{
	int64_t d = degrees % (360LL << 16);
	if (d < 0) {
		d += 360LL << 16;
	}
	int sign = 1;
	if (d >= (180LL << 16)) {
		d -= 180LL << 16;
		sign = -1;
	}
	if (d > (90LL << 16)) {
		d = (180LL << 16) - d;
	}
	const unsigned i = (unsigned)(d >> 16);
	const int64_t frac = d & 0xffff;
	const int64_t value = kSin[i] + (((int64_t)(kSin[i + 1] - kSin[i]) * frac) >> 16);
	return (int32_t)(sign * value);
}

static inline int32_t mul(int32_t a, int32_t b) { return (int32_t)(((int64_t)a * b) >> 16); }

// The head's orientation for a yaw about the vertical axis and a pitch about the horizontal one (q = qyaw * qpitch), x y z w, 16.16.
static void
quaternion(int yawDegrees, int pitchDegrees, int32_t q[4])
{
	const int64_t hy = ((int64_t)yawDegrees << 16) / 2, hp = ((int64_t)pitchDegrees << 16) / 2;
	const int32_t sy = sinDeg(hy), cy = sinDeg(hy + (90LL << 16)), sp = sinDeg(hp), cp = sinDeg(hp + (90LL << 16));
	q[0] = mul(cy, sp);
	q[1] = mul(sy, cp);
	q[2] = -mul(sy, sp);
	q[3] = mul(cy, cp);
}

static bool
allSlots(OSObject *event, const char **missing)
{
	static const struct { unsigned slot; uint16_t div; const char *name; } slots[] = {
		{kAppendChild, kDivAppendChild, "appendChild"}, {kSetTimeStamp, kDivSetTimeStamp, "setTimeStamp"},
		{kGetType, kDivGetType, "getType"}, {kSetType, kDivSetType, "setType"}, {kGetInteger, kDivGetInteger, "getIntegerValue"},
		{kSetInteger, kDivSetInteger, "setIntegerValue"}, {kGetFixed, kDivGetFixed, "getFixedValue"},
		{kSetFixed, kDivSetFixed, "setFixedValue"}};
	for (const auto &s : slots) {
		if (!slotOk(event, s.slot, s.div)) {
			*missing = s.name;
			return false;
		}
	}
	return true;
}

static OSObject *
makeEvent(uint32_t type, uint64_t now)
{
	OSObject *event = OSMetaClass::allocClassWithName("IOHIDEvent");
	if (event) {
		call<void, uint32_t>(event, kSetType, kDivSetType, type);
		call<void, uint64_t>(event, kSetTimeStamp, kDivSetTimeStamp, now);
	}
	return event;
}

static void
setFixed(OSObject *event, uint32_t field, int32_t value)
{
	call<void, uint32_t, int32_t, IOOptionBits>(event, kSetFixed, kDivSetFixed, field, value, 0);
}

static int32_t
getFixed(OSObject *event, uint32_t field)
{
	return call<int32_t, uint32_t, IOOptionBits>(event, kGetFixed, kDivGetFixed, field, 0);
}

static void
setInteger(OSObject *event, uint32_t field, int32_t value)
{
	call<void, uint32_t, int32_t, IOOptionBits>(event, kSetInteger, kDivSetInteger, field, value, 0);
}

// Every read of memory that is not the event object itself goes through ml_nofault_copy (the kernel's own safe copy: it returns
// the bytes it could copy and never faults). k11u read past the end of an event (+0x50 of a 0x50-byte object at the end of a page).
extern "C" vm_size_t ml_nofault_copy(vm_offset_t virtsrc, vm_offset_t virtdst, vm_size_t size);

static bool
safeRead(uint64_t address, void *out, size_t size)
{
	return address >= 0x10000 && !(address & 3) && ml_nofault_copy((vm_offset_t)address, (vm_offset_t)out, size) == size;
}

// Where an IOHIDEvent keeps its data pointer (_data), read from the code of its getType (slot 18: "ldr x8, [x0, #off]; ldr w0, [x8, #4]")
// in the running kernel, so no offset is guessed. 0 when the code is not that.
static unsigned
dataOffset(OSObject *event)
{
#if __has_feature(ptrauth_calls)
	void **table = tableOf(event);
	if (!table || !table[kGetType]) {
		return 0;
	}
	uint32_t code[8];
	if (!safeRead((uint64_t)ptrauth_strip(table[kGetType], ptrauth_key_function_pointer), code, sizeof(code))) {
		return 0;
	}
	for (unsigned i = 0; i + 1 < 8; i++) {
		const uint32_t a = code[i], b = code[i + 1];
		if ((a & 0xffc00000) == 0xf9400000 && ((a >> 5) & 31) == 0 && (b & 0xffc00000) == 0xb9400000 &&
		    ((b >> 5) & 31) == (a & 31) && ((b >> 10) & 0xfff) == 1 && (b & 31) == 0) {
			return ((a >> 10) & 0xfff) * 8;
		}
	}
#else
	(void)event;
#endif
	return 0;
}

// What dataOf saw: the pointer at the offset, and the block's first two words.
struct BlockInfo { uint64_t pointer; uint32_t size, type; };

// An IOHIDEvent object is 0x50 bytes: its members are at +0x10..+0x48.
enum { kObjectEnd = 0x50 };

// The orientation event's data block: its size, where w x y z start and where the orientationType is.
enum { kOrientBlockSize = 0x24, kOrientQuatAt = 0x10, kOrientTypeAt = 0x20, kQuaternionType = 3 };

// The data block of an event (IOHIDEventData: size, type, options, depth = 0x10 bytes, then the type's own), or null when the offset is
// not a member of the object, the pointer cannot be read, or the block's type is not the one asked for.
static uint8_t *
dataOf(OSObject *event, unsigned offset, uint32_t type, BlockInfo *info)
{
	info->pointer = 0;
	info->size = info->type = 0;
	if (offset < 0x10 || offset + 8 > kObjectEnd || (offset & 7)) {
		return nullptr;
	}
	const uint64_t p = *reinterpret_cast<uint64_t *>(reinterpret_cast<uint8_t *>(event) + offset);
	info->pointer = p;
	uint32_t head[2];
	if (!safeRead(p, head, sizeof(head))) {
		return nullptr;
	}
	info->size = head[0];
	info->type = head[1];
	return (head[1] == type && head[0] >= 0x10 && head[0] <= 0x400) ? reinterpret_cast<uint8_t *>(p) : nullptr;
}

// The other way to find _data: the object's members (+0x10..+0x48) that point at readable memory starting with a size and the event's
// type. 0 when none does.
static unsigned
scanOffset(OSObject *event, uint32_t type, bool log)
{
	unsigned found = 0;
	for (unsigned off = 0x10; off + 8 <= kObjectEnd; off += 8) {
		const uint64_t p = *reinterpret_cast<uint64_t *>(reinterpret_cast<uint8_t *>(event) + off);
		uint32_t head[2];
		if (!safeRead(p, head, sizeof(head))) {
			continue;
		}
		if (log) {
			IOLog("oneios-headpose: scan +0x%x: pointer 0x%llx words %08x %08x\n", off, p, head[0], head[1]);
		}
		if (!found && head[1] == type && head[0] >= 0x10 && head[0] <= 0x400) {
			found = off;
		}
	}
	return found;
}

static void
words(const uint8_t *data, unsigned count, char *text, size_t size)
{
	uint32_t copy[16];
	text[0] = 0;
	if (count > 16 || !safeRead((uint64_t)data, copy, count * 4)) {
		strlcpy(text, "unreadable", size);
		return;
	}
	size_t used = 0;
	for (unsigned i = 0; i < count && used + 10 < size; i++) {
		used += snprintf(text + used, size - used, "%s%08x", i ? " " : "", copy[i]);
	}
}

// Which fields of an orientation event the setters keep, for each orientationType 0..4 (field 0xa0003): one line each (a bit per
// field 0xa0000 + n, n = 0..11 without 3). A fresh event for each type, so nothing left by the one before reads back as kept.
static void
scanFields(uint64_t now)
{
	for (int32_t kind = 0; kind <= 4; kind++) {
		OSObject *scratch = makeEvent(kTypeOrientation, now);
		if (!scratch) {
			IOLog("oneios-headpose: field scan: no scratch event\n");
			return;
		}
		setInteger(scratch, kOrientType, kind);
		const int32_t readKind = call<int32_t, uint32_t, IOOptionBits>(scratch, kGetInteger, kDivGetInteger, kOrientType, 0);
		uint32_t fixedKept = 0, integerKept = 0;
		for (unsigned n = 0; n <= 11; n++) {
			const uint32_t field = (kTypeOrientation << 16) + n;
			if (field == kOrientType) {
				continue;
			}
			const int32_t value = 0x1000 + (int32_t)n * 0x111;
			setFixed(scratch, field, value);
			if (getFixed(scratch, field) == value) {
				fixedKept |= 1u << n;
			}
			setInteger(scratch, field, 0x21 + (int32_t)n);
			if (call<int32_t, uint32_t, IOOptionBits>(scratch, kGetInteger, kDivGetInteger, field, 0) == 0x21 + (int32_t)n) {
				integerKept |= 1u << n;
			}
		}
		IOLog("oneios-headpose: field scan, orientationType %d (read %d): setFixedValue keeps 0x%x, setIntegerValue keeps 0x%x "
		    "(bit n = field 0xa000n)\n", kind, readKind, fixedKept, integerKept);
		if (kind == kQuaternionType) {
			IOLog("oneios-headpose: field scan, orientationType 3: setFixedValue keeps a0008 %u a0009 %u a000a %u a000b %u\n",
			    (fixedKept >> 8) & 1, (fixedKept >> 9) & 1, (fixedKept >> 10) & 1, (fixedKept >> 11) & 1);
		}
		scratch->release();
	}
}

// Once, on the first event: why the block was or was not found.
static void
diagnose(OSObject *event, unsigned parsed)
{
#if __has_feature(ptrauth_calls)
	void **table = tableOf(event);
	const uint64_t where = table && table[kGetType] ? (uint64_t)ptrauth_strip(table[kGetType], ptrauth_key_function_pointer) : 0;
	uint32_t code[8];
	if (safeRead(where, code, sizeof(code))) {
		IOLog("oneios-headpose: getType code at 0x%llx: %08x %08x %08x %08x %08x %08x %08x %08x\n", where, code[0], code[1],
		    code[2], code[3], code[4], code[5], code[6], code[7]);
		IOLog("oneios-headpose: expected: ldr x8,[x0,#off] = f94000xx (xx from the offset) then ldr w0,[x8,#4] = b9400500 | x8<<5\n");
	}
#endif
	const uint64_t *object = reinterpret_cast<const uint64_t *>(event);
	IOLog("oneios-headpose: object words +0..+0x28: %016llx %016llx %016llx %016llx %016llx %016llx\n", object[0], object[1],
	    object[2], object[3], object[4], object[5]);
	BlockInfo info;
	dataOf(event, parsed, kTypeOrientation, &info);
	IOLog("oneios-headpose: block at +0x%x (from getType): pointer 0x%llx size %u type %u (wanted type %u)\n", parsed, info.pointer,
	    info.size, info.type, (unsigned)kTypeOrientation);
	const unsigned scanned = scanOffset(event, kTypeOrientation, true);
	IOLog("oneios-headpose: scan found the block at +0x%x\n", scanned);
}

static bool
liveAsked()
{
	int32_t on = 0;
	return PE_parse_boot_argn("asoft-headpose-live", &on, sizeof(on)) && on == 1;
}

static void
stop(unsigned step, const char *why)
{
	oneios_headpose_state[0] = 0x80 | step;
	IOLog("oneios-headpose: stopped: %s\n", why);
}

// Positions that did not read back from the event as they were set (never seen).
static uint32_t positionsWrong;

// One head event of the orientation fields a0008..a000b and the position (16.16 metres), stamped `time`, built, dispatched through the event driver and released
// (dispatchEvent keeps no reference: the clients' queues take a copy of the bytes; the two children are held by the head's array
// after appendChild, so the three releases free all of it). `sent`: the events before this one; the first three are logged.
// False: an event could not be made (logged, the state says stopped).
static bool
sendEvent(IORegistryEntry *driver, const OSMetaClass *meta, uint64_t time, const int32_t field[4], const int32_t position[3],
    uint32_t sent)
{
	OSObject *head = makeEvent(kTypeVendorDefined, time);
	OSObject *translation = head ? makeEvent(kTypeTranslation, time) : nullptr;
	OSObject *orientation = translation ? makeEvent(kTypeOrientation, time) : nullptr;
	if (!orientation) {
		IOLog("oneios-headpose: alloc of the three events: %s\n", head ? (translation ? "orientation failed" : "translation failed") : "head failed");
		if (translation) {
			translation->release();
		}
		if (head) {
			head->release();
		}
		stop(4, "an event could not be made");
		return false;
	}
	setInteger(head, kVendorPage, 0xff00);
	setInteger(head, kVendorUsage, 0x72);
	setInteger(head, kVendorVersion, 0xd);
	if (sent == 0) {
		scanFields(time);
		diagnose(orientation, dataOffset(orientation));
		setFixed(translation, kTransX, 0x10000);
		const int32_t back = getFixed(translation, kTransX);
		BlockInfo tinfo;
		uint8_t *tblock = dataOf(translation, dataOffset(translation), kTypeTranslation, &tinfo);
		char w[128];
		if (tblock) {
			words(tblock, 10, w, sizeof(w));
		} else {
			snprintf(w, sizeof(w), "none (pointer 0x%llx size %u type %u)", tinfo.pointer, tinfo.size, tinfo.type);
		}
		IOLog("oneios-headpose: translation probe: setFixedValue(x, 1.0) read back %d (%s)\n", back,
		    back == 0x10000 ? "kept" : "NOT kept");
		IOLog("oneios-headpose: translation block words: %s\n", w);
	}
	static_assert(kTransY == kTransX + 1 && kTransZ == kTransX + 2, "x y z");
	bool placed = true;
	for (unsigned i = 0; i < 3; i++) {
		setFixed(translation, kTransX + i, position[i]);
		placed = placed && getFixed(translation, kTransX + i) == position[i];
	}
	if (!placed && ++positionsWrong <= 3) {
		IOLog("oneios-headpose: event %u: the position %d %d %d reads back %d %d %d\n", sent + 1, position[0], position[1], position[2],
		    getFixed(translation, kTransX), getFixed(translation, kTransY), getFixed(translation, kTransZ));
	}
	setInteger(orientation, kOrientType, kQuaternionType);
	for (unsigned i = 0; i < 4; i++) {
		setFixed(orientation, kQuat0 + i, field[i]);
	}
	int32_t stored[4];
	for (unsigned i = 0; i < 4; i++) {
		stored[i] = getFixed(orientation, kQuat0 + i);
	}
	// What the data block has to hold at +0x10..+0x23: the four fields' values and the orientationType. Where the block is: the
	// offset getType's code loads, or else the scan. Only a block of 36 bytes and type 10 is read further or written into.
	const int32_t want[5] = {field[0], field[1], field[2], field[3], kQuaternionType};
	int32_t five[5] = {0, 0, 0, 0, 0};
	const char *how = "setters";
	bool layoutOk = false;
	BlockInfo info;
	unsigned offset = dataOffset(orientation);
	uint8_t *block = dataOf(orientation, offset, kTypeOrientation, &info);
	if (!block) {
		offset = scanOffset(orientation, kTypeOrientation, false);
		block = dataOf(orientation, offset, kTypeOrientation, &info);
	}
	char before[128] = "", after[128] = "";
	if (!block) {
		how = "no block";
	} else {
		if (sent == 0) {
			words(block, 9, before, sizeof(before));
		}
		alignas(4) uint8_t raw[kOrientBlockSize] = {0};
		if (info.size != kOrientBlockSize || info.type != kTypeOrientation || !safeRead((uint64_t)block, raw, sizeof(raw))) {
			how = "block is not 36 bytes of type 10: not written";
		} else {
			static_assert(kOrientTypeAt == kOrientQuatAt + 16 && kOrientTypeAt + 4 == kOrientBlockSize, "five words end the block");
			const int32_t *have = reinterpret_cast<const int32_t *>(raw + kOrientQuatAt);
			bool same = true;
			for (unsigned i = 0; i < 5; i++) {
				same = same && have[i] == want[i];
			}
			if (!same) {
				for (unsigned i = 0; i < 5; i++) {
					*reinterpret_cast<int32_t *>(block + kOrientQuatAt + 4 * i) = want[i];
				}
				how = "written into the block at +0x10";
			}
			if (safeRead((uint64_t)block, raw, sizeof(raw))) {
				layoutOk = true;
				for (unsigned i = 0; i < 5; i++) {
					five[i] = have[i];
					layoutOk = layoutOk && have[i] == want[i];
				}
			}
		}
		if (sent < 3) {
			words(block, 9, after, sizeof(after));
		}
	}
	if (sent == 0) {
		IOLog("oneios-headpose: orientation block at +0x%x size %u: after the setters %s\n", offset, info.size, before);
	}
	if (sent < 3) {
		IOLog("oneios-headpose: event %u orientation block as sent: %s\n", sent + 1, after);
	}
	call<void, OSObject *>(head, kAppendChild, kDivAppendChild, translation);
	call<void, OSObject *>(head, kAppendChild, kDivAppendChild, orientation);
	if (sent < 3) {
		IOLog("oneios-headpose: event %u built: type %u usage page 0x%x usage 0x%x version 0x%x; orientation type %d\n", sent + 1,
		    (unsigned)call<uint32_t>(head, kGetType, kDivGetType),
		    (unsigned)call<int32_t, uint32_t, IOOptionBits>(head, kGetInteger, kDivGetInteger, kVendorPage, 0),
		    (unsigned)call<int32_t, uint32_t, IOOptionBits>(head, kGetInteger, kDivGetInteger, kVendorUsage, 0),
		    (unsigned)call<int32_t, uint32_t, IOOptionBits>(head, kGetInteger, kDivGetInteger, kVendorVersion, 0),
		    (int)call<int32_t, uint32_t, IOOptionBits>(orientation, kGetInteger, kDivGetInteger, kOrientType, 0));
		IOLog("oneios-headpose: event %u fields a0008..b set %d %d %d %d, getFixedValue gives %d %d %d %d\n", sent + 1, field[0],
		    field[1], field[2], field[3], stored[0], stored[1], stored[2], stored[3]);
		IOLog("oneios-headpose: event %u final block words +0x10..+0x20 (w x y z type) %d %d %d %d %d: %s [%s]\n", sent + 1,
		    five[0], five[1], five[2], five[3], five[4], layoutOk ? "layout ok" : "LAYOUT WRONG", how);
	}
	call<void, OSObject *, IOOptionBits>(driver, kDispatch, kDivDispatch, head, 0);
	orientation->release();
	translation->release();
	head->release();
	return true;
}

static int32_t millimetres(int32_t fixed) { return (int32_t)(((int64_t)fixed * 1000) / 65536); }

// The live mode's loop. It sleeps until the input worker publishes a sample (no polling), sends the latest one, and keeps
// 1/120 s between two events; with nothing new for a second the last one goes again.
static void
live(IORegistryEntry *driver, const OSMetaClass *meta)
{
	static int pace;                  // an event nobody signals: a wait on it ends at its deadline
	uint64_t interval = 0, second = 0, last = 0, time = 0, now = 0, ageMax = 0, ageSum = 0;
	nanoseconds_to_absolutetime(NSEC_PER_SEC / 120, &interval);
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
	uint32_t taken = 0, sent = 0, fresh = 0, ages = 0, walked = 0;
	int32_t v[7] = {0};             // w x y z, then the position
	const event_t published = (event_t)(uintptr_t)&oneios_headpose_seq;
	for (;;) {
		clock_get_uptime(&now);
		bool isNew = __atomic_load_n(&oneios_headpose_seq, __ATOMIC_ACQUIRE) != taken;
		if (!isNew && (!sent || now < last + second)) {
			assert_wait_deadline(published, THREAD_UNINT, sent ? last + second : now + second);
			// A sample published before the wait was set up: wake at once.
			if (__atomic_load_n(&oneios_headpose_seq, __ATOMIC_ACQUIRE) != taken) {
				thread_wakeup(published);
			}
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		if (sent && now < last + interval) {
			assert_wait_deadline((event_t)&pace, THREAD_UNINT, last + interval);
			thread_block(THREAD_CONTINUE_NULL);
			continue;                     // what is latest then
		}
		if (isNew) {
			uint32_t seq = 0;
			if (!oneios_headpose_read(&seq, v, &time)) {
				IOSleep(1);               // the writer was preempted in the middle
				continue;
			}
			taken = seq;
		}
		last = now;
		if (!sendEvent(driver, meta, time, v, v + 4, sent)) {
			return;
		}
		clock_get_uptime(&now);
		sent++;
		oneios_headpose_state[1] = sent;
		if (isNew) {
			fresh++;
			const uint64_t age = now > time ? now - time : 0;
			ageMax = age > ageMax ? age : ageMax;
			ageSum += age;
			ages++;
		}
		if (sent <= 3) {
			IOLog("oneios-headpose: event %u dispatched through %s (live, w x y z %d %d %d %d%s)\n", sent,
			    meta ? meta->getClassName() : "?", v[0], v[1], v[2], v[3], isNew ? "" : ", repeat");
		}
		if ((v[4] || v[5] || v[6]) && ++walked <= 3) {
			IOLog("oneios-headpose: event %u has a position (1/65536 m, x y z): %d %d %d\n", sent, v[4], v[5], v[6]);
		}
		if (sent % 600 == 0) {
			uint64_t maxNs = 0, meanNs = 0;
			absolutetime_to_nanoseconds(ageMax, &maxNs);
			absolutetime_to_nanoseconds(ages ? ageSum / ages : 0, &meanNs);
			// Sent, received and skipped since the start; the ages of this window's new samples, sample to dispatch's return.
			IOLog("oneios-headpose: live: %u events sent, %u samples received, %u skipped, age max %llu us mean %llu us\n", sent,
			    taken / 2, taken / 2 - fresh, maxNs / 1000, meanNs / 1000);
			// The walking mode's line: only once a position came. The last one, and how many did not read back.
			if (walked) {
				IOLog("oneios-headpose: live: %u events with a position, now %d %d %d mm, %u wrong\n", walked, millimetres(v[4]),
				    millimetres(v[5]), millimetres(v[6]), positionsWrong);
			}
			ageMax = ageSum = 0;
			ages = 0;
		}
	}
}

static void
sender(void *context, wait_result_t)
{
	IOService *touchDevice = static_cast<IOService *>(context);
	const bool isLive = liveAsked();
	int32_t yaw = 0, pitch = 0, sweep = 0;
	uint32_t order = 1;
	PE_parse_boot_argn("asoft-headpose", &yaw, sizeof(yaw));
	PE_parse_boot_argn("asoft-headpose-pitch", &pitch, sizeof(pitch));
	PE_parse_boot_argn("asoft-headpose-sweep", &sweep, sizeof(sweep));
	PE_parse_boot_argn("asoft-headpose-order", &order, sizeof(order));
	if (order > 3) {
		IOLog("oneios-headpose: asoft-headpose-order=%u is not 0..3: using 1\n", order);
		order = 1;
	}
	if (sweep && (yaw < 0 || yaw >= 60)) {
		yaw = 0;
	}
	if (isLive) {
		IOLog("oneios-headpose: armed: live (asoft-headpose-live=1); starts when the touch screen's event driver is found\n");
	} else {
		IOLog("oneios-headpose: armed: yaw %d pitch %d sweep %d order %u; starts 30 s after the touch screen's event driver is found\n",
		    yaw, pitch, sweep ? 1 : 0, order);
	}

	oneios_headpose_state[0] = 1;
	IORegistryEntry *driver = nullptr;
	for (unsigned waited = 0; !driver && waited < 1800; waited++) {
		driver = eventDriver(touchDevice, 4);
		if (!driver) {
			IOSleep(1000);
		}
	}
	if (!driver) {
		stop(1, "no event driver below the touch screen's device after 30 minutes");
		return;
	}
	driver->retain();
	const OSMetaClass *meta = driver->getMetaClass();
	IOLog("oneios-headpose: event driver %s found (registry id 0x%llx)\n", meta ? meta->getClassName() : "?",
	    driver->getRegistryEntryID());
	oneios_headpose_state[0] = 2;
	if (!isLive) {
		IOSleep(30 * 1000);
	}

	// Setup, step by step: each step one line.
	uint64_t now = 0;
	clock_get_uptime(&now);
	OSObject *root = OSMetaClass::allocClassWithName("IOHIDEvent");
	IOLog("oneios-headpose: alloc IOHIDEvent: %s\n", root ? "ok" : "failed");
	if (!root) {
		stop(2, "OSMetaClass::allocClassWithName(\"IOHIDEvent\") gave nothing");
		driver->release();
		return;
	}
	const char *missing = nullptr;
	const bool checked = allSlots(root, &missing) && slotOk(driver, kDispatch, kDivDispatch);
	if (!checked) {
		IOLog("oneios-headpose: slot check: %s did not check out (vtable pointer or slot of this kernel is not the one counted)\n",
		    missing ? missing : "the event driver's dispatchEvent (slot 198)");
		stop(3, "a virtual slot did not check out");
		root->release();
		driver->release();
		return;
	}
	IOLog("oneios-headpose: slot check: 8 IOHIDEvent slots and dispatchEvent check out\n");
	root->release();

	uint32_t sent = 0;
	oneios_headpose_state[0] = 3;
	if (isLive) {
		live(driver, meta);
		driver->release();
		return;
	}
	for (;;) {
		clock_get_uptime(&now);
		// 10 events a second: every 100 events are 10 s.
		if (sweep && sent && sent % 100 == 0) {
			yaw = yaw + 5 >= 60 ? 0 : yaw + 5;
			IOLog("oneios-headpose: sweep: yaw %d\n", yaw);
		}
		int32_t q[4];
		quaternion(yaw, pitch, q);
		// The four components in the order asked for: field i takes component (i - order) mod 4 of x y z w.
		int32_t field[4];
		for (unsigned i = 0; i < 4; i++) {
			field[i] = q[(i + 4 - order) % 4];
		}
		static const int32_t origin[3] = {0, 0, 0};
		if (!sendEvent(driver, meta, now, field, origin, sent)) {
			break;
		}
		if (sent < 3) {
			IOLog("oneios-headpose: event %u dispatched through %s (yaw %d pitch %d)\n", sent + 1, meta ? meta->getClassName() : "?", yaw, pitch);
		}
		sent++;
		oneios_headpose_state[1] = sent;
		if (sent % 600 == 0) {
			IOLog("oneios-headpose: %u events sent (yaw %d pitch %d order %u)\n", sent, yaw, pitch, order);
		}
		IOSleep(100);
	}
	driver->release();
}
} // namespace headpose
#pragma clang attribute pop

extern "C" void
oneios_headpose_start(IOService *touchDevice)
{
	int32_t yaw = 0;
	if (!touchDevice || (!headpose::liveAsked() && !PE_parse_boot_argn("asoft-headpose", &yaw, sizeof(yaw)))) {
		return;
	}
	thread_t thread;
	if (kernel_thread_start(headpose::sender, touchDevice, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		IOLog("oneios-headpose: the thread did not start\n");
	}
}
