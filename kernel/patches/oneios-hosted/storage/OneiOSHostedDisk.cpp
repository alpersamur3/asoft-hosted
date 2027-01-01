// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// OneiOSHostedDisk: every disk xnuhost serves to the hosted kernel (runtime/xnuhost/src/virtio_blk.c: virtio-blk
// on a virtio-mmio window), as one IOBlockStorageDevice class. The read-only images of the set (os.img,
// systemos.img, app.img), the Data seed (a tar on a raw disk) and the writable Data store.
//
// After UniXNU's NativeVirtioBlock (https://github.com/UniXNU/VirtioMmioBlock 4e1013e, BSD-2-Clause-Patent):
// the register sequence and the polled split queue are its own. What differs:
//   - The registers are reached through xnuhost's mmio_read/mmio_write host calls (oneios_hosted_mmio_*,
//     osfmk/arm64/hosted/hosted_blk.c), not through a mapping: a mapped device page of a hosted kernel is a
//     fault per access. xnuhost serves a queue inside the notify call, so a request is done when it returns;
//     except a flush, when the host offers featureLateFlush (after OneiOS upstream): a thread of the host's runs the
//     fdatasync(2) and completes the request later, and transfer() waits for it asleep, not on the vCPU.
//   - Late I/O, when the host offers featureLateIo: any request may be completed later (a thread of the host's waits
//     for the phone's storage, not the vCPU). transfer() then sleeps until the window's interrupt (ArmCpu's SPI, the
//     node's "droidvm,intid"); a request the host answered inside the notify call raises none and costs what it did.
//     The disks start before ArmCpu has the GIC ready, so the interrupt is attached at the first request that has to
//     wait after that; until then it polls (300 us), then sleeps a millisecond at a time. Boot argument
//     asoft-disk-late-io=0 leaves the feature untaken.
//   - Writes and flush, for a disk the device does not offer as read-only.
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) /* united: iOS only */
//   - Unmap, for a writable disk whose device offers VIRTIO_BLK_F_DISCARD (xnuhost's Data store): the storage stack
//     sees the "Unmap" feature, the file system's freed extents arrive in doUnmap and go to the device as discard
//     ranges, and xnuhost gives their blocks back to the host (a hole in data.img). Boot argument
//     asoft-disk-unmap=0 leaves the feature untaken, as before this existed.
#endif /* united */
//   - Verified root: xnuhost checks every chunk of a read-only image against the image set's hash lists before
//     the guest sees it (runtime/xnuhost/src/imageset.c) and says so in the disk's device tree node
//     ("oneios,verified" = the SHA-256 of the hash list). That property is this disk's policy: no signed block
//     hashes are checked a second time here. xnuhost holds the kernel's memory, so it is the root of trust.
//   - Which disk is which comes from the node too: "oneios,role" (os, systemos, app, data, seed) and
//     "oneios,volume-uuid" (the APFS volume to mount from an image).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
#include <IOKit/IODeviceTreeSupport.h>
#endif /* united */
#include <IOKit/IOLib.h>
#include <IOKit/IOBSD.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
#include <libkern/c++/OSArray.h>
#else /* united: iOS */
#include <IOKit/storage/IOStorage.h>
#include <libkern/c++/OSBoolean.h>
#include <pexpert/pexpert.h>
#endif /* united */
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/crypto/sha2.h>
#include <kern/clock.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#endif /* united */
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <sys/types.h>
#include <sys/param.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */

// IOStorageFamily's headers choose IOBlockStorageDevice's vtable by TARGET_OS_OSX; the original family of the kernel
// collection is the macOS one exactly when the kernel serves macOS (XNU_TARGET_OS_OSX). A mismatch shifts every
// method after doGetFormatCapacities: the collection's driver would call the wrong ones (kernel gen storage sets it).
#if (defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) != (TARGET_OS_OSX != 0)
#error "OneiOSHostedDisk: TARGET_OS_OSX must follow XNU_TARGET_OS_OSX (IOStorageFamily's macOS class layout)"
#endif
#endif /* united */

extern "C" {
uint32_t oneios_hosted_mmio_read32(uint64_t physical);
void oneios_hosted_mmio_write32(uint64_t physical, uint32_t value);
// ArmCpu (the GIC): a handler for one SPI, run in the primary interrupt context before the EOI; 0 when attached.
int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);

int native_verified_block_root_authorized(dev_t device);
int native_verified_block_manifest_sha384(dev_t device, const char *uuid, uint8_t digest[48]);
int native_verified_block_volume_device(const char *uuid, dev_t *device, char *path, size_t size);
int oneios_hosted_volume_uuid(const char *role, char uuid[37]);
int oneios_hosted_disk_device(const char *role, dev_t *device, char *name, size_t size, uint64_t *bytes, char sha256[65]);
int oneios_hosted_data_volume(dev_t *device, char *path, size_t size);
int oneios_hosted_disk_zero(const char *role, uint64_t bytes);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
int asoft_hosted_disk_retire(const char *role);
#endif /* united */

volatile uint32_t oneios_hosted_disks = 0;
volatile uint32_t oneios_hosted_disk_failures = 0;
volatile uint64_t oneios_hosted_disk_requests = 0;
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) /* united: iOS only */
volatile uint64_t oneios_hosted_disk_unmaps = 0;            // discard requests the device took
volatile uint64_t oneios_hosted_disk_unmapped_sectors = 0;
#endif /* united */
}

// VirtIO 1.2 MMIO, modern split queue. All numbers here are protocol offsets.
namespace {
constexpr unsigned queueSize = 8;
constexpr unsigned transferSize = 1U << 20;
constexpr unsigned maxDisks = 16;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
enum : uint32_t { opRead = 0, opWrite = 1, opFlush = 4 };
enum : uint32_t { featureReadOnly = 1U << 5, featureFlush = 1U << 9 };
constexpr unsigned lateGuardMs = 10, lateFlushWaitMs = 60000;    // of the late requests, which macOS does not take yet (lateIo stays false)
#else /* united: iOS */
enum : uint32_t { opRead = 0, opWrite = 1, opFlush = 4, opDiscard = 11 };
enum : uint32_t { featureReadOnly = 1U << 5, featureFlush = 1U << 9, featureDiscard = 1U << 13,
                  featureLateFlush = 1U << 23,            // ours, unused by virtio-blk: a flush is completed later
                  featureLateIo = 1U << 22 };             // ours: any request may be, with the interrupt
constexpr unsigned lateGuardMs = 10;                      // a sleeping transfer looks anyway after this long
constexpr unsigned lateFlushWaitMs = 60000;               // a late request that takes longer resets the disk
// The device's configuration space (VirtIO 1.2, 5.2.4), from register 0x100.
enum : unsigned { configMaxDiscardSectors = 0x100 + 36, configMaxDiscardRanges = 0x100 + 40 };
constexpr uint32_t maxRangesPerRequest = 64;
#endif /* united */
struct Descriptor { uint64_t address; uint32_t length; uint16_t flags; uint16_t next; };
struct Request { uint32_t operation; uint32_t reserved; uint64_t sector; };
struct Used { uint32_t id; uint32_t length; };
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
static_assert(sizeof(Descriptor) == 16 && sizeof(Request) == 16 && sizeof(Used) == 8, "VirtIO wire layout");
#else /* united: iOS */
struct DiscardRange { uint64_t sector; uint32_t sectors; uint32_t flags; };
static_assert(sizeof(Descriptor) == 16 && sizeof(Request) == 16 && sizeof(Used) == 8 && sizeof(DiscardRange) == 16,
              "VirtIO wire layout");
#endif /* united */
inline void dmaBarrier() { __asm__ volatile("dmb osh" ::: "memory"); }
const char apfsVolumeContent[] = "41504653-0000-11AA-AA11-00306543ECAC";
// What a disk's interrupt handler works on: never freed, so a disk that goes leaves nothing dangling.
struct Line { uint64_t registers; uint64_t fired; };
Line lines[maxDisks];
unsigned linesTaken = 0;
// The window's interrupt, in the primary interrupt context. The line is level, so it is acknowledged here.
void diskInterrupt(void *context)
{
  Line *line = static_cast<Line *>(context);
  uint32_t status = oneios_hosted_mmio_read32(line->registers + 0x60) & 3;
  if (status) oneios_hosted_mmio_write32(line->registers + 0x64, status);
  __atomic_fetch_add(&line->fired, 1, __ATOMIC_SEQ_CST);
  thread_wakeup_prim(reinterpret_cast<event_t>(line), FALSE, THREAD_AWAKENED);
}
}

class OneiOSHostedDisk : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(OneiOSHostedDisk)
  IOBufferMemoryDescriptor *queueMemory = nullptr;
  IOBufferMemoryDescriptor *transferMemory = nullptr;
  IOLock *gate = nullptr;
  uint64_t registers = 0;            // the window's physical address
  uint64_t queuePhysical = 0;
  uint64_t transferPhysical = 0;
  uint64_t capacity = 0;             // sectors
  uint16_t availableIndex = 0;
  uint16_t usedIndex = 0;
  bool online = false;
  bool writable = false;
  bool flushes = false;
  bool lateFlush = false;            // featureLateFlush taken
  bool lateIo = false;               // featureLateIo taken
  Line *line = nullptr;              // the window's interrupt, attached
  Line *lineSlot = nullptr;          // what it will be attached with, and its number
  uint32_t intid = 0;
  uint64_t lateWaits = 0, lateNanos = 0, lateLongest = 0;   // requests that were slept for (under the gate)
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) /* united: iOS only */
  bool unmaps = false;               // the device takes discards and the boot arguments do not turn them off
  uint32_t discardMaxSectors = 0;    // the longest range the device takes
  uint32_t discardMaxRanges = 0;     // ranges in one request (the device's limit, at most maxRangesPerRequest)
#endif /* united */
  bool verified = false;
  uint8_t verifiedDigest[32] = {};
  char role[16] = {};
  char volumeUUID[37] = {};
  char seedSHA256[65] = {};
  uint64_t contentBytes = 0;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
  // Completions that wait for a thread call (complete(), below): a list in arrival order.
  struct Deferred {
    Deferred *next;
    IOStorageCompletion completion;
    IOReturn result;
    uint64_t actual;
  };
  static constexpr vm_offset_t deferBelow = 10 * 1024;
  thread_call_t completer = nullptr;
  IOLock *deferredLock = nullptr;
  Deferred *deferredHead = nullptr;
  Deferred **deferredTail = &deferredHead;
  bool toldDeferred = false;
  static void runDeferred(thread_call_param_t disk, thread_call_param_t);
  void complete(IOStorageCompletion *completion, IOReturn result, uint64_t actual);
#endif /* united */
  uint32_t read32(unsigned offset) const { return oneios_hosted_mmio_read32(registers + offset); }
  void write32(unsigned offset, uint32_t value) { oneios_hosted_mmio_write32(registers + offset, value); }
  void writeAddress(unsigned offset, uint64_t value) {
    write32(offset, static_cast<uint32_t>(value));
    write32(offset + 4, static_cast<uint32_t>(value >> 32));
  }
  bool reset();
  bool configureQueue(IOService *provider);
  void prepareLine(IOService *provider);
  void attachLine();
  void sleptFor(uint64_t since);
  void identity(IOService *provider);
  IOReturn transfer(uint32_t operation, uint64_t sector, uint32_t bytes);
public:
  static OneiOSHostedDisk *disks[maxDisks];
  static OneiOSHostedDisk *withRole(const char *wanted);
  static OneiOSHostedDisk *ofMedia(IOService *media, unsigned *depth = nullptr);
  bool isVerified() const { return online && verified && !writable; }
  const uint8_t *digest() const { return verifiedDigest; }
  const char *diskRole() const { return role; }
  const char *diskVolumeUUID() const { return volumeUUID; }
  const char *diskSeedSHA256() const { return seedSHA256; }
  uint64_t diskBytes() const { return contentBytes ? contentBytes : capacity * 512; }
  IOReturn zero(uint64_t bytes);

  IOService *probe(IOService *, SInt32 *) override;
  bool start(IOService *) override;
  void stop(IOService *) override;
  void free() override;
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("OneiOS"); }
  char *getProductString() override { return const_cast<char *>("xnuhost disk"); }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return role; }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = !writable; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override;
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) /* united: iOS only */
  IOReturn doUnmap(IOBlockStorageDeviceExtent *, UInt32, IOStorageUnmapOptions) override;
#endif /* united */
  IOReturn getWriteCacheState(bool *value) override { *value = writable && flushes; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors(OneiOSHostedDisk, IOBlockStorageDevice)
OneiOSHostedDisk *OneiOSHostedDisk::disks[maxDisks];

static bool compatibleWith(IOService *provider, const char *name)
{
  OSData *compatible = OSDynamicCast(OSData, provider->getProperty("compatible"));
  size_t length = strlen(name) + 1;
  return compatible && compatible->getLength() == length && !memcmp(compatible->getBytesNoCopy(), name, length);
}

IOService *OneiOSHostedDisk::probe(IOService *provider, SInt32 *score)
{
  // The read-only disks and the Data store, as runtime/loader/src/machine.c names them.
  if (!compatibleWith(provider, "virtio,mmio") && !compatibleWith(provider, "droidvm,data-store")) return nullptr;
  return IOBlockStorageDevice::probe(provider, score);
}

bool OneiOSHostedDisk::reset()
{
  if (!registers) return true;
  online = false;
  write32(0x70, 0);
  return read32(0x70) == 0;
}

void OneiOSHostedDisk::prepareLine(IOService *provider)
{
  OSData *data = OSDynamicCast(OSData, provider->getProperty("droidvm,intid"));
  if (lineSlot || !data || data->getLength() != sizeof(uint32_t)) return;
  memcpy(&intid, data->getBytesNoCopy(), sizeof(intid));
  unsigned slot = __atomic_fetch_add(&linesTaken, 1, __ATOMIC_RELAXED);
  if (slot >= maxDisks) return;
  lines[slot].registers = registers;
  lineSlot = &lines[slot];
}

// Under the gate. It fails, at no cost, while ArmCpu's distributor is not set up.
void OneiOSHostedDisk::attachLine()
{
  if (line || !lineSlot) return;
  if (armcpu_spi_attach(intid, false, diskInterrupt, lineSlot, nullptr, nullptr) == 0) {
    line = lineSlot;
    printf("OneiOSHostedDisk: %s: late I/O waits for interrupt %u now\n", role[0] ? role : "none", intid);
  }
}

bool OneiOSHostedDisk::configureQueue(IOService *provider)
{
  if (!reset()) return false;
  write32(0x70, 1);
  write32(0x70, 3);
  write32(0x14, 0);
  uint32_t lowFeatures = read32(0x10);
  write32(0x14, 1);
  uint32_t highFeatures = read32(0x10);
  if (!(highFeatures & 1)) return false;                    // VIRTIO_F_VERSION_1
  writable = !(lowFeatures & featureReadOnly);
  flushes = (lowFeatures & featureFlush) != 0;
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) /* united: iOS only */
  lateFlush = writable && flushes && (lowFeatures & featureLateFlush) != 0;
  // Discards are taken only for a disk that can be written, and not when the boot arguments say asoft-disk-unmap=0.
  uint32_t late = 1;
  PE_parse_boot_argn("asoft-disk-late-io", &late, sizeof(late));
  if (late && (lowFeatures & featureLateIo)) prepareLine(provider);
  lateIo = late && (lowFeatures & featureLateIo) && lineSlot;
  uint32_t wanted = 1;
  PE_parse_boot_argn("asoft-disk-unmap", &wanted, sizeof(wanted));
  const bool discards = writable && wanted && (lowFeatures & featureDiscard);
#endif /* united */
  write32(0x24, 0);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
  write32(0x20, lowFeatures & (featureReadOnly | featureFlush));
#else /* united: iOS */
  write32(0x20, lowFeatures & (featureReadOnly | featureFlush | (discards ? featureDiscard : 0) |
                                (lateFlush ? featureLateFlush : 0) | (lateIo ? featureLateIo : 0)));
#endif /* united */
  write32(0x24, 1);
  write32(0x20, 1);
  write32(0x70, 11);
  if (!(read32(0x70) & 8)) return false;
  write32(0x30, 0);
  if (read32(0x44) || read32(0x34) < queueSize) return false;
  queueMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous), 4096, 4096);
  transferMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous), transferSize, 4096);
  if (!queueMemory || !transferMemory) return false;
  IOByteCount queueLength = 0, transferLength = 0;
  queuePhysical = queueMemory->getPhysicalSegment(0, &queueLength);
  transferPhysical = transferMemory->getPhysicalSegment(0, &transferLength);
  if (!queuePhysical || !transferPhysical || queueLength < 4096 || transferLength < transferSize) return false;
  bzero(queueMemory->getBytesNoCopy(), 4096);
  // No used-buffer interrupts: the host serves the queue inside the notify call. With late I/O it raises one for what it
  // completes later, whatever this flag says, and none for the rest.
  *reinterpret_cast<volatile uint16_t *>(static_cast<unsigned char *>(queueMemory->getBytesNoCopy()) + 128) = 1;
  availableIndex = usedIndex = 0;
  dmaBarrier();
  write32(0x38, queueSize);
  writeAddress(0x80, queuePhysical);
  writeAddress(0x90, queuePhysical + 128);
  writeAddress(0xa0, queuePhysical + 256);
  write32(0x44, 1);
  bool stable = false;
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    uint32_t generation = read32(0xfc);
    uint64_t low = read32(0x100), high = read32(0x104);
    if (generation == read32(0xfc)) {
      capacity = low | (high << 32);
      stable = true;
      break;
    }
  }
  if (!stable || !capacity || capacity > UINT64_MAX / 512) return false;
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) /* united: iOS only */
  if (discards) {
    discardMaxSectors = read32(configMaxDiscardSectors);
    discardMaxRanges = read32(configMaxDiscardRanges);
    if (discardMaxRanges > maxRangesPerRequest) discardMaxRanges = maxRangesPerRequest;
    unmaps = discardMaxSectors && discardMaxRanges;
  }
#endif /* united */
  write32(0x70, 15);
  online = (read32(0x70) & 15) == 15;
  return online;
}

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
// One request: header, the transfer buffer (not for a flush), status. Called with the gate held.
#else /* united: iOS */
// One request: header, the transfer buffer (not for a flush), status. Called with the gate held. A discard's
// buffer holds its ranges (bytes of DiscardRange, which the caller checked) and its header names no sector.
#endif /* united */
IOReturn OneiOSHostedDisk::transfer(uint32_t operation, uint64_t sector, uint32_t bytes)
{
  if (!online) return kIOReturnNotReady;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
  if (operation != opFlush && (!bytes || bytes > transferSize || (bytes & 511) || sector >= capacity ||
#else /* united: iOS */
  if (operation == opDiscard) {
    if (!unmaps || sector || !bytes || bytes > transferSize || bytes % sizeof(DiscardRange)) return kIOReturnBadArgument;
  } else if (operation != opFlush && (!bytes || bytes > transferSize || (bytes & 511) || sector >= capacity ||
#endif /* united */
      bytes / 512 > capacity - sector)) return kIOReturnBadArgument;
  auto *queue = static_cast<unsigned char *>(queueMemory->getBytesNoCopy());
  auto *descriptors = reinterpret_cast<Descriptor *>(queue);
  auto *request = reinterpret_cast<Request *>(queue + 512);
  volatile uint8_t *status = queue + 528;
  *request = {operation, 0, operation == opFlush ? 0 : sector};
  *status = 0xff;
  if (operation == opFlush) {
    descriptors[0] = {queuePhysical + 512, sizeof(Request), 1, 1};
    descriptors[1] = {queuePhysical + 528, 1, 2, 0};
  } else {
    descriptors[0] = {queuePhysical + 512, sizeof(Request), 1, 1};
    descriptors[1] = {transferPhysical, bytes, static_cast<uint16_t>(operation == opRead ? 3 : 1), 2};
    descriptors[2] = {queuePhysical + 528, 1, 2, 0};
  }
  auto *available = reinterpret_cast<volatile uint16_t *>(queue + 128);
  available[2 + availableIndex % queueSize] = 0;
  dmaBarrier();
  ++availableIndex;
  available[1] = availableIndex;
  dmaBarrier();
  write32(0x50, 0);
  auto *used = reinterpret_cast<volatile uint16_t *>(queue + 256);
  uint64_t deadline;
  const bool late = lateIo || (operation == opFlush && lateFlush);
  clock_interval_to_deadline(late ? lateFlushWaitMs : 5000, kMillisecondScale, &deadline);
  uint64_t slept = 0;                        // when the first sleep began
  while (used[1] == usedIndex) {             // a device model that answers later than its notify
    if (mach_absolute_time() >= deadline) {
      reset();
      __atomic_fetch_add(&oneios_hosted_disk_failures, 1, __ATOMIC_RELAXED);
      return kIOReturnTimeout;
    }
    dmaBarrier();
    if (lateIo) {
      if (!slept) {
        slept = mach_absolute_time();
        attachLine();
      }
      if (!line) {                           // early in the boot
        uint64_t spin;
        nanoseconds_to_absolutetime(300 * 1000, &spin);
        if (mach_absolute_time() - slept < spin) IODelay(2);
        else IOSleep(1);
        continue;
      }
      // Asleep until the interrupt: the vCPU runs other threads.
      const uint64_t seen = __atomic_load_n(&line->fired, __ATOMIC_SEQ_CST);
      uint64_t guard;
      clock_interval_to_deadline(lateGuardMs, kMillisecondScale, &guard);
      assert_wait_deadline(reinterpret_cast<event_t>(line), THREAD_UNINT, guard);
      dmaBarrier();
      if (used[1] != usedIndex || __atomic_load_n(&line->fired, __ATOMIC_SEQ_CST) != seen) clear_wait(current_thread(), THREAD_AWAKENED);
      else (void)thread_block(THREAD_CONTINUE_NULL);
    } else if (late) IOSleep(1);             // the vCPU runs other threads while the phone writes the store out
    else IODelay(10);
  }
  dmaBarrier();
  if (slept) sleptFor(slept);
  auto *element = reinterpret_cast<volatile Used *>(queue + 260) + usedIndex % queueSize;
  bool valid = used[1] == static_cast<uint16_t>(usedIndex + 1) && element->id == 0 && *status == 0 &&
               (operation != opRead || element->length >= bytes + 1);
  ++usedIndex;
  if (!line) {                               // with the interrupt attached its handler acknowledges
    uint32_t interrupts = read32(0x60) & 3;
    if (interrupts) write32(0x64, interrupts);
  }
  if (!valid) {
    // A read the host refuses is a chunk that failed its hash: the disk stays up, the read fails.
    __atomic_fetch_add(&oneios_hosted_disk_failures, 1, __ATOMIC_RELAXED);
    return kIOReturnIOError;
  }
  __atomic_fetch_add(&oneios_hosted_disk_requests, 1, __ATOMIC_RELAXED);
  return kIOReturnSuccess;
}

// What the sleeps cost, in the log at a few counts.
void OneiOSHostedDisk::sleptFor(uint64_t since)
{
  uint64_t nanos = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - since, &nanos);
  lateNanos += nanos;
  if (nanos > lateLongest) lateLongest = nanos;
  ++lateWaits;
  if (lateWaits == 1 || lateWaits == 100 || lateWaits == 1000 || (lateWaits % 10000) == 0) {
    printf("OneiOSHostedDisk: %s: %llu requests answered later, %llu us asleep on average, the longest %llu ms\n",
           role[0] ? role : "none", lateWaits, lateNanos / lateWaits / 1000, lateLongest / 1000000);
  }
}

static void stringProperty(IOService *provider, const char *key, char *out, size_t size)
{
  out[0] = 0;
  OSData *data = OSDynamicCast(OSData, provider->getProperty(key));
  if (!data || !data->getLength()) return;
  size_t length = data->getLength() < size - 1 ? data->getLength() : size - 1;
  memcpy(out, data->getBytesNoCopy(), length);
  out[length] = 0;
}

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// The boot volume's UUID where iBoot puts it: the device tree's /chosen "boot-uuid", a C string with its NUL.
// kern.bootuuid answers from it (IOGetBootUUID, iokit/bsddev/IOKitBSDInit.cpp) and is ENOENT without it; macOS user
// space reads it: PlatformSSO's -[PODaemonCoreProcess initForBaseSystem:] makes an NSString of it, and AppSSODaemon
// died of the NULL ("+[NSString stringWithUTF8String:]: NULL cString") every ten seconds. xnuhost's device tree has
// no boot-uuid; the OS disk's volume is the root (the one bsd_init waits for by UUID), so its UUID is the boot UUID.
// An existing boot-uuid is kept.
static void publishBootUUID(const char *uuid)
{
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  if (!chosen) return;
  if (!chosen->getProperty("boot-uuid")) {
    OSData *data = OSData::withBytes(uuid, static_cast<unsigned>(strlen(uuid) + 1));
    if (data) {
      chosen->setProperty("boot-uuid", data);
      data->release();
      printf("OneiOSHostedDisk: /chosen boot-uuid %s (the OS disk's volume): kern.bootuuid\n", uuid);
    }
  }
  chosen->release();
}
#endif

#endif /* united */
void OneiOSHostedDisk::identity(IOService *provider)
{
  stringProperty(provider, "oneios,role", role, sizeof(role));
  stringProperty(provider, "oneios,volume-uuid", volumeUUID, sizeof(volumeUUID));
  stringProperty(provider, "oneios,sha256", seedSHA256, sizeof(seedSHA256));
  for (char *c = volumeUUID; *c; ++c) if (*c >= 'a' && *c <= 'f') *c = static_cast<char>(*c - 32);   // as IOMedia's UUID
  OSData *bytes = OSDynamicCast(OSData, provider->getProperty("oneios,bytes"));
  if (bytes && bytes->getLength() == 8) memcpy(&contentBytes, bytes->getBytesNoCopy(), 8);
  if (contentBytes > capacity * 512) contentBytes = 0;
  OSData *policy = OSDynamicCast(OSData, provider->getProperty("oneios,verified"));
  // Only a disk the device itself refuses to write can be a verified one.
  verified = policy && policy->getLength() == sizeof(verifiedDigest) && !writable;
  if (verified) memcpy(verifiedDigest, policy->getBytesNoCopy(), sizeof(verifiedDigest));
  if (role[0]) setProperty("oneios,role", role);
  setProperty("oneios,verified", verified);
}

bool OneiOSHostedDisk::start(IOService *provider)
{
  if (!IOBlockStorageDevice::start(provider)) return false;
  IODeviceMemory *window = provider->getDeviceMemoryWithIndex(0);
  if (!window || window->getLength() < 0x108) return false;
  registers = window->getPhysicalAddress();
  if (read32(0x00) != 0x74726976 || read32(0x04) != 2 || read32(0x08) != 2) { registers = 0; return false; }
  gate = IOLockAlloc();
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
  deferredLock = IOLockAlloc();
  completer = thread_call_allocate_with_priority(runDeferred, this, THREAD_CALL_PRIORITY_KERNEL);
  if (!gate || !deferredLock || !completer || !configureQueue(provider)) return false;
#else /* united: iOS */
  if (!gate || !configureQueue(provider)) return false;
#endif /* united */
  identity(provider);
  IOLockLock(gate);
  IOReturn first = transfer(opRead, 0, 512);
  IOLockUnlock(gate);
  if (first) {
    printf("OneiOSHostedDisk: %s (%s): the first sector cannot be read (%x)\n", provider->getName(), role, first);
    return false;
  }
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) /* united: iOS only */
  if (unmaps) {
    // What the storage stack reads to tell a file system that freed extents are worth sending (DKIOCGETFEATURES).
    OSDictionary *features = OSDictionary::withCapacity(1);
    if (features) {
      features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
      setProperty(kIOStorageFeaturesKey, features);
      features->release();
    } else {
      unmaps = false;
    }
  }
#endif /* united */
  unsigned slot = __atomic_fetch_add(&oneios_hosted_disks, 1, __ATOMIC_RELAXED);
  if (slot < maxDisks) disks[slot] = this;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
  printf("OneiOSHostedDisk: %s: %llu MiB, role %s%s%s\n", provider->getName(), capacity >> 11, role[0] ? role : "none",
         writable ? ", writable" : ", read-only", verified ? ", verified by xnuhost" : "");
#else /* united: iOS */
  printf("OneiOSHostedDisk: %s: %llu MiB, role %s%s%s%s%s\n", provider->getName(), capacity >> 11, role[0] ? role : "none",
         writable ? ", writable" : ", read-only", verified ? ", verified by xnuhost" : "",
         unmaps ? ", unmap (freed extents go back to the host)" : "", lateIo ? ", late I/O" : "");
#endif /* united */
  registerService();
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
  if (!strcmp(role, "os") && strlen(volumeUUID) == 36) publishBootUUID(volumeUUID);
#endif
#endif /* united */
  return true;
}

IOReturn OneiOSHostedDisk::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                            IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= capacity ||
      count > capacity - block || count > UINT64_MAX / 512 || buffer->getLength() < count * 512) return kIOReturnBadArgument;
  const bool reading = buffer->getDirection() == kIODirectionIn;
  if (!reading && buffer->getDirection() != kIODirectionOut) return kIOReturnBadArgument;
  if (!reading && !writable) return kIOReturnNotWritable;
  uint64_t actual = 0;
  IOReturn result = kIOReturnNotReady;
  IOLockLock(gate);
  while (online && actual < count * 512) {
    uint32_t bytes = static_cast<uint32_t>(count * 512 - actual > transferSize ? transferSize : count * 512 - actual);
    if (!reading && buffer->readBytes(actual, transferMemory->getBytesNoCopy(), bytes) != bytes) {
      result = kIOReturnIOError;
      break;
    }
    result = transfer(reading ? opRead : opWrite, block + actual / 512, bytes);
    if (result) break;
    if (reading && buffer->writeBytes(actual, transferMemory->getBytesNoCopy(), bytes) != bytes) {
      result = kIOReturnIOError;
      break;
    }
    actual += bytes;
  }
  IOLockUnlock(gate);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS */
  complete(completion, result, actual);
#else /* united: iOS */
  completion->action(completion->target, completion->parameter, result, actual);
#endif /* united */
  return kIOReturnSuccess;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
}

// The transfer is done by now, in the caller's thread (xnuhost serves the queue inside the notify call), and the
// completion runs the caller's whole completion chain: buf_biodone, the file system's iodone, cluster_iodone,
// upl_commit_range and what interrupts it. On hardware a completion comes later from an interrupt, on another
// stack; run here it lands on top of the read path that started the request. macOS 26B131 overflowed a 16 KiB
// kernel stack that way (2026-11-30, run r14: decmpfs -> apfs_nstream_read -> cluster_read_ahead -> this disk ->
// buf_biodone -> apfs_iodone -> upl_commit_range, then a preemption and an IPI on the same stack). So the
// completion runs in place only while deferBelow bytes of stack are left, else from a thread call.
void OneiOSHostedDisk::complete(IOStorageCompletion *completion, IOReturn result, uint64_t actual)
{
  Deferred *d = ml_stack_remaining() < deferBelow ? static_cast<Deferred *>(IOMalloc(sizeof(Deferred))) : nullptr;
  if (!d) {
    completion->action(completion->target, completion->parameter, result, actual);
    return;
  }
  d->next = nullptr;
  d->completion = *completion;
  d->result = result;
  d->actual = actual;
  IOLockLock(deferredLock);
  *deferredTail = d;
  deferredTail = &d->next;
  const bool first = !toldDeferred;
  toldDeferred = true;
  IOLockUnlock(deferredLock);
  if (first) printf("OneiOSHostedDisk: %s: a completion with %lu bytes of stack left runs from a thread call\n", role,
                    (unsigned long)ml_stack_remaining());
  thread_call_enter(completer);
}

void OneiOSHostedDisk::runDeferred(thread_call_param_t param, thread_call_param_t)
{
  OneiOSHostedDisk *disk = static_cast<OneiOSHostedDisk *>(param);
  for (;;) {
    IOLockLock(disk->deferredLock);
    Deferred *d = disk->deferredHead;
    if (d) {
      disk->deferredHead = d->next;
      if (!disk->deferredHead) disk->deferredTail = &disk->deferredHead;
    }
    IOLockUnlock(disk->deferredLock);
    if (!d) return;
    const IOStorageCompletion completion = d->completion;
    const IOReturn result = d->result;
    const uint64_t actual = d->actual;
    IOFree(d, sizeof(Deferred));
    completion.action(completion.target, completion.parameter, result, actual);
  }
#endif /* united */
}

IOReturn OneiOSHostedDisk::doSynchronizeCache()
{
  if (!online) return kIOReturnNotReady;
  if (!writable || !flushes) return kIOReturnSuccess;
  IOLockLock(gate);
  IOReturn result = transfer(opFlush, 0, 0);
  IOLockUnlock(gate);
#if !(defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX) /* united: iOS only */
  return result;
}

// Freed extents, from the storage stack (blocks of 512 bytes, as reportBlockSize says). Every extent is checked
// before the first range is sent; an extent longer than the device's limit is cut, and the ranges go out in requests
// of at most discardMaxRanges. The device gives back the whole 4096-byte blocks inside a range and leaves the rest,
// so nothing outside an extent can change. An option (none is defined for this device) is refused.
IOReturn OneiOSHostedDisk::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions options)
{
  if (!online) return kIOReturnNotReady;
  if (!unmaps || options) return kIOReturnUnsupported;
  if (!extentsCount) return kIOReturnSuccess;
  if (!extents) return kIOReturnBadArgument;
  for (UInt32 i = 0; i < extentsCount; ++i) {
    if (extents[i].blockStart >= capacity || extents[i].blockCount > capacity - extents[i].blockStart) return kIOReturnBadArgument;
  }
  IOReturn result = kIOReturnSuccess;
  uint64_t sectors = 0, requests = 0;
  IOLockLock(gate);
  auto *ranges = static_cast<DiscardRange *>(transferMemory->getBytesNoCopy());
  uint32_t filled = 0;
  for (UInt32 i = 0; i < extentsCount && !result; ++i) {
    uint64_t block = extents[i].blockStart, count = extents[i].blockCount;
    while (count && !result) {
      uint32_t part = count > discardMaxSectors ? discardMaxSectors : static_cast<uint32_t>(count);
      ranges[filled++] = {block, part, 0};
      block += part;
      count -= part;
      sectors += part;
      if (filled == discardMaxRanges) {
        result = transfer(opDiscard, 0, filled * static_cast<uint32_t>(sizeof(DiscardRange)));
        filled = 0;
        ++requests;
      }
    }
  }
  if (!result && filled) {
    result = transfer(opDiscard, 0, filled * static_cast<uint32_t>(sizeof(DiscardRange)));
    ++requests;
  }
  IOLockUnlock(gate);
  if (!result && requests) {
    if (!__atomic_fetch_add(&oneios_hosted_disk_unmaps, requests, __ATOMIC_RELAXED)) {
      printf("OneiOSHostedDisk: %s: the first unmap (%u extents, %llu MiB)\n", role[0] ? role : "none", extentsCount, sectors >> 11);
    }
    __atomic_fetch_add(&oneios_hosted_disk_unmapped_sectors, sectors, __ATOMIC_RELAXED);
  }
#endif /* united */
  return result;
}

// Zeros at the start of a writable disk, below the storage stack: a Data store that is started over loses
// its container (its superblock and the first checkpoints) and is a blank disk at the next start.
IOReturn OneiOSHostedDisk::zero(uint64_t bytes)
{
  if (!writable) return kIOReturnNotWritable;
  if (bytes > capacity * 512) bytes = capacity * 512;
  bytes &= ~UINT64_C(511);
  IOReturn result = kIOReturnSuccess;
  IOLockLock(gate);
  bzero(transferMemory->getBytesNoCopy(), transferSize);
  for (uint64_t at = 0; at < bytes && !result;) {
    uint32_t part = static_cast<uint32_t>(bytes - at > transferSize ? transferSize : bytes - at);
    result = transfer(opWrite, at / 512, part);
    at += part;
  }
  if (!result && flushes) result = transfer(opFlush, 0, 0);
  IOLockUnlock(gate);
  return result;
}

void OneiOSHostedDisk::stop(IOService *provider)
{
  reset();
  IOBlockStorageDevice::stop(provider);
}

void OneiOSHostedDisk::free()
{
  reset();
  for (unsigned i = 0; i < maxDisks; ++i) if (disks[i] == this) disks[i] = nullptr;
  if (queueMemory) { queueMemory->release(); queueMemory = nullptr; }
  if (transferMemory) { transferMemory->release(); transferMemory = nullptr; }
  if (gate) { IOLockFree(gate); gate = nullptr; }
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */
  if (completer) {
    thread_call_cancel_wait(completer);
    thread_call_free(completer);
    completer = nullptr;
  }
  if (deferredLock) { IOLockFree(deferredLock); deferredLock = nullptr; }
#endif /* united */
  IOBlockStorageDevice::free();
}

OneiOSHostedDisk *OneiOSHostedDisk::withRole(const char *wanted)
{
  if (!wanted) return nullptr;
  for (unsigned i = 0; i < maxDisks; ++i) if (disks[i] && !strcmp(disks[i]->role, wanted)) return disks[i];
  return nullptr;
}

// The disk a media object sits on: its container, its partition scheme and the block driver are between them.
OneiOSHostedDisk *OneiOSHostedDisk::ofMedia(IOService *media, unsigned *depth)
{
  unsigned level = 0;
  for (IOService *provider = media; provider && level < 64; provider = provider->getProvider(), ++level) {
    if (OneiOSHostedDisk *disk = OSDynamicCast(OneiOSHostedDisk, provider)) {
      if (depth) *depth = level;
      return disk;
    }
  }
  return nullptr;
}

static OSIterator *allMedia()
{
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  if (!matching) return nullptr;
  OSIterator *iterator = IOService::getMatchingServices(matching);
  matching->release();
  return iterator;
}

static bool mediaDevice(IOService *media, dev_t *device, char *name, size_t size)
{
  OSString *bsd = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
  OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
  OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
  if (!bsd || !mjr || !mnr || !bsd->getLength() || bsd->getLength() >= size ||
      mjr->unsigned64BitValue() > 255 || mnr->unsigned64BitValue() > 0xffffff) return false;
  *device = static_cast<dev_t>(makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()));
  strlcpy(name, bsd->getCStringNoCopy(), size);
  return true;
}

// The one media object with this device number, and its disk when xnuhost verifies it.
static OneiOSHostedDisk *verifiedDiskOf(dev_t device, const char *expectedUUID)
{
  OSIterator *iterator = allMedia();
  if (!iterator) return nullptr;
  OneiOSHostedDisk *found = nullptr;
  unsigned matches = 0;
  while (OSObject *object = iterator->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, object);
    dev_t candidate = NODEV;
    char name[32];
    if (!media || !mediaDevice(media, &candidate, name, sizeof(name)) || candidate != device) continue;
    if (++matches != 1) { found = nullptr; break; }
    OSString *uuid = OSDynamicCast(OSString, media->getProperty("UUID"));
    if (expectedUUID && (!uuid || strcmp(uuid->getCStringNoCopy(), expectedUUID))) continue;
    OneiOSHostedDisk *disk = OneiOSHostedDisk::ofMedia(media);
    if (disk && disk->isVerified()) found = disk;
  }
  iterator->release();
  return matches == 1 ? found : nullptr;
}

// UniXNU's owner-root questions (bsd_init.c, kern_exec.c), answered from xnuhost's policy.
extern "C" int native_verified_block_root_authorized(dev_t device)
{
  return verifiedDiskOf(device, nullptr) != nullptr;
}

// The identity of a verified volume for the boot manifest: SHA-384 of the hash list's SHA-256 and the volume UUID.
extern "C" int native_verified_block_manifest_sha384(dev_t device, const char *uuid, uint8_t digest[48])
{
  if (!digest) return 0;
  bzero(digest, SHA384_DIGEST_LENGTH);
  if (!uuid || strlen(uuid) != 36) return 0;
  OneiOSHostedDisk *disk = verifiedDiskOf(device, uuid);
  if (!disk) return 0;
  SHA384_CTX context;
  SHA384_Init(&context);
  SHA384_Update(&context, disk->digest(), 32);
  SHA384_Update(&context, uuid, 36);
  SHA384_Final(digest, &context);
  return 1;
}

extern "C" int native_verified_block_volume_device(const char *uuid, dev_t *device, char *path, size_t size)
{
  if (!uuid || !device || !path || size < 16 || strlen(uuid) != 36) return 0;
  *device = NODEV;
  path[0] = 0;
  OSIterator *iterator = allMedia();
  if (!iterator) return 0;
  unsigned matches = 0;
  dev_t candidate = NODEV;
  char name[32] = {};
  bool authenticated = false;
  while (OSObject *object = iterator->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, object);
    OSString *identity = media ? OSDynamicCast(OSString, media->getProperty("UUID")) : nullptr;
    if (!identity || strcmp(identity->getCStringNoCopy(), uuid)) continue;
    if (++matches != 1) { authenticated = false; break; }
    OneiOSHostedDisk *disk = OneiOSHostedDisk::ofMedia(media);
    authenticated = disk && disk->isVerified() && mediaDevice(media, &candidate, name, sizeof(name));
  }
  iterator->release();
  if (!authenticated || matches != 1) return 0;
  *device = candidate;
  snprintf(path, size, "/dev/%s", name);
  return 1;
}

// The APFS volume to mount from the disk of a role ("os", "systemos", "app"), as the image set's manifest names it.
extern "C" int oneios_hosted_volume_uuid(const char *role, char uuid[37])
{
  OneiOSHostedDisk *disk = OneiOSHostedDisk::withRole(role);
  if (!disk || strlen(disk->diskVolumeUUID()) != 36) return 0;
  strlcpy(uuid, disk->diskVolumeUUID(), 37);
  return 1;
}

// The whole disk of a role: its BSD name ("disk4"), the bytes of what it carries and, for the seed, the SHA-256 the
// manifest lists for it.
extern "C" int oneios_hosted_disk_device(const char *role, dev_t *device, char *name, size_t size, uint64_t *bytes, char sha256[65])
{
  OneiOSHostedDisk *disk = OneiOSHostedDisk::withRole(role);
  if (!disk || !device || !name) return 0;
  OSIterator *iterator = allMedia();
  if (!iterator) return 0;
  int found = 0;
  unsigned best = ~0U;
  while (OSObject *object = iterator->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, object);
    unsigned depth = 0;
    dev_t candidate = NODEV;
    char candidateName[32];
    // The media nearest the disk is the whole disk; a container's synthesized disk is further away.
    if (!media || OneiOSHostedDisk::ofMedia(media, &depth) != disk || depth >= best ||
        !mediaDevice(media, &candidate, candidateName, sizeof(candidateName))) continue;
    best = depth;
    *device = candidate;
    strlcpy(name, candidateName, size);
    found = 1;
  }
  iterator->release();
  if (found && bytes) *bytes = disk->diskBytes();
  if (found && sha256) strlcpy(sha256, disk->diskSeedSHA256(), 65);
  return found;
}

// The Data volume: the APFS volume on the disk with the role "data" (the first, if a container has several).
// Not by UUID: the volume is made by the guest's own newfs_apfs on the first start.
extern "C" int oneios_hosted_data_volume(dev_t *device, char *path, size_t size)
{
  OneiOSHostedDisk *disk = OneiOSHostedDisk::withRole("data");
  if (!disk || !device || !path || size < 16) return 0;
  OSIterator *iterator = allMedia();
  if (!iterator) return 0;
  int found = 0;
  char best[32] = {};
  while (OSObject *object = iterator->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, object);
    OSString *content = media ? OSDynamicCast(OSString, media->getProperty("Content")) : nullptr;
    dev_t candidate = NODEV;
    char name[32];
    if (!content || strcmp(content->getCStringNoCopy(), apfsVolumeContent) || OneiOSHostedDisk::ofMedia(media) != disk ||
        !mediaDevice(media, &candidate, name, sizeof(name))) continue;
    if (found && (strlen(name) > strlen(best) || (strlen(name) == strlen(best) && strcmp(name, best) >= 0))) continue;
    strlcpy(best, name, sizeof(best));
    *device = candidate;
    found = 1;
  }
  iterator->release();
  if (found) snprintf(path, size, "/dev/%s", best);
  return found;
}

extern "C" int oneios_hosted_disk_zero(const char *role, uint64_t bytes)
{
  OneiOSHostedDisk *disk = OneiOSHostedDisk::withRole(role);
  return disk && disk->zero(bytes) == kIOReturnSuccess;
}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX /* united: macOS only */

// A disk whose content has been taken (the seed, once the Data step has run): its block storage driver is terminated,
// and with it the IOMedia and the BSD node, so that nothing in user space finds the disk (on macOS DiskArbitration offers
// a disk without a file system as unreadable). The disk itself stays: withRole and its properties still answer. Not
// synchronous: a media still open goes when it is closed.
extern "C" int asoft_hosted_disk_retire(const char *role)
{
  OneiOSHostedDisk *disk = OneiOSHostedDisk::withRole(role);
  if (!disk) return 0;
  OSArray *drivers = OSArray::withCapacity(1);
  OSIterator *clients = disk->getClientIterator();
  while (OSObject *object = (clients && drivers) ? clients->getNextObject() : nullptr) {
    if (OSDynamicCast(IOService, object)) drivers->setObject(object);
  }
  OSSafeReleaseNULL(clients);
  int retired = 0;
  for (unsigned i = 0; drivers && i < drivers->getCount(); ++i) {
    IOService *driver = OSDynamicCast(IOService, drivers->getObject(i));
    if (driver && driver->terminate()) ++retired;
  }
  OSSafeReleaseNULL(drivers);
  printf("OneiOSHostedDisk: %s: %d block driver(s) terminated: the disk has no media in user space\n", role, retired);
  return retired;
}
#endif /* united */
