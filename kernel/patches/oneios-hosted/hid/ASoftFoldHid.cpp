// SPDX-License-Identifier: MIT
// ASoftware, hosted kernel: a foldable guest's second touch screen and its hinge (iPhone Duo, iOS 27.3).
//
// xnuhost with product-displays=both puts a second virtio-input device in the device tree, /arm-io/asoft-inner-input-0: the inner
// panel's fingers, and the hinge's angle as EV_ABS / ABS_MISC in hundredths of a degree (0 closed, 18000 flat). Nothing here
// runs without that node.
//
// The touch screen: build-oneios-hid compiles the staged DroidVMVirtioInput.c and NativeHidInput.cpp a second time under names of
// their own (ASoftInnerNames.h; the class is ASoftInnerTouch), so that the cover's fingers, their timer and their edge state stay
// apart from the inner panel's. This file has what OneiOSHidInput.cpp has for the first pair: the finger set and the checkpoint.
// backboardd gives a digitizer to the display its event service names in displayUUID (a CADisplay's uniqueId, which is the
// framebuffer's IOMFBUUID); a service without one is the main display's.
//
// The hinge: locationd (CoreMotion's relay, 24C69) publishes the virtual hinge and magic-pose services (0xFF0C / 0x21 and 0x22)
// itself when MobileGestalt says the device is virtual, and takes the angle from a HID service of usage page 0xFF61, usage 0x5B
// whose vendor event is a serialized dictionary: source "hinge-slider-control", type "range", value in whole degrees. ASoftHinge
// is that service. It lets every step glide over 0.3 s, so a step per app message is enough.
#include "OriginalHidDeviceABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSString.h>

extern "C" {
// The inner panel's finger set (DroidVMVirtioInput.c's second copy writes it, ASoftInnerTouch reads it) and its counters.
volatile uint32_t asoft_inner_touch_seq, asoft_inner_touch_count, asoft_inner_touch_hid_reports;
volatile int asoft_inner_touch_xs[12], asoft_inner_touch_ys[12], asoft_inner_touch_ids[12];
volatile int32_t asoft_inner_touch_last[4];
// 1 when the touch screen's event service carries its display (ASoftInnerTouch's tick looks every 50 ms until then).
volatile uint32_t asoft_inner_touch_ready;
extern volatile uint32_t asoft_inner_input_found, asoft_inner_input_started;
extern volatile uint64_t asoft_inner_input_events, asoft_inner_input_frames;
void asoft_inner_input_start(void);
IOService *asoft_inner_touch_allocate(void);

void asoft_inner_hid_observed(unsigned event, int result);
void asoft_inner_hid_checkpoint(IOService *device);
void asoft_fold_angle(int32_t centidegrees);
bool asoft_fold_present(void);
void asoft_fold_hid_start(IOService *resource);
}

static volatile uint32_t innerReports;
static volatile int innerResult;

void
asoft_inner_hid_observed(unsigned event, int result)
{
	if (event == 6) {
		innerReports = innerReports + 1;
		innerResult = result;
	}
}

bool
asoft_fold_present(void)
{
	IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/asoft-inner-input-0", gIODTPlane);
	const bool present = node != nullptr;
	OSSafeReleaseNULL(node);
	return present;
}

// The IOHIDEventDriver below a device, if one has attached (not retained: it stays for the run).
static IORegistryEntry *
eventDriver(IORegistryEntry *parent, unsigned depth)
{
	OSIterator *it = depth ? parent->getChildIterator(gIOServicePlane) : nullptr;
	IORegistryEntry *found = nullptr;
	while (OSObject *child = it && !found ? it->getNextObject() : nullptr) {
		IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
		if (entry) {
			found = entry->metaCast("IOHIDEventDriver") ? entry : eventDriver(entry, depth - 1);
		}
	}
	OSSafeReleaseNULL(it);
	return found;
}

static unsigned
clientsOf(IORegistryEntry *driver)
{
	unsigned count = 0;
	OSIterator *it = driver->getChildIterator(gIOServicePlane);
	while (OSObject *child = it ? it->getNextObject() : nullptr) {
		count += child->metaCast("IOUserClient") != nullptr;
	}
	OSSafeReleaseNULL(it);
	return count;
}

// The inner display's id as OneiOSDisplay.cpp gives it to the framebuffer: /product/display1's framebuffer-identifier.
static void
innerDisplayId(char id[40])
{
	strlcpy(id, "BF0DC480-5EE2-4EC1-B02B-C75E94759832", 40);
	IORegistryEntry *product = IORegistryEntry::fromPath("/product/display1", gIODTPlane);
	OSData *data = product ? OSDynamicCast(OSData, product->getProperty("framebuffer-identifier")) : nullptr;
	if (data && data->getLength() >= 36 && data->getLength() <= 37) {
		memcpy(id, data->getBytesNoCopy(), 36);
	}
	OSSafeReleaseNULL(product);
}

// Called by ASoftInnerTouch's tick on its work loop: what native_hid_live_checkpoint does for the cover's touch screen, and the display.
void
asoft_inner_hid_checkpoint(IOService *device)
{
	static IORegistryEntry *seen;
	static unsigned clients;
	static uint32_t said;
	IORegistryEntry *driver = eventDriver(device, 4);
	if (!driver) {
		return;
	}
	if (driver != seen) {
		seen = driver;
		char id[40];
		innerDisplayId(id);
		IORegistryEntry *entries[] = {driver, driver->getParentEntry(gIOServicePlane)};
		for (IORegistryEntry *entry : entries) {
			if (!entry) {
				continue;
			}
			entry->setProperty("displayUUID", id);
			entry->setProperty("Built-In", kOSBooleanTrue);
			entry->setProperty("DisplayIntegrated", kOSBooleanTrue);
			entry->setProperty("PrimaryUsagePage", (unsigned long long)0x0d, 32);
			entry->setProperty("PrimaryUsage", (unsigned long long)4, 32);
		}
		asoft_inner_touch_ready = 1;
		IOLog("asoft-fold: inner touch screen: event driver %s attached, displayUUID %s published\n", driver->getMetaClass()->getClassName(), id);
	}
	const unsigned now = clientsOf(driver);
	if (now != clients) {
		clients = now;
		IOLog("asoft-fold: inner touch screen: %u user client(s) on the event service\n", now);
	}
	const uint32_t reports = innerReports;
	if (reports != said) {
		said = reports;
		IOLog("asoft-fold: inner touch screen: %llu virtio-input events, %llu frames, %u HID reports (last result 0x%x)\n",
		    asoft_inner_input_events, asoft_inner_input_frames, reports, innerResult);
	}
}

// ---- the hinge ----

enum { kHingeReport = 256 };   // locationd takes vendor events of 1 to 256 bytes; the rest of the report is zero
// The dictionary as the serializer writes it: locationd reads it with IOCFUnserializeWithSize.
static const char hingeFormat[] = "<dict><key>source</key><string>hinge-slider-control</string><key>type</key><string>range</string>"
    "<key>value</key><integer size=\"32\">%u</integer></dict>";
static_assert(sizeof(hingeFormat) + 8 < kHingeReport, "the dictionary fits the report");
static const unsigned char hingeDescriptor[] = {
	0x06, 0x61, 0xff, 0x09, 0x5b, 0xa1, 0x01,             // usage page 0xFF61, usage 0x5B, application collection
	0x06, 0x00, 0xff, 0x09, 0x23, 0xa1, 0x00,             //  page 0xFF00, usage 0x23 (a vendor message), physical collection
	0x06, 0x61, 0xff, 0x09, 0x5b, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75, 0x08, 0x96, kHingeReport & 0xff, kHingeReport >> 8,
	0x82, 0x02, 0x01,                                      //   that many bytes of page 0xFF61, usage 0x5B, as one buffer
	0xc0, 0xc0
};

class ASoftHinge : public IOHIDDevice {
	OSDeclareDefaultStructors(ASoftHinge)
	IOWorkLoop *fLoop = nullptr;
	IOTimerEventSource *fTimer = nullptr;
	volatile int32_t fAngle = 0;                           // hundredths of a degree
	uint32_t fSent = 0, fTicks = 0;
	unsigned fClients = 0;
	bool fDriver = false;

	static IOReturn sendAction(OSObject *owner, void *, void *, void *, void *)
	{
		ASoftHinge *self = OSDynamicCast(ASoftHinge, owner);
		return self ? self->send() : kIOReturnBadArgument;
	}
	IOReturn send()
	{
		char report[kHingeReport] = {};
		const unsigned degrees = ((unsigned)fAngle + 50) / 100;
		snprintf(report, sizeof(report), hingeFormat, degrees);
		IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
		const IOReturn result = buffer ? handleReport(buffer, kIOHIDReportTypeInput, 0) : kIOReturnNoMemory;
		OSSafeReleaseNULL(buffer);
		fSent++;
		if (fSent <= 4 || (fSent & 63) == 0 || result != kIOReturnSuccess) {
			IOLog("asoft-fold: hinge: %u degrees, report %u (result 0x%x, %u client(s))\n", degrees, fSent, result, fClients);
		}
		return result;
	}
	// locationd says nothing when it takes the service, and a report before that is lost: the angle goes out again every 5 s, for
	// ever while the device is open and for the first ten minutes while it is closed (closed is what iOS starts from).
	static void tick(OSObject *owner, IOTimerEventSource *timer)
	{
		ASoftHinge *self = OSDynamicCast(ASoftHinge, owner);
		if (!self) {
			return;
		}
		self->fTicks++;
		IORegistryEntry *driver = eventDriver(self, 4);
		if (driver && !self->fDriver) {
			self->fDriver = true;
			IOLog("asoft-fold: hinge: event driver %s attached\n", driver->getMetaClass()->getClassName());
		}
		const unsigned clients = driver ? clientsOf(driver) : 0;
		if (clients != self->fClients) {
			self->fClients = clients;
			IOLog("asoft-fold: hinge: %u user client(s) on the event service\n", clients);
		}
		if (clients && self->fTicks % 5 == 0 && (self->fAngle || self->fTicks < 600)) {
			self->send();
		}
		timer->setTimeoutMS(1000);
	}
public:
	void angle(int32_t centidegrees)
	{
		fAngle = centidegrees < 0 ? 0 : centidegrees > 18000 ? 18000 : centidegrees;
		if (fLoop) {
			(void)fLoop->runAction(&ASoftHinge::sendAction, this);
		}
	}
	IOWorkLoop *getWorkLoop() const override { return fLoop; }
	OSString *newTransportString() const override { return OSString::withCString("Virtual"); }
	OSString *newProductString() const override { return OSString::withCString("ASoft hinge"); }
	IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override
	{
		if (!out) {
			return kIOReturnBadArgument;
		}
		*out = IOBufferMemoryDescriptor::withBytes(hingeDescriptor, sizeof(hingeDescriptor), kIODirectionNone);
		return *out ? kIOReturnSuccess : kIOReturnNoMemory;
	}
	bool start(IOService *provider) override
	{
		fLoop = IOWorkLoop::workLoop();
		if (!fLoop || !IOHIDDevice::start(provider)) {
			return false;
		}
		fTimer = IOTimerEventSource::timerEventSource(this, tick);
		if (!fTimer || fLoop->addEventSource(fTimer) != kIOReturnSuccess) {
			OSSafeReleaseNULL(fTimer);
			IOHIDDevice::stop(provider);
			return false;
		}
		fTimer->setTimeoutMS(1000);
		return true;
	}
	void stop(IOService *provider) override
	{
		if (fTimer) {
			fTimer->cancelTimeout();
			fLoop->removeEventSource(fTimer);
			OSSafeReleaseNULL(fTimer);
		}
		IOHIDDevice::stop(provider);
	}
	void free() override
	{
		OSSafeReleaseNULL(fLoop);
		IOHIDDevice::free();
	}
};
OSDefineMetaClassAndStructors(ASoftHinge, IOHIDDevice)

static ASoftHinge *hinge;

// From the inner device's input thread (the staged DroidVMVirtioInput.c), for each EV_ABS / ABS_MISC.
void
asoft_fold_angle(int32_t centidegrees)
{
	static bool said;
	if (!said) {
		said = true;
		IOLog("asoft-fold: the host's first angle: %d.%02d degrees\n", centidegrees / 100, centidegrees % 100);
	}
	if (hinge) {
		hinge->angle(centidegrees);
	}
}

static bool
startDevice(IOService *device, IOService *provider, const char *what)
{
	if (!device || !device->init() || !device->attach(provider)) {
		OSSafeReleaseNULL(device);
		IOLog("asoft-fold: %s: the HID device could not be made\n", what);
		return false;
	}
	if (!device->start(provider)) {
		device->detach(provider);
		device->release();
		IOLog("asoft-fold: %s: the HID device did not start\n", what);
		return false;
	}
	IOLog("asoft-fold: %s: HID device started under %s\n", what, provider->getName());
	return true;                                           // kept for the run
}

// From oneios_hid_thread, once IOHIDResource is there and only when asoft_fold_present().
void
asoft_fold_hid_start(IOService *resource)
{
	// The hinge before the transport: the host's start angle is the first event in its queue.
	ASoftHinge *device = new ASoftHinge;
	if (startDevice(device, resource, "hinge")) {
		hinge = device;
	}
	asoft_inner_input_start();
	IOLog("asoft-fold: inner virtio-input: %u device(s) in the device tree, %u started\n", asoft_inner_input_found, asoft_inner_input_started);
	(void)startDevice(asoft_inner_touch_allocate(), resource, "inner touch screen");
}
