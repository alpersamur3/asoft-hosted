// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel: a hardware keyboard of its own for the guest (visionOS, and iOS with asoft-hid-keyboard).
//
// xnuhost's "OneiOS keyboard" virtio device (keyboard=1, /arm-io/input-N) is read by the staged DroidVMVirtioInput.c, which
// makes USB boot reports of its keys and hands them to the sink of native_keyboard_set_sink. Nothing set that sink in this
// archive: the buttons device's keyboard collection is gone since asoft-hid-buttons=1, and was never fed. So the keys ended
// in the transport. This file publishes a second HID device for them and sets the sink.
//
//   OneiOSKeyboard "ASoftware Keyboard"   Generic Desktop / Keyboard, transport USB, not Built-In: an external keyboard.
//                                         The boot report (8 modifiers, 6 keys) and the five LEDs, which are taken and
//                                         ignored (the guest sets Caps Lock).
//
// Apart from the buttons device on purpose: a keyboard collection there made iOS drop the side key (README.md, "Buttons").
// When and whether it is published: OneiOSKeyboardQueue.inc. Held keys repeat by the guest's own repeat. Releases are
// xnuhost's: it sends every held key's release when its client goes.
//
// The reports go to the family on a thread of this file, not on the transport's worker: the first one waits for the device
// to start and for backboardd to open its event service, and the worker carries touch and head poses.
//
// The log never says which keys: counts only.
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <kern/thread.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSSerialize.h>
#include <pexpert/pexpert.h>

#include "OneiOSKeyboardQueue.inc"

extern "C" {
// DroidVMVirtioInput.c: 1 when it found a device with a keyboard's letters; its boot reports' sink.
extern volatile uint32_t oneios_keyboard_found;
void native_keyboard_set_sink(void (*sink)(void *, const uint8_t *), void *context);
unsigned oneios_keyboard_select(void);
void oneios_keyboard_start(IOService *resource, uint32_t log);
}

namespace {

// QEMU hw/input/hid.c's keyboard descriptor (DroidVMInput's), as the macOS HID code has it.
const uint8_t keyboardDescriptor[] = {
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
	0x75, 0x01, 0x95, 0x08, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
	0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,
	0x95, 0x01, 0x75, 0x03, 0x91, 0x01,
	0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x81, 0x00,
	0xc0,
};

oneios_keyboard_queue gQueue;
IOLock *gLock;
unsigned gMode;
uint32_t gLog = 1;

} // namespace

class OneiOSKeyboard : public IOHIDDevice
{
	OSDeclareDefaultStructors(OneiOSKeyboard)

public:
	IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
	OSString *newTransportString() const override { return OSString::withCString("USB"); }
	OSString *newManufacturerString() const override { return OSString::withCString("ASoftware"); }
	OSString *newProductString() const override { return OSString::withCString("ASoftware Keyboard"); }
	OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x1af4, 32); }
	OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x1052, 32); }
	OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x4f4e0001, 32); }
	OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x01, 32); }
	OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x06, 32); }
	IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
};

OSDefineMetaClassAndStructors(OneiOSKeyboard, IOHIDDevice)

IOReturn
OneiOSKeyboard::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
	*descriptor = IOBufferMemoryDescriptor::withBytes(keyboardDescriptor, sizeof(keyboardDescriptor), kIODirectionNone);
	return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

// The LEDs (Caps Lock): there is none to light.
IOReturn
OneiOSKeyboard::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
	return reportType == kIOHIDReportTypeOutput ? kIOReturnSuccess : IOHIDDevice::setReport(report, reportType, options);
}

namespace {

// The IOHIDEventDriver below a device, if one has attached.
IORegistryEntry *
keyboardEventDriver(IORegistryEntry *parent, unsigned depth)
{
	OSIterator *it = depth ? parent->getChildIterator(gIOServicePlane) : nullptr;
	if (!it) {
		return nullptr;
	}
	IORegistryEntry *found = nullptr;
	while (OSObject *child = it->getNextObject()) {
		IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
		if (!entry) {
			continue;
		}
		found = entry->metaCast("IOHIDEventDriver") ? entry : keyboardEventDriver(entry, depth - 1);
		if (found) {
			break;
		}
	}
	it->release();
	return found;
}

// The user clients on the event driver, and the events they say they queued for their processes (their "DebugState").
unsigned
keyboardClients(IORegistryEntry *device, unsigned long long *queued)
{
	*queued = 0;
	IORegistryEntry *driver = keyboardEventDriver(device, 4);
	OSIterator *it = driver ? driver->getChildIterator(gIOServicePlane) : nullptr;
	if (!it) {
		return 0;
	}
	unsigned count = 0;
	while (OSObject *child = it->getNextObject()) {
		IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
		if (!entry || !entry->metaCast("IOUserClient")) {
			continue;
		}
		count++;
		OSObject *state = entry->copyProperty("DebugState");
		OSSerialize *text = state ? OSSerialize::withCapacity(2048) : nullptr;
		if (text && state->serialize(text)) {
			const char *at = strnstr(text->text(), "<key>EnqueueEventCount</key>", strlen(text->text()));
			at = at ? strchr(at + strlen("<key>EnqueueEventCount</key>"), '>') : nullptr;
			*queued += at ? strtouq(at + 1, nullptr, 0) : 0;
		}
		OSSafeReleaseNULL(text);
		OSSafeReleaseNULL(state);
	}
	it->release();
	return count;
}

// The transport's sink, on its worker.
void
keyboardSink(void *, const uint8_t *report)
{
	IOLockLock(gLock);
	const bool kept = oneios_keyboard_push(&gQueue, report);
	IOLockUnlock(gLock);
	if (kept) {
		IOLockWakeup(gLock, &gQueue, true);
	}
}

void
keyboardThread(void *parameter, wait_result_t)
{
	IOService *resource = static_cast<IOService *>(parameter);
	IOLockLock(gLock);
	while (!gQueue.wanted) {
		IOLockSleep(gLock, &gQueue, THREAD_UNINT);
	}
	IOLockUnlock(gLock);

	OneiOSKeyboard *device = new OneiOSKeyboard;
	if (!device || !device->init() || !device->attach(resource) || !device->start(resource)) {
		IOLog("oneios-hid: keyboard: the device could not be made or started\n");
		return;   // the reports stay in the queue, which only replaces its newest
	}
	IOLog("oneios-hid: keyboard: HID device started under %s (%s)\n", resource->getName(),
	    gMode == ONEIOS_KEYBOARD_AT_START ? "at the start" : "at the first key");
	// A report before backboardd has opened the event service goes to nobody: wait for it, 10 s at most.
	unsigned long long queued = 0;
	unsigned clients = 0, waited = 0;
	for (; waited < 10000 && !(clients = keyboardClients(device, &queued)); waited += 20) {
		IOSleep(20);
	}
	IORegistryEntry *driver = keyboardEventDriver(device, 4);
	IOLog("oneios-hid: keyboard: event driver %s, %u user client(s) on it after %u ms\n",
	    driver ? driver->getMetaClass()->getClassName() : "none", clients, waited);
	IOSleep(100);

	uint64_t sent = 0, drains = 0;
	for (;;) {
		uint8_t report[ONEIOS_KEYBOARD_REPORT];
		IOLockLock(gLock);
		while (!oneios_keyboard_pop(&gQueue, report)) {
			IOLockSleep(gLock, &gQueue, THREAD_UNINT);
		}
		const bool last = !gQueue.count;
		const uint32_t merged = gQueue.merged;
		IOLockUnlock(gLock);
		IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
		const IOReturn result = buffer ? device->handleReport(buffer) : kIOReturnNoMemory;
		OSSafeReleaseNULL(buffer);
		sent++;
		// The first batches and then every 64th: what the event service's clients queued shows that the events went out.
		if (gLog && last && (++drains <= 8 || !(drains % 64))) {
			IOSleep(50);
			clients = keyboardClients(device, &queued);
			IOLog("oneios-hid: keyboard: %llu HID reports (last result 0x%x, %u merged), %llu HID events queued for %u "
			    "client(s)\n", sent, result, merged, queued, clients);
		}
	}
}

} // namespace

// Which keyboard the guest gets (OneiOSKeyboardQueue.inc's modes), read once, before the classes register.
unsigned
oneios_keyboard_select(void)
{
	bool visionos = false;
	if (IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane)) {
		if (OSData *model = OSDynamicCast(OSData, root->getProperty("model"))) {
			visionos = oneios_keyboard_visionos(model->getBytesNoCopy(), model->getLength());
		}
		root->release();
	}
	uint32_t value = 0;
	const bool given = PE_parse_boot_argn("asoft-hid-keyboard", &value, sizeof(value));
	gMode = oneios_keyboard_mode(given, value, visionos);
	IOLog("oneios-hid: keyboard: asoft-hid-keyboard mode %u (%s; %s): %s\n", gMode, given ? "boot argument" : "default",
	    visionos ? "visionOS" : "not visionOS", gMode == ONEIOS_KEYBOARD_OFF ? "no keyboard device" :
	    gMode == ONEIOS_KEYBOARD_AT_START ? "a keyboard device from the start, when xnuhost gives one" :
	    "a keyboard device at the first key, when xnuhost gives one");
	return gMode;
}

// After the transport has looked for its devices: nothing when it found no keyboard.
void
oneios_keyboard_start(IOService *resource, uint32_t log)
{
	if (gMode == ONEIOS_KEYBOARD_OFF) {
		return;
	}
	if (!oneios_keyboard_found) {
		IOLog("oneios-hid: keyboard: xnuhost gives no keyboard device (keyboard=1): none published\n");
		return;
	}
	gLog = log;
	gLock = IOLockAlloc();
	if (!gLock) {
		return;
	}
	gQueue.wanted = gMode == ONEIOS_KEYBOARD_AT_START;
	resource->retain();
	thread_t thread;
	if (kernel_thread_start(keyboardThread, resource, &thread) != KERN_SUCCESS) {
		resource->release();
		return;
	}
	thread_deallocate(thread);
	native_keyboard_set_sink(keyboardSink, nullptr);
}
