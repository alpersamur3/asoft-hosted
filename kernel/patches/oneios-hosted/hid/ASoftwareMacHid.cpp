// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel: the macOS guest's keyboard and touch screen as HID devices.
// After macOS-DroidVM's overlay/kext/DroidVMInput (BSD-2-Clause-Patent): its report descriptors (QEMU's USB keyboard and tablet,
// Virtualization's USB touch screen), Apple's multitouch protocol for the digitizer (feature reports and path frames) and the
// touch screen Mac's properties. Here the devices are fed by the staged DroidVMVirtioInput.c from xnuhost's virtio-input
// device (/arm-io/input-N): its finger set (native_touch_*, 30480 x 20320 across and down the panel) and its keyboard reports.
//
// What is published, under the collection's IOHIDResource:
//   ASoftwareMacHidDevice "ASoftware Keyboard"      the boot keyboard (vendor 0x1af4, product 0x1052): a keyboard is attached, so
//                                                 the setup's Bluetooth keyboard search has nothing to look for
//   ASoftwareMacHidDevice "ASoftware Touch Screen"  asoft-mac-touch=2 (the default): Apple's multitouch protocol as Sidecar's
//                                                 digitizer: WindowServer makes it a Sidecar HID service on the main display at its
//                                                 first event, whose touches it delivers as direct touches; no display UUID needed
//                                                 asoft-mac-touch=1: the same as a built-in touch screen (Built-In, displayUUID
//                                                 from asoft-mac-display-uuid, the touch screen Mac's multitouch properties)
//   ASoftwareMacHidDevice "ASoftware Tablet"        asoft-mac-touch=0: an absolute pointer, the first finger the pointer and any
//                                                 finger down the left button
// The keyboard and the tablet get IOHIDEventDriver (a personality added here, as DroidVM's DroidVMHIDEventDriver); the digitizer
// is AppleMultitouchDriver's (its "AppleMultitouchHIDService (0x0D,0x04)" personality: usage 13/4, manufacturer Apple).
//
// The class subclasses the original IOHIDDevice (OriginalHidDeviceABI.h, macOS layout: OriginalHidDeviceABI-macos.h); as
// OneiOSHidInput.cpp does, its static initializer runs late, inside a module load, with the live IOHIDDevice as its superclass.
// Boot arguments: oneios-hid=0 starts nothing; asoft-mac-touch=0|1|2; asoft-mac-display-uuid=UUID (mode 1).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include "OriginalHidDeviceABI.h"

extern kmod_info_t g_kernel_kmod_info;
extern vm_offset_t vm_kernel_slide;
extern "C" {
// This file's late static initializer (its object has no __mod_init_func) and its class's metaclass.
void asoft_mac_hid_static_init(void) __asm__("__GLOBAL__sub_I_ASoftwareMacHid.cpp");
extern char asoft_mac_hid_meta[] __asm__("__ZN21ASoftwareMacHidDevice10gMetaClassE");
// The generated bindings: the parent metaclass's link address and instance size as plain numbers (no fixup).
extern const uint64_t oneios_hid_parent_meta_link;
extern const uint32_t oneios_hid_parent_size;

// The staged DroidVMVirtioInput.c: its start, its sinks, its counters.
void droidvm_input_start(void);
void native_touch_set_sink(void (*sink)(void *), void *context);
void native_keyboard_set_sink(void (*sink)(void *, const uint8_t *), void *context);
// The transport's pointer (ASoftwarePointer.inc, xnuhost's mouse=1): absolute x and y 0..32767, HID buttons, wheel steps.
void native_pointer_set_sink(void (*sink)(void *, int32_t, int32_t, uint8_t, int8_t), void *context);
// With a second display the pointer says relative motion too (xnuhost): then dx and dy since the last frame, for a relative mouse.
int native_pointer_relative(void);
void native_pointer_set_relative_sink(void (*sink)(void *, int32_t, int32_t, uint8_t, int8_t), void *context);
extern volatile uint64_t asoft_pointer_reports;
// The display driver's count of monitors published (OneiOSDisplay.cpp, a kernel with the display archive): the touch homing starts
// with the first one. Weak: a kernel without it never homes.
extern volatile uint32_t asoft_monitor_publishes __attribute__((weak));
// Whether a monitor is plugged into the second display now (xnuhost's display event sets it, DroidVMVirtioGpuDisplay.cpp). The monitor's
// framebuffer is published at boot with or without one, so the count above only says the kernel can have one.
extern "C" bool droidvm_virtio_display_external_connected(void) __attribute__((weak));
vm_size_t ml_nofault_copy(vm_offset_t virtsrc, vm_offset_t virtdst, vm_size_t size);
extern volatile uint32_t droidvm_input_found, droidvm_input_started;
extern volatile uint64_t droidvm_input_events, droidvm_input_frames, droidvm_input_published, droidvm_input_key_reports;

// What the transport publishes and the digitizer reads: the finger set, a seqlock (odd while written); the transport waits for
// native_touch_hid_reports to move after each publication.
volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
// The transport's motion sensors: xnuhost has none.
void droidvm_motion_register(void) {}

void oneios_hid_input_start(void);
// 1 the family loaded, 2 the parent checked, 3 the class registered, 4 IOHIDResource found, 5 devices published;
// 0x80 | n refused at step n; 0x40 no IOHIDFamily.
volatile uint32_t oneios_hid_stage;
// [0] keyboard reports, [1] touch reports (path frames or tablet reports), [2] finger sets read, [3] contacts begun.
volatile uint64_t asoft_mac_hid_counts[4];
}

namespace {

// kindPointer: a mouse or trackpad the host keeps the cursor of (the tablet's descriptor), in every touch mode.
// kindRelative: a plain mouse beside it when the pointer says relative motion (a second display: the cursor is macOS's, across both).
enum Kind : uint32_t { kindKeyboard = 1, kindTouch = 2, kindTablet = 3, kindPointer = 4, kindRelative = 5 };
// touchUsb: the built-in touch screen as Virtualization's own USB touch screen (VzCore::Hardware::UsbTouchScreen, 26B131's
// VirtualMachine service) behaves: the same 191-byte descriptor, no feature reports at all (its control handler compares no
// multitouch report ID) and plain digitizer reports in the descriptor's layout instead of path frames.
enum Touch : uint32_t { touchTablet = 0, touchBuiltIn = 1, touchSidecar = 2, touchUsb = 3 };
uint32_t gTouchMode = touchSidecar;
bool builtInTouch() { return gTouchMode == touchBuiltIn || gTouchMode == touchUsb; }
char gDisplayUUID[40];

constexpr uint32_t vendorId = 0x1af4, keyboardProduct = 0x1052, touchProduct = 0x1053;
constexpr int32_t axisX = 30480, axisY = 20320;   // the transport's finger axes
constexpr int32_t tabletRange = 0x8000;
constexpr unsigned maxPaths = 10;

// QEMU hw/input/hid.c / dev-hid.c report descriptors (DroidVMInput's).
const uint8_t keyboardDescriptor[] = {
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
	0x75, 0x01, 0x95, 0x08, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
	0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,
	0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
	0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x81, 0x00,
	0xc0,
};
const uint8_t tabletDescriptor[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x35, 0x00, 0x46, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02,
	0x81, 0x02,
	0x05, 0x01, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x35, 0x00, 0x45, 0x00, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0xc0, 0xc0,
};
// A mouse: three buttons, relative X and Y (16 bits) and the wheel, in the tablet report's layout.
const uint8_t relativeDescriptor[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
	0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0xc0, 0xc0,
};
// Virtualization's USB touch screen: four Finger collections of contact identifier (6 bits), in range, tip switch and X/Y
// 0..32767; five bytes a finger, no report ID. AppleMultitouchDriver takes it by usage and manufacturer, then speaks Apple's
// multitouch protocol to it (below).
#define FINGER \
	0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02, 0x09, 0x38, 0x75, 0x06, 0x95, 0x01, 0x81, 0x02, \
	0x09, 0x32, 0x09, 0x33, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02, \
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xc0,
const uint8_t touchDescriptor[] = {0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, FINGER FINGER FINGER FINGER 0xc0};
#undef FINGER
static_assert(sizeof(touchDescriptor) == 191, "Virtualization's descriptor");

// Apple's multitouch protocol (DroidVMInput's notes): feature reports by ID, the ID echoed in front -- 0xDB all at once, 0xD1
// family, 0xD3 basic info (little endian, rows, columns, bcdVersion, max packet size), 0xD9 the surface in hundredths of a mm
// and the bounds contacts are normalized against, 0x7F status -- and input report 0x44, a path frame: a 25-byte header and a
// 30-byte path each (path ID, stage, finger, hand, X/Y in hundredths of a mm with Y up, velocities in eighths of a mm/s, radii,
// orientation, Q8 size and density).
namespace mt {
enum : uint8_t { status = 0x7f, family = 0xd1, basicInfo = 0xd3, surface = 0xd9, all = 0xdb, pathFrame = 0x44 };
enum : uint8_t { startInRange = 1, makeTouch = 3, touching = 4, breakTouch = 5, outOfRange = 7 };
constexpr uint8_t familyId = 0x30, rows = 20, columns = 32;
constexpr unsigned headerSize = 25, pathSize = 30;
// The S25 Ultra's panel: 6.9 inches across 1440 x 3120 pixels, 73.4 x 159.1 mm, in hundredths of a mm.
constexpr uint32_t width = 7340, height = 15910;

void put16(uint8_t *p, uint32_t value) { p[0] = static_cast<uint8_t>(value); p[1] = static_cast<uint8_t>(value >> 8); }
void put32(uint8_t *p, uint32_t value) { put16(p, value); put16(p + 2, value >> 16); }

unsigned property(uint8_t id, uint8_t *p)
{
	switch (id) {
	case status:
		memset(p, 0, 4);
		return 4;
	case family:
		p[0] = familyId;
		return 1;
	case basicInfo:
		memset(p, 0, 14);
		p[0] = 1;
		p[1] = rows;
		p[2] = columns;
		p[3] = 0x01;
		put32(p + 8, 1024);
		return 14;
	case surface:
		put32(p, width);
		put32(p + 4, height);
		put16(p + 8, 0);
		put16(p + 10, 0);
		put16(p + 12, width);
		put16(p + 14, height);
		return 16;
	case all: {
		unsigned n = 1;
		p[0] = 1;
		static const uint8_t ids[] = {family, basicInfo, surface, status};
		for (uint8_t each : ids) {
			unsigned length = property(each, p + n + 3);
			put16(p + n, length + 1);
			p[n + 2] = each;
			n += 3 + length;
		}
		return n;
	}
	}
	return 0;
}
}  // namespace mt

int32_t clampRange(int64_t v) { return v < 0 ? 0 : v >= tabletRange ? tabletRange - 1 : static_cast<int32_t>(v); }

}  // namespace

class ASoftwareMacHidDevice;

// ---- the touch screen follows the built-in display (boot argument asoft-touch-home=0 turns it off) ----
// macOS maps an absolute pointer's 0..1 position onto the display THE CURSOR IS ON: the HID translator makes a "device scaled" move
// (NXEventExt flags 6) and SkyLight's WSHIDUpdateCursorLocationToDeviceScaledPoint takes the bounds CursorTrackingInfo::
// getCursorDisplayBounds gives, the display that holds the cursor now; the device's displayUUID is not looked at for the cursor
// (26B131, read 2026-12-11, notes/MACOS-MONITOR-TOUCH.md). With a monitor beside the panel the cursor can sit on the monitor (a
// resolution change that leaves it there, a mirror attempt, a mouse) and every touch then lands on the monitor.
// WindowServer tells IOHIDSystem where the cursor is after each move (IOHIDSetFixedMouseLocationWithTimeStamp), so before a finger
// lands the touch screen sends the pointer there with the absolute mouse (no button), looks where the cursor went and, when that is
// not where a touch on the panel puts it, moves the cursor onto the panel with the relative mouse (the panel is the main display:
// its origin is 0,0) and sends the pointer again. The panel's size in points is learned from that second move.
namespace home {
// 26B131's IOHIDFamily (disassembled): IOHIDSystem is 0x1b0 bytes; +0x108 holds the private data whose first member, the cursor
// helper, starts with the desktop location (two IOFixed64, 48.16: IOHIDSystem::extSetMouseLocationGated); +0x121 bit 0 is "events
// open"; +0x130 the time (mach_absolute_time) of the last extSetMouseLocation, the report of WindowServer's cursor.
constexpr uint32_t systemSize = 0x1b0;
constexpr unsigned offData = 0x108, offOpen = 0x121, offStamp = 0x130;
constexpr int64_t one = 65536;                                                   // a point in a 48.16 location
constexpr int64_t safeMin = 8 * one, safeMax = 712 * one, target = 360 * one;   // inside the panel at every size macOS offers it
constexpr int64_t slack = 3 * one;                                              // how far a touch's place may be off the expected one
struct Sample { int64_t x, y; uint64_t stamp; };
uint32_t gEnabled = 1;       // asoft-touch-home
uint32_t gAlways;            // asoft-touch-home-always=1: also before any monitor was seen
bool gDead;                  // given up: no cursor reports from WindowServer, or another IOHIDFamily
unsigned gSilent;            // probes in a row WindowServer did not answer
unsigned gLogs;
unsigned gWhyLogs, gWhyLast;   // why the cursor could not be read: logged when the reason changes, 12 lines at most
bool gArmedLogged, gMonitorLogged;
uint32_t gTouchLogs;         // lines about touches that needed no homing or only a probe: 40 at most
uint32_t gBlindMode = 2;     // asoft-touch-home-blind: 0 only the cursor reports of WindowServer, 1 never them, 2 them first and the blind way once they stay silent
bool gBlindOn;               // the blind way is in use
uint64_t gBlindAt;           // when (ms) the last touch landed, for the blind way
IOService *gSystem;
ASoftwareMacHidDevice *gProbe, *gStep;   // the absolute mouse, the relative mouse
int64_t gPanelW, gPanelH;             // the panel in points (48.16) as learned; 0 not yet
uint32_t gHomed, gProbes, gWaitMs[2]; // counts: homings, probes, [0] sum of the waits, [1] the longest (ms)

// A monitor is plugged in now (cmb3, 2026-12-11: the count alone was 1 from boot, so the homing ran for the panel alone as well). Without
// the display's connected state the count of published monitors decides, as before.
bool monitorPlugged() { return &droidvm_virtio_display_external_connected && droidvm_virtio_display_external_connected(); }
bool monitorSeen()
{
	if (gAlways) {
		return true;
	}
	if (&droidvm_virtio_display_external_connected) {
		return droidvm_virtio_display_external_connected();
	}
	return &asoft_monitor_publishes && asoft_monitor_publishes;
}

bool findSystem()
{
	if (gSystem) {
		return true;
	}
	OSDictionary *match = IOService::serviceMatching("IOHIDSystem");
	IOService *found = match ? IOService::copyMatchingService(match) : nullptr;
	OSSafeReleaseNULL(match);
	if (!found) {
		return false;
	}
	if (found->getMetaClass()->getClassSize() != systemSize) {
		IOLog("asoft-touch-home: IOHIDSystem is %u bytes, not %u: another IOHIDFamily, no homing\n", found->getMetaClass()->getClassSize(), systemSize);
		found->release();
		gDead = true;
		return false;
	}
	gSystem = found;
	IOLog("asoft-touch-home: IOHIDSystem found (%u bytes)\n", systemSize);
	return true;
}

// Where WindowServer last said the cursor is (desktop points, 48.16) and when.
bool unread(unsigned why, uint64_t a, uint64_t b)
{
	if (why != gWhyLast && gWhyLogs < 12) {
		++gWhyLogs;
		IOLog("asoft-touch-home: no cursor to read (%u): %s %llx, %llx\n", why,
		    why == 1 ? "events open byte, data pointer" : why == 2 ? "data pointer, copied bytes" : "x, y", (unsigned long long)a, (unsigned long long)b);
	}
	gWhyLast = why;
	return false;
}

bool sample(Sample &s)
{
	if (!findSystem()) {
		return false;
	}
	const uint8_t *object = reinterpret_cast<const uint8_t *>(gSystem);
	uint64_t data, stamp;
	memcpy(&data, object + offData, sizeof(data));
	memcpy(&stamp, object + offStamp, sizeof(stamp));
	if (!(object[offOpen] & 1) || !data) {
		return unread(1, object[offOpen], data);   // WindowServer has not opened the events yet (no login window)
	}
	int64_t where[2];
	const vm_size_t copied = ml_nofault_copy(static_cast<vm_offset_t>(data), reinterpret_cast<vm_offset_t>(where), sizeof(where));
	if (copied != sizeof(where)) {
		return unread(2, data, copied);
	}
	constexpr int64_t limit = 1LL << 40;
	if (where[0] < -limit || where[0] > limit || where[1] < -limit || where[1] > limit) {
		return unread(3, (uint64_t)where[0], (uint64_t)where[1]);
	}
	s.x = where[0];
	s.y = where[1];
	s.stamp = stamp;
	gWhyLast = 0;
	return true;
}

// Waits (up to ms) for WindowServer to report a cursor move newer than the stamp; the sample is then the new one.
bool waitMove(Sample &s, unsigned ms)
{
	const uint64_t before = s.stamp;
	for (unsigned t = 0; t < ms; ++t) {
		IOSleep(1);
		Sample n;
		if (sample(n) && n.stamp != before) {
			s = n;
			if (t > gWaitMs[1]) {
				gWaitMs[1] = t;
			}
			gWaitMs[0] += t;
			return true;
		}
	}
	return false;
}

int64_t absval(int64_t v) { return v < 0 ? -v : v; }

// The place a touch at x, y (0..32767) puts the cursor on the panel, once its size is known.
bool panelKnown() { return gPanelW > 0 && gPanelH > 0; }
bool onPanel(const Sample &s, int32_t x, int32_t y)
{
	return panelKnown() && absval(s.x - gPanelW * x / (tabletRange - 1)) <= slack && absval(s.y - gPanelH * y / (tabletRange - 1)) <= slack;
}
bool inSafe(const Sample &s) { return s.x >= safeMin && s.x < safeMax && s.y >= safeMin && s.y < safeMax; }

// asoft-touch-home-trace=SECONDS: a line whenever IOHIDSystem's cursor record changes (4 times a second at most), with the raw words: shows
// what WindowServer reports and when, whatever moves the cursor (a mouse, a touch, the homing). Off by default.
uint32_t gTrace;
uint32_t gFling;             // asoft-touch-home-fling: see asoft_fling_thread
void
traceThread(void *, wait_result_t)
{
	uint64_t last[6] = {};
	unsigned lines = 0;
	for (unsigned tick = 0; tick < gTrace * 4 && lines < 600; ++tick) {
		IOSleep(250);
		if (!findSystem()) {
			continue;
		}
		const uint8_t *object = reinterpret_cast<const uint8_t *>(gSystem);
		uint64_t now[6] = {};
		uint64_t data;
		memcpy(&data, object + offData, sizeof(data));
		memcpy(&now[0], object + offStamp, sizeof(now[0]));
		now[1] = object[offOpen];
		if (data) {
			uint64_t words[4];
			if (ml_nofault_copy(static_cast<vm_offset_t>(data), reinterpret_cast<vm_offset_t>(words), sizeof(words)) == sizeof(words)) {
				memcpy(&now[2], words, sizeof(words));
			}
		}
		if (memcmp(now, last, sizeof(now)) != 0) {
			memcpy(last, now, sizeof(now));
			++lines;
			IOLog("asoft-touch-home: trace %us: stamp %llu open %llu loc %llx %llx (%lld,%lld pt) delta %llx %llx\n", tick / 4, (unsigned long long)now[0],
			    (unsigned long long)now[1], (unsigned long long)now[2], (unsigned long long)now[3], (long long)((int64_t)now[2] / one), (long long)((int64_t)now[3] / one),
			    (unsigned long long)now[4], (unsigned long long)now[5]);
		}
	}
	IOLog("asoft-touch-home: trace ended after %u lines\n", lines);
}
}  // namespace home

class ASoftwareMacHidDevice : public IOHIDDevice
{
	OSDeclareDefaultStructors(ASoftwareMacHidDevice)

public:
	uint32_t fKind;
	// The touch screen's paths as last sent (path i + 1): the finger's tracking id, where (tablet units, then hundredths of a
	// mm) and when.
	struct Path { int32_t id; bool down; int32_t x, y, mmX, mmY; uint32_t milliseconds; } fPaths[maxPaths];
	uint8_t fFrame;
	uint32_t fMilliseconds;
	uint8_t fLast[8];
	uint64_t fUserActiveAt;
	// The tablet's gestures (tabletTouched): one finger (its landing time and place, whether the button went down yet), two
	// or more (since when, how far they moved, the mean height last seen and the wheel's remainder, how many fingers).
	bool fOneActive, fOnePressed, fTwo;
	uint64_t fOneAt, fTwoAt;
	int32_t fOneX, fOneY, fTwoMoved, fScrollY, fScrollRest;
	unsigned fTwoCount;

	bool digitizer() const { return fKind == kindTouch; }
	const char *name() const
	{
		return fKind == kindKeyboard ? "keyboard" : digitizer() ? "touch screen" : fKind == kindPointer ? "mouse" :
		    fKind == kindRelative ? "relative mouse" : "tablet";
	}
	IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
	OSString *newTransportString() const override { return OSString::withCString("Virtual"); }
	OSString *newManufacturerString() const override { return OSString::withCString(digitizer() ? "Apple" : "ASoftware"); }
	OSString *newProductString() const override;
	OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(vendorId, 32); }
	OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(digitizer() ? touchProduct : keyboardProduct, 32); }
	OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x4f4e0000 | fKind, 32); }
	OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(digitizer() ? 0x0d : 0x01, 32); }
	OSNumber *newPrimaryUsageNumber() const override
	{
		return OSNumber::withNumber(fKind == kindKeyboard ? 0x06 : digitizer() ? 0x04 : 0x02, 32);
	}
	IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
	IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;

	void send(const uint8_t *bytes, unsigned length);
	void touched(const int *ids, const int *xs, const int *ys, unsigned count);
	void tabletTouched(const int *xs, const int *ys, unsigned count);
	void tabletReport(int32_t x, int32_t y, uint8_t buttons, int8_t wheel);
	void relativeReport(int32_t dx, int32_t dy, uint8_t buttons, int8_t wheel);
	void absoluteMove(int32_t x, int32_t y);
	void homeBefore(int32_t x, int32_t y);
	bool homeProbe(home::Sample &s, int32_t x, int32_t y);
	bool homeStep(home::Sample &s);
	void homeBlind();
	void pathFrame(const uint8_t *stages);
	void userActive();
};

OSDefineMetaClassAndStructors(ASoftwareMacHidDevice, IOHIDDevice)

IOReturn
ASoftwareMacHidDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
	const uint8_t *bytes = fKind == kindKeyboard ? keyboardDescriptor : digitizer() ? touchDescriptor :
	    fKind == kindRelative ? relativeDescriptor : tabletDescriptor;
	size_t length = fKind == kindKeyboard ? sizeof(keyboardDescriptor) : digitizer() ? sizeof(touchDescriptor) :
	    fKind == kindRelative ? sizeof(relativeDescriptor) : sizeof(tabletDescriptor);
	*descriptor = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionNone);
	return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

OSString *
ASoftwareMacHidDevice::newProductString() const
{
	return OSString::withCString(fKind == kindKeyboard ? "ASoftware Keyboard" : digitizer() ? "ASoftware Touch Screen" :
	    fKind == kindPointer ? "ASoftware Mouse" : fKind == kindRelative ? "ASoftware Relative Mouse" : "ASoftware Tablet");
}

// AppleMultitouchHIDService's feature reports (the report ID in the options): the reply goes in front of the buffer it lends,
// whose length then says how much there is.
IOReturn
ASoftwareMacHidDevice::getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
	if (!digitizer() || !report) {
		return IOHIDDevice::getReport(report, reportType, options);
	}
	uint8_t bytes[128];
	const uint8_t id = static_cast<uint8_t>(options);
	unsigned length = gTouchMode == touchUsb ? 0 : mt::property(id, bytes + 1);
	// Bring-up: which feature reports the multitouch driver asks for, and what it gets (the first 32).
	static uint32_t asked;
	if (++asked <= 32) {
		IOLog("oneios-hid: touch screen: get report type %u id 0x%02x into %llu bytes: %u bytes\n", reportType, id,
		    static_cast<unsigned long long>(report->getLength()), length ? length + 1 : 0);
	}
	if (!length) {
		return kIOReturnUnsupported;
	}
	bytes[0] = id;
	++length;
	if (length > report->getLength()) {
		return kIOReturnNoSpace;
	}
	report->writeBytes(0, bytes, length);
	if (IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, report)) {
		buffer->setLength(length);
	}
	return kIOReturnSuccess;
}

IOReturn
ASoftwareMacHidDevice::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
	if (!digitizer() || !report) {
		return IOHIDDevice::setReport(report, reportType, options);
	}
	static uint32_t told;
	if (++told <= 16) {
		uint8_t bytes[8] = {};
		const IOByteCount n = report->getLength() < sizeof(bytes) ? report->getLength() : sizeof(bytes);
		report->readBytes(0, bytes, n);
		IOLog("oneios-hid: touch screen: set report type %u id 0x%02x, %llu bytes: %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    reportType, static_cast<uint8_t>(options), static_cast<unsigned long long>(report->getLength()), bytes[0], bytes[1],
		    bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7]);
	}
	return kIOReturnSuccess;   // nothing to set: the device has no modes
}

void
ASoftwareMacHidDevice::send(const uint8_t *bytes, unsigned length)
{
	IOBufferMemoryDescriptor *report = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionNone);
	if (report) {
		const IOReturn result = handleReport(report);
		report->release();
		const uint64_t n = ++asoft_mac_hid_counts[fKind == kindKeyboard ? 0 : 1];
		if (n <= 6 || n % 1000 == 0) {
			IOLog("oneios-hid: %s report %llu (%u bytes): 0x%x\n", name(), n, length, result);
		}
	}
}

// A finger landing is user activity, as a key or a click is: powerd turns the display on for requestUserActive; at most once a second.
void
ASoftwareMacHidDevice::userActive()
{
	const uint64_t now = mach_absolute_time();
	uint64_t since = 0;
	absolutetime_to_nanoseconds(now - fUserActiveAt, &since);
	if (fUserActiveAt && since < NSEC_PER_SEC) {
		return;
	}
	fUserActiveAt = now;
	if (IOPMrootDomain *root = getPMRootDomain()) {
		root->requestUserActive(this, "touch");
	}
}

void
ASoftwareMacHidDevice::touched(const int *ids, const int *xs, const int *ys, unsigned count)
{
	if (fKind == kindTablet) {
		tabletTouched(xs, ys, count);
		return;
	}
	// The touch screen: each finger keeps a path while it is down. A finger that lands starts in range and makes touch, one that
	// lifts breaks touch and goes out of range: two frames, a millisecond apart.
	uint8_t first[maxPaths] = {}, second[maxPaths] = {};
	bool changed = false, twice = false, landed = false, wasDown = false;
	bool seen[maxPaths] = {};
	for (unsigned i = 0; i < maxPaths; ++i) {
		wasDown |= fPaths[i].down;
	}
	for (unsigned f = 0; f < count && f < maxPaths; ++f) {
		const int32_t x = clampRange(static_cast<int64_t>(xs[f]) * tabletRange / axisX);
		const int32_t y = clampRange(static_cast<int64_t>(ys[f]) * tabletRange / axisY);
		unsigned i = 0;
		while (i < maxPaths && !(fPaths[i].down && fPaths[i].id == ids[f])) {
			++i;
		}
		if (i == maxPaths) {
			for (i = 0; i < maxPaths && (fPaths[i].down || seen[i]); ++i) {
			}
			if (i == maxPaths) {
				continue;   // an eleventh finger
			}
			fPaths[i].id = ids[f];
			first[i] = mt::startInRange;
			second[i] = mt::makeTouch;
			changed = twice = landed = true;
			asoft_mac_hid_counts[3]++;
		} else {
			first[i] = second[i] = mt::touching;
			changed |= x != fPaths[i].x || y != fPaths[i].y;
		}
		seen[i] = true;
		fPaths[i].x = x;
		fPaths[i].y = y;
	}
	for (unsigned i = 0; i < maxPaths; ++i) {
		if (fPaths[i].down && !seen[i]) {
			first[i] = mt::breakTouch;
			second[i] = mt::outOfRange;
			changed = twice = true;
		}
	}
	for (unsigned i = 0; i < maxPaths; ++i) {
		fPaths[i].down = seen[i];
	}
	if (!changed) {
		return;
	}
	if (gTouchMode == touchUsb) {
		// The descriptor's four Finger collections, no report ID: contact identifier (6 bits), in range, tip switch, then X and
		// Y (16 bits each, 0..0x7fff); fingers past the fourth are left out. A lifted finger goes out in two reports, as the path
		// frames' break touch then out of range: first still in range with the tip up, then out of range. IOHIDEventDriver
		// skips a transducer that leaves range in the same report as its tip, so a single report left the press held (the
		// user saw the dialog follow every later touch).
		uint8_t report[4 * 5] = {};
		if (landed && !wasDown) {
			// The first finger of a touch: the cursor goes to this place of the panel first (asoft-touch-home).
			for (unsigned i = 0; i < maxPaths; ++i) {
				if (first[i] == mt::startInRange) {
					userActive();
					homeBefore(fPaths[i].x, fPaths[i].y);
					break;
				}
			}
		}
		for (unsigned pass = 0; pass < (twice ? 2u : 1u); ++pass) {
			for (unsigned i = 0; i < 4; ++i) {
				uint8_t *p = report + i * 5;
				const bool lifting = first[i] == mt::breakTouch;
				p[0] = static_cast<uint8_t>(i & 0x3f) | (seen[i] ? 0xc0 : lifting && pass == 0 ? 0x40 : 0);
				mt::put16(p + 1, static_cast<uint32_t>(fPaths[i].x));
				mt::put16(p + 3, static_cast<uint32_t>(fPaths[i].y));
			}
			if (landed && pass == 0) {
				userActive();
			}
			send(report, sizeof(report));
		}
		return;
	}
	if (landed) {
		userActive();
	}
	pathFrame(first);
	if (twice) {
		pathFrame(second);
	}
}

// One relative mouse report: [buttons, dx lo, dx hi, dy lo, dy hi, wheel]. One that says nothing (no motion, no wheel, the buttons as
// they were) is not sent.
void
ASoftwareMacHidDevice::relativeReport(int32_t dx, int32_t dy, uint8_t buttons, int8_t wheel)
{
	dx = dx < -32767 ? -32767 : dx > 32767 ? 32767 : dx;
	dy = dy < -32767 ? -32767 : dy > 32767 ? 32767 : dy;
	if (!dx && !dy && !wheel && buttons == fLast[0]) {
		return;
	}
	const uint8_t bytes[6] = {buttons, static_cast<uint8_t>(dx), static_cast<uint8_t>(dx >> 8), static_cast<uint8_t>(dy),
	    static_cast<uint8_t>(dy >> 8), static_cast<uint8_t>(wheel)};
	fLast[0] = buttons;
	send(bytes, 6);
}

// One tablet report: [buttons, x lo, x hi, y lo, y hi, wheel]. A report equal to the last one is not sent, unless it scrolls.
void
ASoftwareMacHidDevice::tabletReport(int32_t x, int32_t y, uint8_t buttons, int8_t wheel)
{
	const uint8_t bytes[6] = {buttons, static_cast<uint8_t>(x), static_cast<uint8_t>(x >> 8), static_cast<uint8_t>(y),
	    static_cast<uint8_t>(y >> 8), static_cast<uint8_t>(wheel)};
	fPaths[0].x = x;
	fPaths[0].y = y;
	if (!wheel && !memcmp(bytes, fLast, 6)) {
		return;
	}
	memcpy(fLast, bytes, 6);
	send(bytes, 6);
}

// A pointer move to x, y (0..32767), no button, always sent: the touch homing's probe.
void
ASoftwareMacHidDevice::absoluteMove(int32_t x, int32_t y)
{
	// The same place as the last probe is no change to the HID driver's pointer element: it makes no event and WindowServer reports
	// nothing (cmb3: the second probe of a touch, after the relative steps, got none in 60 ms, five times). One unit (0.05 points) apart.
	if (fLast[0] == 0 && x == fPaths[0].x && y == fPaths[0].y && fLast[1] == static_cast<uint8_t>(x) && fLast[2] == static_cast<uint8_t>(x >> 8)) {
		x = x > 0 ? x - 1 : x + 1;
	}
	const uint8_t bytes[6] = {0, static_cast<uint8_t>(x), static_cast<uint8_t>(x >> 8), static_cast<uint8_t>(y), static_cast<uint8_t>(y >> 8), 0};
	fPaths[0].x = x;
	fPaths[0].y = y;
	memcpy(fLast, bytes, 6);
	send(bytes, 6);
}

// The pointer to x, y by the absolute mouse; s is then WindowServer's next report of the cursor (false: none within 60 ms).
bool
ASoftwareMacHidDevice::homeProbe(home::Sample &s, int32_t x, int32_t y)
{
	home::gProbe->absoluteMove(x, y);
	++home::gProbes;
	return home::waitMove(s, 60);
}

// The cursor to the panel's safe place by the relative mouse, step by step (the acceleration decides how far a count goes: the
// gain, counts per point in 8.8, follows what the steps did). True when the cursor is there.
bool
ASoftwareMacHidDevice::homeStep(home::Sample &s)
{
	using namespace home;
	static int64_t gain = 128;
	for (unsigned step = 0; step < 8; ++step) {
		if (inSafe(s)) {
			return true;
		}
		const int64_t dx = (target - s.x) / one, dy = (target - s.y) / one;
		int64_t cx = dx * gain / 256, cy = dy * gain / 256;
		cx = cx < -20000 ? -20000 : cx > 20000 ? 20000 : cx;
		cy = cy < -20000 ? -20000 : cy > 20000 ? 20000 : cy;
		if (!cx && !cy) {
			cx = dx < 0 ? -1 : 1;
		}
		gStep->relativeReport(static_cast<int32_t>(cx), static_cast<int32_t>(cy), 0, 0);
		Sample n = s;
		if (!waitMove(n, 80)) {
			gain = gain * 2 > 2048 ? 2048 : gain * 2;   // nothing moved: harder
			continue;
		}
		const int64_t moved = (absval(n.x - s.x) + absval(n.y - s.y)) / one, want = absval(dx) + absval(dy);
		if (moved > 0) {
			gain = gain * want / moved;
			gain = gain < 16 ? 16 : gain > 2048 ? 2048 : gain;
		}
		s = n;
	}
	return inSafe(s);
}

// The blind way (asoft-touch-home-blind): no cursor reports needed. The relative mouse takes the cursor up to the top edge of the whole
// desktop and along it to the left edge: with the monitor right of the panel, or below it, that is the panel's top left corner (the panel is
// the main display); the touch's own pointer move follows. About 50 ms before a touch that lands 0.8 s or more after the last one.
void
ASoftwareMacHidDevice::homeBlind()
{
	using namespace home;
	uint64_t nanoseconds;
	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	const uint64_t now = nanoseconds / 1000000;
	const bool recent = gBlindAt && now - gBlindAt < 800;
	gBlindAt = now;
	if (recent) {
		return;
	}
	for (unsigned i = 0; i < 3; ++i) {
		gStep->relativeReport(0, -6000, 0, 0);
		IOSleep(4);
	}
	for (unsigned i = 0; i < 8; ++i) {
		gStep->relativeReport(-8000, 0, 0, 0);
		IOSleep(4);
	}
	IOSleep(10);
	if (++gHomed <= 20 || gHomed % 100 == 0) {
		IOLog("asoft-touch-home: blind: the cursor sent to the desktop's top left corner before touch %u\n", gHomed);
	}
}

// Before the first finger of a touch lands at x, y (0..32767): see the notes at namespace home.
void
ASoftwareMacHidDevice::homeBefore(int32_t x, int32_t y)
{
	using namespace home;
	if (!gArmedLogged) {
		gArmedLogged = true;
		IOLog("asoft-touch-home: the first touch: enabled %u, given up %d, absolute mouse %s, relative mouse %s, monitors published %u, plugged %s%s, blind mode %u\n", gEnabled,
		    gDead, gProbe ? "yes" : "no", gStep ? "yes" : "no", &asoft_monitor_publishes ? asoft_monitor_publishes : 0, monitorPlugged() ? "yes" : "no",
		    gAlways ? " (always)" : "", gBlindMode);
	}
	if (!gEnabled || gDead || !monitorSeen()) {
		gMonitorLogged = false;
		return;
	}
	if (!gMonitorLogged) {
		gMonitorLogged = true;
		IOLog("asoft-touch-home: a touch with the monitor plugged in: the homing starts (panel %lld x %lld points known)\n", gPanelW / one, gPanelH / one);
	}
	if (gBlindMode == 1 && gStep) {
		gBlindOn = true;
	}
	if (gBlindOn) {
		homeBlind();
		return;
	}
	if (!gProbe) {
		return;
	}
	Sample s;
	if (!sample(s)) {
		return;   // IOHIDSystem is not there (yet) or its events are not open: nothing to go by
	}
	if (onPanel(s, x, y)) {
		if (gTouchLogs < 40) {
			++gTouchLogs;
			IOLog("asoft-touch-home: touch %d,%d: the cursor is at %lld,%lld, where this touch puts it on the panel\n", x, y, s.x / one, s.y / one);
		}
		return;   // the cursor is where this touch puts it
	}
	const Sample was = s;
	if (!homeProbe(s, x, y)) {
		if (gLogs < 60) {
			++gLogs;
			IOLog("asoft-touch-home: touch %d,%d: cursor at %lld,%lld; the probe got no report from WindowServer in 60 ms (%u in a row)\n", x, y,
			    was.x / one, was.y / one, gSilent + 1);
		}
		if (++gSilent >= 3 && !gHomed) {
			if (gBlindMode && gStep) {
				gBlindOn = true;
				IOLog("asoft-touch-home: WindowServer reported no cursor move after 3 probes: the blind way from now on\n");
				homeBlind();
			} else {
				gDead = true;
				IOLog("asoft-touch-home: WindowServer reported no cursor move after 3 probes: no homing\n");
			}
		}
		return;
	}
	gSilent = 0;
	if (onPanel(s, x, y)) {
		if (gTouchLogs < 40) {
			++gTouchLogs;
			IOLog("asoft-touch-home: touch %d,%d: cursor was at %lld,%lld, the probe put it at %lld,%lld: on the panel (%u probes)\n", x, y,
			    was.x / one, was.y / one, s.x / one, s.y / one, gProbes);
		}
		return;   // on the panel, the size known
	}
	// Not on the panel, or its size is not known (yet): the cursor goes to the panel's safe place, then the touch's own place, from which
	// the panel's size in points follows (a touch's place on the main display is its 0..1 position times the size).
	unsigned steps = 0;
	bool onMain = inSafe(s);   // the probe itself landed in the safe area: that is the panel (the main display)
	if (!onMain && gStep && homeStep(s)) {
		++steps;
		onMain = homeProbe(s, x, y);   // the cursor is on the panel: this touch's place on it
	}
	if (onMain) {
		if (x >= 4096 && x <= 28672 && y >= 4096 && y <= 28672) {
			gPanelW = s.x * (tabletRange - 1) / x;
			gPanelH = s.y * (tabletRange - 1) / y;
		}
		++gHomed;
	}
	if (gLogs < 60 || gHomed % 100 == 0) {
		++gLogs;
		IOLog("asoft-touch-home: touch %d,%d: cursor was at %lld,%lld, the probe put it at %lld,%lld; %s%s; panel %lld x %lld points; "
		    "%u probes, waits %u ms (longest %u)\n", x, y, was.x / one, was.y / one, s.x / one, s.y / one,
		    onMain ? "on the panel" : "NOT on the panel", steps ? " (moved by the relative mouse)" : "", gPanelW / one, gPanelH / one,
		    gProbes, gWaitMs[0], gWaitMs[1]);
	}
}

// asoft-touch-home-fling=SECONDS (a test, off by default): that many seconds after a monitor is plugged in the relative mouse pushes the
// cursor to the right edge of the desktop, onto the monitor (right of the panel). That is what moved every touch to the monitor on hp11
// (2026-12-11), made on purpose and without a resolution change; the next touch has to bring the cursor back. Up to 8 times (a
// replug starts it again). The cursor before and after is in the log.
static void
asoft_fling_thread(void *, wait_result_t)
{
	unsigned since = 0, times = 0;
	bool flung = false;
	for (unsigned tick = 0; tick < 4 * 3600 && times < 8; ++tick) {
		IOSleep(250);
		if (!home::monitorPlugged()) {
			since = 0;
			flung = false;
			continue;
		}
		if (flung || !home::gStep) {
			continue;
		}
		if (++since < home::gFling * 4) {
			continue;
		}
		flung = true;
		++times;
		home::Sample before = {}, after = {};
		const bool had = home::sample(before);
		for (unsigned i = 0; i < 8; ++i) {
			home::gStep->relativeReport(8000, 0, 0, 0);
			IOSleep(4);
		}
		IOSleep(400);
		const bool has = home::sample(after);
		IOLog("asoft-touch-home: fling %u: the cursor was at %lld,%lld (%s), the relative mouse sent it right: now at %lld,%lld (%s)\n", times,
		    before.x / home::one, before.y / home::one, had ? "read" : "unread", after.x / home::one, after.y / home::one, has ? "read" : "unread");
	}
}

// The tablet's gestures, a touch screen's way:
//   one finger      the pointer goes where it lands; the left button goes down once it has stayed 60 ms or moved more than
//                   about 1.5 mm (a drag then starts where it landed), and up when it lifts: a quick tap is a click
//   two fingers     scroll (the wheel, from their mean height: the content follows the fingers under macOS's default natural
//                   scrolling), the pointer stays; until every finger has lifted, whatever lifts first
//   two-finger tap  lifted within 300 ms, moved less than about 1.5 mm: a right click (button 2)
// asoft-mac-scroll=N sets the tablet units (32768 the screen's height) per wheel step (default 400).
static uint32_t gScrollUnit = 400;

void
ASoftwareMacHidDevice::tabletTouched(const int *xs, const int *ys, unsigned count)
{
	uint64_t nanoseconds;
	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	const uint64_t now = nanoseconds / 1000000;
	constexpr int32_t slop = 300;   // tablet units: about 1.5 mm of the panel
	const int32_t px = fPaths[0].x, py = fPaths[0].y;
	if (count == 0) {
		if (fTwo) {
			if (now - fTwoAt < 300 && fTwoMoved < slop) {
				tabletReport(px, py, 2, 0);
				tabletReport(px, py, 0, 0);
			}
		} else if (fOneActive) {
			if (!fOnePressed) {
				tabletReport(fOneX, fOneY, 1, 0);
			}
			tabletReport(px, py, 0, 0);
		}
		fTwo = fOneActive = fOnePressed = false;
		return;
	}
	if (count >= 2 || fTwo) {
		int64_t sum = 0;
		for (unsigned i = 0; i < count; ++i) {
			sum += ys[i];
		}
		const int32_t meanY = clampRange(sum * tabletRange / (static_cast<int64_t>(count) * axisY));
		if (!fTwo) {
			if (fOnePressed) {
				tabletReport(px, py, 0, 0);   // a press already sent is let go: no drag under a scroll
			}
			fTwo = true;
			fOneActive = fOnePressed = false;
			fTwoAt = now;
			fTwoMoved = 0;
			fScrollRest = 0;
			fScrollY = meanY;
			fTwoCount = count;
			return;
		}
		if (count != fTwoCount) {   // a finger more or less: the mean jumps; start again from here
			fTwoCount = count;
			fScrollY = meanY;
			return;
		}
		const int32_t dy = meanY - fScrollY;
		fScrollY = meanY;
		fTwoMoved += dy < 0 ? -dy : dy;
		fScrollRest -= dy;   // fingers moving up (dy < 0): wheel up
		const int32_t unit = static_cast<int32_t>(gScrollUnit);
		int32_t steps = fScrollRest / unit;
		steps = steps > 127 ? 127 : steps < -127 ? -127 : steps;
		if (steps) {
			fScrollRest -= steps * unit;
			tabletReport(px, py, 0, static_cast<int8_t>(steps));
		}
		return;
	}
	const int32_t x = clampRange(static_cast<int64_t>(xs[0]) * tabletRange / axisX);
	const int32_t y = clampRange(static_cast<int64_t>(ys[0]) * tabletRange / axisY);
	if (!fOneActive) {
		fOneActive = true;
		fOnePressed = false;
		fOneAt = now;
		fOneX = x;
		fOneY = y;
		userActive();
		asoft_mac_hid_counts[3]++;
		tabletReport(x, y, 0, 0);
		return;
	}
	if (!fOnePressed) {
		const int32_t dx = x - fOneX, dy = y - fOneY;
		if (now - fOneAt < 60 && dx < slop && dx > -slop && dy < slop && dy > -slop) {
			tabletReport(x, y, 0, 0);
			return;
		}
		tabletReport(fOneX, fOneY, 1, 0);
		fOnePressed = true;
	}
	tabletReport(x, y, 1, 0);
}

void
ASoftwareMacHidDevice::pathFrame(const uint8_t *stages)
{
	uint64_t nanoseconds;
	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	const uint32_t now = static_cast<uint32_t>(nanoseconds / 1000000);
	fMilliseconds = now > fMilliseconds ? now : fMilliseconds + 1;
	uint8_t bytes[mt::headerSize + mt::pathSize * maxPaths] = {};
	unsigned paths = 0;
	for (unsigned i = 0; i < maxPaths; ++i) {
		if (!stages[i]) {
			continue;
		}
		Path &path = fPaths[i];
		uint8_t *p = bytes + mt::headerSize + mt::pathSize * paths++;
		const int32_t x = static_cast<int32_t>(static_cast<int64_t>(path.x) * mt::width / (tabletRange - 1));
		const int32_t y = static_cast<int32_t>(mt::height - static_cast<int64_t>(path.y) * mt::height / (tabletRange - 1));
		int32_t vx = 0, vy = 0;
		if (stages[i] == mt::touching && fMilliseconds > path.milliseconds) {
			const int32_t dt = static_cast<int32_t>(fMilliseconds - path.milliseconds);
			vx = (x - path.mmX) * 80 / dt;
			vy = (y - path.mmY) * 80 / dt;
			vx = vx < -32767 ? -32767 : vx > 32767 ? 32767 : vx;
			vy = vy < -32767 ? -32767 : vy > 32767 ? 32767 : vy;
		}
		path.mmX = x;
		path.mmY = y;
		path.milliseconds = fMilliseconds;
		p[0] = static_cast<uint8_t>(i + 1);
		p[1] = stages[i];
		p[2] = static_cast<uint8_t>(i < 4 ? i + 2 : 1);   // index, middle, ring, little finger, then thumbs
		p[3] = 1;                                         // a hand
		mt::put16(p + 4, static_cast<uint32_t>(x));
		mt::put16(p + 6, static_cast<uint32_t>(y));
		mt::put16(p + 8, static_cast<uint32_t>(vx));
		mt::put16(p + 10, static_cast<uint32_t>(vy));
		mt::put16(p + 12, 400);     // radii: 4 and 3.5 mm
		mt::put16(p + 14, 350);
		mt::put16(p + 16, 16384);   // upright
		mt::put16(p + 18, 256);     // size 1
		mt::put16(p + 20, 256);     // density 1
	}
	bytes[0] = mt::pathFrame;
	bytes[1] = fFrame++;
	bytes[2] = mt::headerSize;
	bytes[3] = 2;
	mt::put32(bytes + 4, fMilliseconds);
	bytes[16] = static_cast<uint8_t>(paths);
	bytes[17] = mt::pathSize;
	send(bytes, mt::headerSize + mt::pathSize * paths);
}

// ---- the transport's sinks (its worker thread) ----

static void
touchSink(void *context)
{
	int ids[12], xs[12], ys[12];
	unsigned count = 0;
	for (unsigned tries = 0; tries < 1000; ++tries) {
		const uint32_t seq = native_touch_seq;
		if (seq & 1) {
			continue;
		}
		__asm__ volatile("dmb ish" ::: "memory");
		count = native_touch_count;
		count = count > 12 ? 12 : count;
		for (unsigned i = 0; i < count; ++i) {
			ids[i] = native_touch_ids[i];
			xs[i] = native_touch_xs[i];
			ys[i] = native_touch_ys[i];
		}
		__asm__ volatile("dmb ish" ::: "memory");
		if (native_touch_seq == seq) {
			break;
		}
	}
	asoft_mac_hid_counts[2]++;
	static_cast<ASoftwareMacHidDevice *>(context)->touched(ids, xs, ys, count);
	native_touch_hid_reports = native_touch_hid_reports + 1;
}

static void
keyboardSink(void *context, const uint8_t *report)
{
	static_cast<ASoftwareMacHidDevice *>(context)->send(report, 8);
}

// A mouse frame: the tablet's report as it is (the host moved the cursor, the buttons are HID's, the wheel's steps since the
// last frame). Any frame is user activity, as on a Mac (userActive keeps it to once a second).
static void
pointerSink(void *context, int32_t x, int32_t y, uint8_t buttons, int8_t wheel)
{
	ASoftwareMacHidDevice *device = static_cast<ASoftwareMacHidDevice *>(context);
	device->userActive();
	device->tabletReport(clampRange(x), clampRange(y), buttons & 7, wheel);
}

static void
relativeSink(void *context, int32_t dx, int32_t dy, uint8_t buttons, int8_t wheel)
{
	ASoftwareMacHidDevice *device = static_cast<ASoftwareMacHidDevice *>(context);
	device->userActive();
	device->relativeReport(dx, dy, buttons & 7, wheel);
}

// ---- the start ----

// What the touch MacBook Pro's touch controller has AppleMultitouchHIDService give its AppleMultitouchDevice (DroidVMInput's):
// HSTouchHIDService.plugin rather than the personality's MultitouchHID.plugin, the generic touch sensing algorithms stage.
static OSDictionary *
multitouchProperties()
{
	OSDictionary *properties = OSDictionary::withCapacity(3), *plugins = OSDictionary::withCapacity(1);
	OSDictionary *algs = OSDictionary::withCapacity(4);
	OSArray *config = OSArray::withCapacity(1);
	OSString *framework = OSString::withCString("SensingAlgsService.framework"), *interface = OSString::withCString("SASInterfaceTouch");
	OSNumber *platform = OSNumber::withNumber(0xe0, 32), *packet = OSNumber::withNumber(0xff60, 32);
	const bool made = properties && plugins && algs && config && framework && interface && platform && packet;
	if (made) {
		algs->setObject("SAFrameworkName", framework);
		algs->setObject("SASInterfaceClassName", interface);
		algs->setObject("PlatformID", platform);
		algs->setObject("MaxPacketSize", packet);
		config->setObject(algs);
		properties->setObject("HSTouchHIDService", kOSBooleanTrue);
		properties->setObject("IOCFPlugInTypes", plugins);
		properties->setObject("SensingAlgsConfig", config);
	}
	OSSafeReleaseNULL(plugins);
	OSSafeReleaseNULL(algs);
	OSSafeReleaseNULL(config);
	OSSafeReleaseNULL(framework);
	OSSafeReleaseNULL(interface);
	OSSafeReleaseNULL(platform);
	OSSafeReleaseNULL(packet);
	if (!made) {
		OSSafeReleaseNULL(properties);
	}
	return properties;
}

// The built-in touch screen's AppleMultitouchDevice: SkyLight takes a digitizer only with a displayUUID.
static bool
multitouchPublished(void *, void *, IOService *service, IONotifier *)
{
	for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider()) {
		if (OSDynamicCast(ASoftwareMacHidDevice, provider)) {
			service->setProperty("displayUUID", gDisplayUUID);
			IOLog("oneios-hid: %s gets displayUUID %s\n", service->getMetaClass()->getClassName(), gDisplayUUID);
			// HSTouchHIDService.plugin matches AppleMultitouchDevice with HSTouchHIDService = true (its Info.plist); without it hidd
			// loads no touch plug-in and only WindowServer's MultitouchSupport client sees the frames. Whether the HID service
			// copied the device's DefaultMultitouchProperties is logged; missing keys are set here, before user space matches.
			const bool had = service->getProperty("HSTouchHIDService") == kOSBooleanTrue;
			unsigned added = 0;
			if (OSDictionary *properties = multitouchProperties()) {
				if (OSCollectionIterator *keys = OSCollectionIterator::withCollection(properties)) {
					while (const OSSymbol *key = OSDynamicCast(OSSymbol, keys->getNextObject())) {
						if (!service->getProperty(key)) {
							service->setProperty(key, properties->getObject(key));
							++added;
						}
					}
					keys->release();
				}
				properties->release();
			}
			IOLog("oneios-hid: %s had HSTouchHIDService %s; %u multitouch properties added\n", service->getMetaClass()->getClassName(),
			    had ? "true" : "no", added);
			break;
		}
	}
	return true;
}

// IOHIDEventDriver for the keyboard and the tablet (vendor and product), as DroidVM's DroidVMHIDEventDriver personality.
static void
addPersonality(void)
{
	OSArray *drivers = OSArray::withCapacity(1);
	OSDictionary *personality = OSDictionary::withCapacity(6);
	OSString *bundle = OSString::withCString("com.apple.iokit.IOHIDEventDriver"), *driver = OSString::withCString("IOHIDEventDriver");
	OSString *provider = OSString::withCString("IOHIDInterface");
	OSNumber *vendor = OSNumber::withNumber(vendorId, 32), *product = OSNumber::withNumber(keyboardProduct, 32);
	OSNumber *score = OSNumber::withNumber(100000, 32);
	bool added = false;
	if (drivers && personality && bundle && driver && provider && vendor && product && score) {
		personality->setObject("CFBundleIdentifier", bundle);
		personality->setObject("IOClass", driver);
		personality->setObject("IOProviderClass", provider);
		personality->setObject("VendorID", vendor);
		personality->setObject("ProductID", product);
		personality->setObject("IOProbeScore", score);
		drivers->setObject(personality);
		// touchUsb: the touch screen too, so that IOHIDEventDriver (digitizer events) outbids AppleMultitouchHIDService. Through
		// AppleMultitouchDevice a touch screen ends in HSTouchHIDService's SA pipeline (parser type < 1000), which needs
		// SensingAlgsService.framework; 26B131 (VirtualMac2,1) ships none, so HSTSensingAlgs fails and the pipeline is never made.
		if (gTouchMode == touchUsb) {
			if (OSDictionary *touch = OSDictionary::withDictionary(personality)) {
				if (OSNumber *touchId = OSNumber::withNumber(touchProduct, 32)) {
					touch->setObject("ProductID", touchId);
					touchId->release();
					drivers->setObject(touch);
				}
				touch->release();
			}
		}
		added = gIOCatalogue && gIOCatalogue->addDrivers(drivers, false);
	}
	OSSafeReleaseNULL(drivers);
	OSSafeReleaseNULL(personality);
	OSSafeReleaseNULL(bundle);
	OSSafeReleaseNULL(driver);
	OSSafeReleaseNULL(provider);
	OSSafeReleaseNULL(vendor);
	OSSafeReleaseNULL(product);
	OSSafeReleaseNULL(score);
	IOLog(added ? "oneios-hid: IOHIDEventDriver personality added for the keyboard and the tablet (vendor 0x1af4, product 0x1052)%s\n"
	    : "oneios-hid: the IOHIDEventDriver personality was not added%s\n",
	    gTouchMode == touchUsb ? " and the touch screen (product 0x1053)" : "");
}

static ASoftwareMacHidDevice *
publish(uint32_t kind, IOService *resource, const char *what)
{
	ASoftwareMacHidDevice *device = OSTypeAlloc(ASoftwareMacHidDevice);
	if (!device || !device->init(nullptr)) {
		OSSafeReleaseNULL(device);
		IOLog("oneios-hid: %s: the device could not be made\n", what);
		return nullptr;
	}
	device->fKind = kind;
	for (auto &path : device->fPaths) {
		path.id = -1;
	}
	if (kind == kindTouch && builtInTouch()) {
		device->setProperty("Built-In", kOSBooleanTrue);   // the touch processor takes a display's touches from a built-in one only
		device->setProperty("displayUUID", gDisplayUUID);
		if (OSDictionary *properties = multitouchProperties()) {
			device->setProperty("DefaultMultitouchProperties", properties);
			properties->release();
		}
	}
	if (!device->attach(resource)) {
		device->release();
		IOLog("oneios-hid: %s: the device could not be attached\n", what);
		return nullptr;
	}
	if (!device->start(resource)) {
		device->detach(resource);
		device->release();
		IOLog("oneios-hid: %s: the device did not start\n", what);
		return nullptr;
	}
	IOLog("oneios-hid: %s: HID device started under %s\n", what, resource->getName());
	return device;
}

// Bring-up: who attached to the devices, and the event services user space can see.
static void
describe(ASoftwareMacHidDevice *const *devices, unsigned count)
{
	for (unsigned d = 0; d < count; ++d) {
		if (!devices[d]) {
			continue;
		}
		const char *what = devices[d]->name();
		OSIterator *interfaces = devices[d]->getChildIterator(gIOServicePlane);
		unsigned seen = 0;
		while (OSObject *object = interfaces ? interfaces->getNextObject() : nullptr) {
			IOService *interface = OSDynamicCast(IOService, object);
			if (!interface) {
				continue;
			}
			OSIterator *clients = interface->getChildIterator(gIOServicePlane);
			unsigned n = 0;
			while (OSObject *client = clients ? clients->getNextObject() : nullptr) {
				IOService *service = OSDynamicCast(IOService, client);
				unsigned users = 0;
				OSIterator *below = service ? service->getClientIterator() : nullptr;
				while (OSObject *user = below ? below->getNextObject() : nullptr) {
					users += OSDynamicCast(IOUserClient, user) != nullptr;
				}
				OSSafeReleaseNULL(below);
				IOLog("oneios-hid: %s: %s -> %s (%u user client(s))\n", what, interface->getMetaClass()->getClassName(),
				    client->getMetaClass()->getClassName(), users);
				// One level further (AppleMultitouchHIDService's AppleMultitouchDevice): the service user space opens.
				OSIterator *grand = service ? service->getChildIterator(gIOServicePlane) : nullptr;
				while (OSObject *object = grand ? grand->getNextObject() : nullptr) {
					IOService *child = OSDynamicCast(IOService, object);
					if (!child) {
						continue;
					}
					unsigned childUsers = 0;
					OSIterator *its = child->getClientIterator();
					while (OSObject *user = its ? its->getNextObject() : nullptr) {
						childUsers += OSDynamicCast(IOUserClient, user) != nullptr;
					}
					OSSafeReleaseNULL(its);
					OSObject *uuid = child->getProperty("displayUUID");
					OSString *uuidText = OSDynamicCast(OSString, uuid);
					IOLog("oneios-hid: %s:   %s -> %s (%u user client(s))%s%s\n", what, client->getMetaClass()->getClassName(),
					    child->getMetaClass()->getClassName(), childUsers, uuidText ? ", displayUUID " : "",
					    uuidText ? uuidText->getCStringNoCopy() : "");
					// Who opened it: XNU names every user client's creator ("pid N, name") in IOUserClientCreator.
					OSIterator *owners = child->getClientIterator();
					while (OSObject *user = owners ? owners->getNextObject() : nullptr) {
						IOService *userService = OSDynamicCast(IOService, user);
						OSString *creator = userService ? OSDynamicCast(OSString, userService->getProperty("IOUserClientCreator")) : nullptr;
						IOLog("oneios-hid: %s:     client %s%s%s\n", what, user->getMetaClass()->getClassName(),
						    creator ? " opened by " : "", creator ? creator->getCStringNoCopy() : "");
					}
					OSSafeReleaseNULL(owners);
					IOLog("oneios-hid: %s:     HSTouchHIDService %s, SensingAlgsConfig %s\n", what,
					    child->getProperty("HSTouchHIDService") == kOSBooleanTrue ? "true" : "no",
					    child->getProperty("SensingAlgsConfig") ? "set" : "no");
					// The services below it (a kernel event driver would sit here and publish an IOHIDEventService).
					OSIterator *kids = child->getChildIterator(gIOServicePlane);
					while (OSObject *kid = kids ? kids->getNextObject() : nullptr) {
						IOLog("oneios-hid: %s:     child %s\n", what, kid->getMetaClass()->getClassName());
					}
					OSSafeReleaseNULL(kids);
				}
				OSSafeReleaseNULL(grand);
				++n;
			}
			OSSafeReleaseNULL(clients);
			if (!n) {
				IOLog("oneios-hid: %s: %s has no client\n", what, interface->getMetaClass()->getClassName());
			}
			++seen;
		}
		OSSafeReleaseNULL(interfaces);
		if (!seen) {
			IOLog("oneios-hid: %s: no IOHIDInterface\n", what);
		}
	}
	IOLog("oneios-hid: virtio-input %llu events, %llu frames, %llu finger sets, %llu key reports, %llu mouse frames; devices: "
	    "%llu keyboard reports, %llu touch and mouse reports, %llu sets read, %llu contacts begun\n", droidvm_input_events,
	    droidvm_input_frames, droidvm_input_published, droidvm_input_key_reports, asoft_pointer_reports, asoft_mac_hid_counts[0],
	    asoft_mac_hid_counts[1], asoft_mac_hid_counts[2], asoft_mac_hid_counts[3]);
}

struct MetaClassHead { void *vtable; void *reserved; const OSMetaClass *superClassLink; };

static bool
oneios_hid_register(void)
{
	OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
	const OSSymbol *parentName = OSSymbol::withCString("IOHIDDevice");
	const OSMetaClass *live = parentName ? OSMetaClass::getMetaClassWithName(parentName) : nullptr;
	OSSafeReleaseNULL(parentName);
	if (status != kOSReturnSuccess || !live) {
		oneios_hid_stage = 0x40;
		IOLog("oneios-hid: no IOHIDFamily (load status 0x%x): no keyboard, no touch\n", status);
		return false;
	}
	status = OSKext::loadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver", true, false, kOSKextExcludeNone,
	    kOSKextExcludeNone, nullptr);
	if (status != kOSReturnSuccess) {
		IOLog("oneios-hid: com.apple.iokit.IOHIDEventDriver did not load (0x%x)\n", status);
	}
	oneios_hid_stage = 1;
	const OSMetaClass *bound = reinterpret_cast<const OSMetaClass *>(oneios_hid_parent_meta_link + vm_kernel_slide);
	if (live != bound || live->getClassSize() != oneios_hid_parent_size) {
		oneios_hid_stage = 0x81;
		IOLog("oneios-hid: the live IOHIDDevice (%p, %u bytes) is not the bound one (%p, %u bytes): the bindings are for "
		    "another kernel collection; nothing started\n", live, live->getClassSize(), bound, oneios_hid_parent_size);
		return false;
	}
	oneios_hid_stage = 2;
	void *module = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!module) {
		oneios_hid_stage = 0x82;
		IOLog("oneios-hid: the kernel's module could not be opened for class registration\n");
		return false;
	}
	asoft_mac_hid_static_init();
	// The superclass the static initializer passed is the absolute symbol's value: the link address.
	MetaClassHead *head = reinterpret_cast<MetaClassHead *>(asoft_mac_hid_meta);
	if (reinterpret_cast<uint64_t>(head->superClassLink) == oneios_hid_parent_meta_link) {
		head->superClassLink = bound;
	}
	if (head->superClassLink != bound || OSMetaClass::postModLoad(module)) {
		oneios_hid_stage = 0x82;
		IOLog("oneios-hid: the class did not register below IOHIDDevice (%p)\n", bound);
		return false;
	}
	oneios_hid_stage = 3;
	addPersonality();
	return true;
}

static void
oneios_hid_thread(void *, wait_result_t)
{
	OSDictionary *match = IOService::serviceMatching("IOHIDResource");
	IOService *resource = nullptr;
	for (unsigned waited = 0; match && !resource && waited < 1800; waited += 10) {
		resource = IOService::waitForMatchingService(match, 10ULL * NSEC_PER_SEC);
	}
	OSSafeReleaseNULL(match);
	if (!resource) {
		oneios_hid_stage = 0x83;
		IOLog("oneios-hid: no IOHIDResource service after 30 minutes: no keyboard, no touch\n");
		return;
	}
	oneios_hid_stage = 4;
	if (builtInTouch()) {
		OSDictionary *matching = IOService::serviceMatching("AppleMultitouchDevice");
		if (matching) {
			IOService::addMatchingNotification(gIOFirstPublishNotification, matching, multitouchPublished, nullptr, nullptr);
		}
		OSSafeReleaseNULL(matching);
	}
	ASoftwareMacHidDevice *devices[4] = {};
	devices[0] = publish(kindKeyboard, resource, "keyboard");
	devices[1] = publish(gTouchMode == touchTablet ? kindTablet : kindTouch, resource,
	    gTouchMode == touchTablet ? "tablet" : gTouchMode == touchBuiltIn ? "touch screen (built-in)" :
	    gTouchMode == touchUsb ? "touch screen (built-in, USB reports)" : "touch screen (Sidecar)");
	// The mouse: always there, fed only when xnuhost has a pointer device (mouse=1); a kernel's transport without one never calls.
	devices[2] = publish(kindPointer, resource, "mouse");
	if (home::gEnabled && gTouchMode == touchUsb) {
		home::gProbe = devices[2];   // the homing's probe: the pointer's absolute move with no button
	}
	if (devices[0]) {
		native_keyboard_set_sink(keyboardSink, devices[0]);
	}
	if (devices[1]) {
		native_touch_set_sink(touchSink, devices[1]);
	}
	if (devices[2]) {
		native_pointer_set_sink(pointerSink, devices[2]);
	}
	// The transport last: its worker reports to the sinks from its first frame on.
	droidvm_input_start();
	// The transport's pointer says relative motion (a second display): a relative mouse beside the absolute one takes its frames, and
	// macOS moves the cursor across the displays. Boot argument asoft-mac-relmouse=0: the absolute mouse only, which stays on the panel.
	uint32_t relative = 1;
	PE_parse_boot_argn("asoft-mac-relmouse", &relative, sizeof(relative));
	const bool relativeSource = relative && native_pointer_relative();
	// The touch homing moves the cursor back onto the panel with a relative mouse too, so one is published for it (idle otherwise).
	const bool homing = home::gEnabled && gTouchMode == touchUsb;
	if (relativeSource || homing) {
		devices[3] = publish(kindRelative, resource, "relative mouse");
		if (devices[3] && relativeSource) {
			native_pointer_set_relative_sink(relativeSink, devices[3]);
		}
	}
	if (homing) {
		home::gStep = devices[3];
	}
	resource->release();
	IOLog("oneios-hid: virtio-input: %u device(s) in the device tree, %u started; touch mode %u (0 tablet, 1 built-in, 2 Sidecar)\n",
	    droidvm_input_found, droidvm_input_started, gTouchMode);
	oneios_hid_stage = devices[0] && devices[1] ? 5 : 0x84;
	const unsigned at[] = {30, 120, 300, 900};
	unsigned slept = 0;
	for (unsigned when : at) {
		IOSleep((when - slept) * 1000);
		slept = when;
		describe(devices, 4);
	}
}

void
oneios_hid_input_start(void)
{
	uint32_t enabled = 1;
	PE_parse_boot_argn("oneios-hid", &enabled, sizeof(enabled));
	PE_parse_boot_argn("asoft-mac-touch", &gTouchMode, sizeof(gTouchMode));
	PE_parse_boot_argn("asoft-mac-scroll", &gScrollUnit, sizeof(gScrollUnit));
	PE_parse_boot_argn("asoft-touch-home", &home::gEnabled, sizeof(home::gEnabled));
	PE_parse_boot_argn("asoft-touch-home-always", &home::gAlways, sizeof(home::gAlways));
	PE_parse_boot_argn("asoft-touch-home-blind", &home::gBlindMode, sizeof(home::gBlindMode));
	if (gScrollUnit < 16) {
		gScrollUnit = 16;
	}
	if (gTouchMode > touchUsb) {
		gTouchMode = touchSidecar;
	}
	strlcpy(gDisplayUUID, "44726F69-6456-4D00-0000-000000000001", sizeof(gDisplayUUID));
	PE_parse_boot_argn("asoft-mac-display-uuid", gDisplayUUID, sizeof(gDisplayUUID) - 1);
	if (!enabled || oneios_hid_stage) {
		return;
	}
	if (!oneios_hid_register()) {
		return;
	}
	thread_t thread;
	if (kernel_thread_start(oneios_hid_thread, nullptr, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	PE_parse_boot_argn("asoft-touch-home-trace", &home::gTrace, sizeof(home::gTrace));
	if (home::gTrace && kernel_thread_start(home::traceThread, nullptr, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	PE_parse_boot_argn("asoft-touch-home-fling", &home::gFling, sizeof(home::gFling));
	if (home::gFling && kernel_thread_start(asoft_fling_thread, nullptr, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
