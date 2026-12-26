// SPDX-License-Identifier: BSD-2-Clause-Patent
// OneiOS, hosted kernel: visionOS's Digital Crown as a HID device of its own, so that turning the app's crown changes an
// environment's immersion. The press is elsewhere (the buttons device, Consumer / Menu).
//
//   OneiOSCrown "ASoftware Crown"   usage page 0xFF0B, usage 1, transport Virtual, Built-In on the event service:
//                                   Generic Desktop / Wheel, relative.
//
// The turns come from the app through xnuhost's input socket as EV_KEY 0x2e7 on the touch screen's virtio device
// (OneiOSSideKeys.inc), so no pointer device is needed: asoft-hid-pointer=0 changes nothing here. What the device is made
// of and why: OneiOSCrown.inc and README.md, "The Digital Crown".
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

#include "OneiOSCrown.inc"

extern "C" {
// DroidVMVirtioInput.c (OneiOSSideKeys.inc): the crown's steps go to the sink set here, on the transport's worker.
void oneios_crown_set_sink(void (*sink)(void *, int32_t), void *context);
unsigned oneios_crown_select(void);
void oneios_crown_start(IOService *resource, uint32_t log);
}

namespace {

oneios_crown_queue gQueue;
IOLock *gLock;
bool gOn;
uint32_t gLog = 1;

} // namespace

class OneiOSCrown : public IOHIDDevice
{
	OSDeclareDefaultStructors(OneiOSCrown)

public:
	IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
	OSString *newTransportString() const override { return OSString::withCString("Virtual"); }
	OSString *newManufacturerString() const override { return OSString::withCString("ASoftware"); }
	OSString *newProductString() const override { return OSString::withCString("ASoftware Crown"); }
	OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x1af4, 32); }
	OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x1054, 32); }
	OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x4f4e0003, 32); }
	OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(ONEIOS_CROWN_USAGE_PAGE, 32); }
	OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(ONEIOS_CROWN_USAGE, 32); }
};

OSDefineMetaClassAndStructors(OneiOSCrown, IOHIDDevice)

IOReturn
OneiOSCrown::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
	*descriptor = IOBufferMemoryDescriptor::withBytes(oneios_crown_descriptor, sizeof(oneios_crown_descriptor), kIODirectionNone);
	return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

namespace {

// The IOHIDEventDriver below a device, if one has attached.
IORegistryEntry *
crownEventDriver(IORegistryEntry *parent, unsigned depth)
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
		found = entry->metaCast("IOHIDEventDriver") ? entry : crownEventDriver(entry, depth - 1);
		if (found) {
			break;
		}
	}
	it->release();
	return found;
}

// The user clients on the event driver, and the events they say they queued for their processes (their "DebugState").
unsigned
crownClients(IORegistryEntry *device, unsigned long long *queued)
{
	*queued = 0;
	IORegistryEntry *driver = crownEventDriver(device, 4);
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

// What SurfBoard matches the service by, as the event service has it.
void
crownDescribe(IORegistryEntry *device)
{
	IORegistryEntry *driver = nullptr;
	unsigned waited = 0;
	for (; waited < 10000 && !(driver = crownEventDriver(device, 4)); waited += 20) {
		IOSleep(20);
	}
	if (!driver) {
		IOLog("oneios-hid: crown: no event driver after %u ms\n", waited);
		return;
	}
	IOSleep(100);       // the driver sets its properties while it starts
	// Built-In comes with the personality; said again where the driver's start did not keep it.
	const bool kept = driver->getProperty("Built-In") == kOSBooleanTrue;
	if (!kept) {
		driver->setProperty("Built-In", kOSBooleanTrue);
	}
	if (IORegistryEntry *interface = driver->getParentEntry(gIOServicePlane)) {
		interface->setProperty("Built-In", kOSBooleanTrue);
	}
	OSObject *page = driver->copyProperty("PrimaryUsagePage"), *usage = driver->copyProperty("PrimaryUsage");
	OSNumber *p = OSDynamicCast(OSNumber, page), *u = OSDynamicCast(OSNumber, usage);
	IOLog("oneios-hid: crown: event driver %s after %u ms: PrimaryUsagePage 0x%x, PrimaryUsage %u, Built-In %s\n",
	    driver->getMetaClass()->getClassName(), waited, p ? p->unsigned32BitValue() : 0u, u ? u->unsigned32BitValue() : 0u,
	    kept ? "from the personality" : "set after the start");
	OSSafeReleaseNULL(page);
	OSSafeReleaseNULL(usage);
}

// The transport's sink, on its worker.
void
crownSink(void *, int32_t steps)
{
	IOLockLock(gLock);
	const bool waiting = oneios_crown_push(&gQueue, steps);
	IOLockUnlock(gLock);
	if (waiting) {
		IOLockWakeup(gLock, &gQueue, true);
	}
}

void
crownThread(void *parameter, wait_result_t)
{
	IOService *resource = static_cast<IOService *>(parameter);
	// Published at the start: SurfBoard's observer takes the service whenever it comes, and the first turn is not lost.
	OneiOSCrown *device = new OneiOSCrown;
	if (!device || !device->init() || !device->attach(resource) || !device->start(resource)) {
		IOLog("oneios-hid: crown: the device could not be made or started\n");
		return;
	}
	IOLog("oneios-hid: crown: HID device started under %s\n", resource->getName());
	crownDescribe(device);

	uint64_t sent = 0, drains = 0;
	int64_t steps = 0;
	for (;;) {
		uint8_t report[ONEIOS_CROWN_REPORT];
		IOLockLock(gLock);
		while (!oneios_crown_pop(&gQueue, report)) {
			IOLockSleep(gLock, &gQueue, THREAD_UNINT);
		}
		const bool last = !gQueue.pending;
		IOLockUnlock(gLock);
		IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
		const IOReturn result = buffer ? device->handleReport(buffer) : kIOReturnNoMemory;
		OSSafeReleaseNULL(buffer);
		sent++;
		steps += static_cast<int8_t>(report[0]);
		// The first turns and then every 512th: what the event service's clients queued shows that the events went out.
		if (gLog && last && (++drains <= 8 || !(drains % 512))) {
			IOSleep(50);
			unsigned long long queued = 0;
			const unsigned clients = crownClients(device, &queued);
			IOLog("oneios-hid: crown: %llu HID reports, %lld steps in all, this one %d (result 0x%x), %llu HID events queued for "
			    "%u client(s)\n", sent, steps, static_cast<int8_t>(report[0]), result, queued, clients);
		}
	}
}

} // namespace

// Whether the guest gets a crown (OneiOSCrown.inc), read once, before the classes register.
unsigned
oneios_crown_select(void)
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
	const bool given = PE_parse_boot_argn("asoft-crown", &value, sizeof(value));
	gOn = oneios_crown_wanted(given, value, visionos);
	IOLog("oneios-hid: crown: %s (%s; %s)\n", gOn ? "on" : "off", given ? "asoft-crown" : "default",
	    visionos ? "visionOS" : "not visionOS");
	return gOn;
}

void
oneios_crown_start(IOService *resource, uint32_t log)
{
	if (!gOn) {
		return;
	}
	gLog = log;
	gLock = IOLockAlloc();
	if (!gLock) {
		return;
	}
	resource->retain();
	thread_t thread;
	if (kernel_thread_start(crownThread, resource, &thread) != KERN_SUCCESS) {
		resource->release();
		return;
	}
	thread_deallocate(thread);
	oneios_crown_set_sink(crownSink, nullptr);
}
