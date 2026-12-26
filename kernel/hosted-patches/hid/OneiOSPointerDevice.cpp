// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel: a mouse of its own for the guest, so that visionOS's own pointer follows a gamepad's stick or a
// mouse on the host and what it is over lights up without a press.
//
// xnuhost's "OneiOS mouse" virtio device (mouse=1, /arm-io/input-N) is read by the staged DroidVMVirtioInput.c
// (OneiOSPointer.inc), which hands every frame to the sink set here; this file publishes a HID device for them.
//
//   OneiOSPointer "ASoftware Mouse"   Generic Desktop / Mouse, transport USB, not Built-In: three buttons (the third is
//                                     never set), relative X and Y, Wheel and Consumer AC Pan.
//
// Why relative, and why a mouse: README.md, "The pointer". Apart from the touch screen and the buttons on purpose: neither
// changes. When and whether it is published: OneiOSPointerQueue.inc. Releases are xnuhost's: it sends every held button's
// release when its client goes.
//
// The reports go to the family on a thread of this file, not on the transport's worker: the first one waits for the device
// to start and for backboardd to open its event service, and the worker carries touch and head poses.
//
// The log has counts only.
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

#include "OneiOSPointerQueue.inc"

extern "C" {
// DroidVMVirtioInput.c (OneiOSPointer.inc): the device is taken only when wanted is set; found when one was; its sink.
extern volatile uint32_t oneios_pointer_wanted, oneios_pointer_found;
void oneios_pointer_set_sink(void (*sink)(void *, int32_t, int32_t, uint8_t, int32_t), void *context);
unsigned oneios_pointer_select(void);
void oneios_pointer_start(IOService *resource, uint32_t log);
}

namespace {

const uint8_t pointerDescriptor[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
	0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
	0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,
	0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
	0x05, 0x0c, 0x0a, 0x38, 0x02, 0x95, 0x01, 0x81, 0x06,
	0xc0, 0xc0,
};

oneios_pointer_queue gQueue;
IOLock *gLock;
unsigned gMode;
uint32_t gLog = 1;

} // namespace

class OneiOSPointer : public IOHIDDevice
{
	OSDeclareDefaultStructors(OneiOSPointer)

public:
	IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
	OSString *newTransportString() const override { return OSString::withCString("USB"); }
	OSString *newManufacturerString() const override { return OSString::withCString("ASoftware"); }
	OSString *newProductString() const override { return OSString::withCString("ASoftware Mouse"); }
	OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x1af4, 32); }
	OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x1053, 32); }
	OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x4f4e0002, 32); }
	OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x01, 32); }
	OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x02, 32); }
};

OSDefineMetaClassAndStructors(OneiOSPointer, IOHIDDevice)

IOReturn
OneiOSPointer::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
	*descriptor = IOBufferMemoryDescriptor::withBytes(pointerDescriptor, sizeof(pointerDescriptor), kIODirectionNone);
	return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

namespace {

// The IOHIDEventDriver below a device, if one has attached.
IORegistryEntry *
pointerEventDriver(IORegistryEntry *parent, unsigned depth)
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
		found = entry->metaCast("IOHIDEventDriver") ? entry : pointerEventDriver(entry, depth - 1);
		if (found) {
			break;
		}
	}
	it->release();
	return found;
}

// The user clients on the event driver, and the events they say they queued for their processes (their "DebugState").
unsigned
pointerClients(IORegistryEntry *device, unsigned long long *queued)
{
	*queued = 0;
	IORegistryEntry *driver = pointerEventDriver(device, 4);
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
pointerSink(void *, int32_t x, int32_t y, uint8_t buttons, int32_t wheel)
{
	IOLockLock(gLock);
	const bool kept = oneios_pointer_push(&gQueue, x, y, buttons, wheel);
	IOLockUnlock(gLock);
	if (kept) {
		IOLockWakeup(gLock, &gQueue, true);
	}
}

void
pointerThread(void *parameter, wait_result_t)
{
	IOService *resource = static_cast<IOService *>(parameter);
	IOLockLock(gLock);
	while (!gQueue.wanted) {
		IOLockSleep(gLock, &gQueue, THREAD_UNINT);
	}
	IOLockUnlock(gLock);

	OneiOSPointer *device = new OneiOSPointer;
	if (!device || !device->init() || !device->attach(resource) || !device->start(resource)) {
		IOLog("oneios-hid: pointer: the device could not be made or started\n");
		return;   // the steps stay in the queue, which only adds to its newest
	}
	IOLog("oneios-hid: pointer: HID device started under %s (%s)\n", resource->getName(),
	    gMode == ONEIOS_POINTER_AT_START ? "at the start" : "at the first event");
	// A report before backboardd has opened the event service goes to nobody: wait for it, 10 s at most.
	unsigned long long queued = 0;
	unsigned clients = 0, waited = 0;
	for (; waited < 10000 && !(clients = pointerClients(device, &queued)); waited += 20) {
		IOSleep(20);
	}
	IORegistryEntry *driver = pointerEventDriver(device, 4);
	IOLog("oneios-hid: pointer: event driver %s, %u user client(s) on it after %u ms\n",
	    driver ? driver->getMetaClass()->getClassName() : "none", clients, waited);
	IOSleep(100);

	uint64_t sent = 0, drains = 0;
	for (;;) {
		uint8_t report[ONEIOS_POINTER_REPORT];
		IOLockLock(gLock);
		while (!oneios_pointer_pop(&gQueue, report)) {
			IOLockSleep(gLock, &gQueue, THREAD_UNINT);
		}
		const bool last = !gQueue.count;
		const uint32_t merged = gQueue.merged, back = gQueue.moved_back;
		IOLockUnlock(gLock);
		IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
		const IOReturn result = buffer ? device->handleReport(buffer) : kIOReturnNoMemory;
		OSSafeReleaseNULL(buffer);
		sent++;
		// The first batches and then every 512th: what the event service's clients queued shows that the events went out.
		if (gLog && last && (++drains <= 8 || !(drains % 512))) {
			IOSleep(50);
			clients = pointerClients(device, &queued);
			IOLog("oneios-hid: pointer: %llu HID reports (last result 0x%x, %u merged, %u moves back), %llu HID events queued "
			    "for %u client(s)\n", sent, result, merged, back, queued, clients);
		}
	}
}

} // namespace

// Whether the guest gets a pointer (OneiOSPointerQueue.inc's modes), read once, before the classes register and before
// the transport looks at its devices.
unsigned
oneios_pointer_select(void)
{
	bool visionos = false;
	if (IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane)) {
		if (OSData *model = OSDynamicCast(OSData, root->getProperty("model"))) {
			static const char name[] = "RealityDevice";
			visionos = model->getLength() >= sizeof(name) - 1 && !memcmp(model->getBytesNoCopy(), name, sizeof(name) - 1);
		}
		root->release();
	}
	uint32_t value = 0;
	const bool given = PE_parse_boot_argn("asoft-hid-pointer", &value, sizeof(value));
	gMode = oneios_pointer_mode(given, value, visionos);
	oneios_pointer_wanted = gMode != ONEIOS_POINTER_OFF;
	IOLog("oneios-hid: pointer: asoft-hid-pointer mode %u (%s; %s): %s\n", gMode, given ? "boot argument" : "default",
	    visionos ? "visionOS" : "not visionOS", gMode == ONEIOS_POINTER_OFF ? "no pointer device" :
	    gMode == ONEIOS_POINTER_AT_START ? "a mouse from the start, when xnuhost gives one" :
	    "a mouse at the first event, when xnuhost gives one");
	return gMode;
}

// After the transport has looked for its devices: nothing when it found no pointer.
void
oneios_pointer_start(IOService *resource, uint32_t log)
{
	if (gMode == ONEIOS_POINTER_OFF) {
		return;
	}
	if (!oneios_pointer_found) {
		IOLog("oneios-hid: pointer: xnuhost gives no pointer device (mouse=1): none published\n");
		return;
	}
	gLog = log;
	gLock = IOLockAlloc();
	if (!gLock) {
		return;
	}
	oneios_pointer_queue_init(&gQueue, gMode);
	resource->retain();
	thread_t thread;
	if (kernel_thread_start(pointerThread, resource, &thread) != KERN_SUCCESS) {
		resource->release();
		return;
	}
	thread_deallocate(thread);
	oneios_pointer_set_sink(pointerSink, nullptr);
}
