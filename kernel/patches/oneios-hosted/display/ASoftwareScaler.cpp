// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASoftware, hosted macOS: the scaler service IOSurfaceAccelerator opens on a virtual machine.
//
// QuartzCore copies one display's picture onto another (System Settings > Displays > Use as: Mirror) with
// IOSurfaceAcceleratorTransformSurface; on a virtualized device the framework opens the IOService
// "AppleM2ScalerParavirtDriver" (user client type 0) and sends selector 1 with a 0x1b0-byte request: source and
// destination IOSurface IDs, a completion (callback, refcon, argument), option bits, the source and destination
// rectangles, shared events to wait for and signal, border fill. Without that service every copy fails
// ("failed to copy main layer") and the compositor cancels the swap, about 55 times a second.
//
// This file is the service: a worker thread per client that looks the two surfaces up in WindowServer's task, waits
// for the source's shared event, scales the picture on the CPU (bilinear, 8-bit BGRA, with 'RGhA' half float read or
// written through the display driver's own code table), signals the shared events and sends the completion as an
// IOKit async result. Only WindowServer may open it (other clients keep today's refusal).
//
// The IOSurface functions are bound by address like the display's own (legacy-display-*.json "bindings"). The class
// registers in its own OSMetaClass module load (asoft_scaler_attach, called from the display's late probe).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include "NativeHalfCodes.h"
#include "ASoftwareScalerPixels.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern "C" uint64_t mach_absolute_time(void);
// The GPU driver's fenced submissions (DroidVMVirtioGpu3D.cpp): the latest one's number, and whether all up to a number
// have finished (looking also collects the finished ones).
extern "C" uint64_t droidvm_virtgpu_submitted(void);
extern "C" bool droidvm_virtgpu_finished(uint64_t order);

// The IOSurface kext's functions (bound by address) and the display's surface accessors.
extern "C" {
OSObject *asoft_iosurface_lookup(OSObject *root, uint32_t id, task_t task);          // IOSurfaceRoot::lookupSurface, retained
OSObject *asoft_iosurface_event_retain(task_t task, uint32_t name);                  // IOSurfaceSharedEvent::retainFromTask, retained
volatile uint64_t *asoft_iosurface_event_pointer(OSObject *event);                   // ::getSignalPointer
void asoft_iosurface_event_signal(OSObject *event, uint64_t value);                  // ::signalCompleted
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint64_t native_legacy_surface_width(OSObject *), native_legacy_surface_height(OSObject *), native_legacy_surface_stride(OSObject *);
uint32_t native_legacy_surface_format(OSObject *), native_legacy_surface_planes(OSObject *);
void asoft_scaler_static_init(void) __asm__("__GLOBAL__sub_I_ASoftwareScaler.cpp");
void asoft_scaler_attach(void);
}

namespace asoft_scaler {

constexpr uint32_t kRequestSize = 0x1b0;
constexpr unsigned kQueue = 16;
constexpr unsigned kCache = 8;
constexpr uint32_t kMaxDim = 8192;
constexpr unsigned kFullLogs = 40;
constexpr unsigned kStrips = 8;                       // most pieces a copy is split into (asoft-scaler-threads, default 4)
constexpr uint64_t kIdleUs = 30000000ULL;             // how long an unused surface stays mapped
constexpr uint32_t kGpuWaitMs = 50;                   // longest wait for the GPU before a source is read (asoft-scaler-gpu-wait)
constexpr uint64_t kGpuSpinUs = 300;                  // of it spent looking without sleeping

// ---- half float <-> the display's 8-bit codes (only for copies between the two formats) -------------------------------
uint8_t *gHalfCode;            // 32768 entries: the 8-bit code of a positive half bit pattern
uint16_t gCodeHalf[256];       // the smallest half that reaches each code (round-trips through gHalfCode)

bool halfTables()
{
    if (gHalfCode) return true;
    uint32_t mode = 1;
    PE_parse_boot_argn("sheng-fb-half", &mode, sizeof mode);
    uint8_t *made = static_cast<uint8_t *>(IOMalloc(32768));
    if (!made) return false;
    buildTables(mode == 2 ? native_half::kEncoded : native_half::kLinear, made, gCodeHalf);
    if (!__sync_bool_compare_and_swap(&gHalfCode, static_cast<uint8_t *>(nullptr), made)) IOFree(made, 32768);
    return true;
}

// ---- surfaces ---------------------------------------------------------------------------------------------------------
struct Surf {
    uint32_t id;
    OSObject *obj;
    IOMemoryMap *map;
    uint8_t *base;
    uint64_t length;
    uint32_t width, height, stride;
    Fmt fmt;
    uint32_t format;
    bool writable;
    uint64_t used;                  // mach_absolute_time of the last request
};

struct Job {
    uint8_t req[kRequestSize];
    OSObject *srcEvent, *dstEvent;
    uint64_t seq;
};

// One piece of a copy: the destination rows [first,limit) of the plan.
struct Strip {
    Image source, target;
    Tables tables;
    Plan plan;
    uint64_t sourceLength, targetLength;
    int32_t first, limit;
    bool flushTarget;               // false: the whole destination is cleaned afterwards (something was filled too)
    uint64_t began, sourceDone, rowsDone, done;       // microseconds, written by the thread that does the piece
};

// The bytes [begin,end) of a mapping, cleaned and invalidated (in pieces that fit flush_dcache64's count).
void flushRange(const uint8_t *base, uint64_t length, uint64_t begin, uint64_t end)
{
    if (end > length) end = length;
    while (begin < end) {
        const uint64_t n = end - begin > (1ULL << 30) ? (1ULL << 30) : end - begin;
        flush_dcache64(addr64_t(base + begin), unsigned(n), 0);
        begin += n;
    }
}

uint64_t nowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

// The class name is Apple's, on purpose: the sandbox decides who opens a user client by its class (and class chain), and the
// system's own profiles name this one (quicklook-thumbnail-secure.sb, contactsd.sb: "IOSurfaceAcceleratorParavirtClient");
// WindowServer's profile allows every registry entry whose class starts with "IOSurface". Under our own name (cmb3: the
// first name, asoft-) the open of WindowServer failed MACF twice and QuartzCore aborted the process.
class IOSurfaceAcceleratorParavirtClient : public IOUserClient {
    OSDeclareDefaultStructors(IOSurfaceAcceleratorParavirtClient)
    typedef IOUserClient super;
    task_t owner;
    int ownerPid;
    IOLock *lock;
    mach_port_t notifyPort;
    bool closing, exited, started;
    OSObject *root;
    Job *queue;
    unsigned head, count;
    Job work;
    Surf cache[kCache];
    Axis *uAxis, *vAxis;
    uint64_t statRequests, statCopied, statRefused, statUs, statMaxUs, statSrcTimeouts, statDstTimeouts, statLastLog;
    unsigned fullLogs;
    unsigned nearest;
    uint64_t submittedSeq, doneSeq;              // jobs queued and finished: a request without a callback waits for its own
    IOReturn doneStatus[kQueue];
    struct Piece { IOSurfaceAcceleratorParavirtClient *client; unsigned index; } pieceArg[kStrips - 1];   // the other pieces
    unsigned stripPending, stripThreads;         // one bit per piece to make; piece threads still running
    bool stripQuit;
    IOLock *stripLock;
    unsigned strips, stripsLeft;
    Strip strip[kStrips];
    uint64_t statFresh, statFreshUs, statWaitUs;
    bool fresh;                                  // the request being done mapped a surface
    unsigned gpuWaitMs;                          // 0: the source is read at once
    uint64_t statGpuBusy, statGpuUs, statGpuMaxUs, statGpuLate, statGpuDuring;
    uint64_t statCopies, statCopyUs, statStartUs, statSourceUs, statRowsUs, statTargetUs;   // pieces: the slowest of each copy

    Surf *surface(uint32_t id, bool write);
    void dropSurface(Surf *s);
    void evictIdle(uint64_t olderThanUs);
    bool waitEvent(OSObject *event, uint64_t value, unsigned maxMs);
    void waitGpu(uint64_t order);
    IOReturn process(Job &job);
    void doStrip(unsigned index);
    void startPieces();
    void stopPieces();
    void pieceRun(unsigned index);
    static void pieceThread(void *arg, wait_result_t);
    void copy(const Image &source, const Image &target, const Tables &tables, const Plan &plan, uint64_t sourceLength,
              uint64_t targetLength, bool flushTarget);
    void complete(const uint8_t *req, IOReturn status);
    void run();
    static void thread(void *self, wait_result_t);
    IOReturn submit(IOExternalMethodArguments *a);

public:
    bool initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    void free() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
};
OSDefineMetaClassAndStructors(IOSurfaceAcceleratorParavirtClient, IOUserClient)

// The service. IOServiceMatching("AppleM2ScalerParavirtDriver") matches by class name: that is Apple's name for the
// virtual machine's scaler, and the one IOSurfaceAccelerator.framework opens when the device is virtualized.
class AppleM2ScalerParavirtDriver : public IOService {
    OSDeclareDefaultStructors(AppleM2ScalerParavirtDriver)
public:
    bool start(IOService *provider) override;
};
OSDefineMetaClassAndStructors(AppleM2ScalerParavirtDriver, IOService)

void putNumber(OSDictionary *dict, const char *key, uint32_t value)
{
    OSNumber *number = OSNumber::withNumber(value, 32);
    if (number) {
        dict->setObject(key, number);
        number->release();
    }
}

bool AppleM2ScalerParavirtDriver::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    setProperty("IOUserClientClass", "IOSurfaceAcceleratorParavirtClient");
    // What QuartzCore's ScalerUtil reads (IOSurfaceAcceleratorCapabilitiesDict, searched in the service plane): limits wide
    // enough that no copy is split or refused for its size; no HDR, colour manager or directional scaling here.
    OSDictionary *caps = OSDictionary::withCapacity(24);
    if (caps) {
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMinSourceWidth", 1);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMinSourceHeight", 1);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMaxSourceWidth", kMaxDim);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMaxSourceHeight", kMaxDim);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMinDestWidth", 1);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMinDestHeight", 1);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMaxDestWidth", kMaxDim);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMaxDestHeight", kMaxDim);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMaxHUpscale", 16);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMaxVUpscale", 16);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMaxHDownscale", 16);
        putNumber(caps, "IOSurfaceAcceleratorCapabilitiesMaxVDownscale", 16);
        putNumber(caps, "IOSurfaceAcceleratorFilterVerticalTapsCount", 4);
        putNumber(caps, "IOSurfaceAcceleratorFilterVerticalPhasesCount", 32);
        putNumber(caps, "IOSurfaceAcceleratorFilterHorizontalTapsCount", 4);
        putNumber(caps, "IOSurfaceAcceleratorFilterHorizontalPhasesCount", 32);
        caps->setObject("kSurfaceAcceleratorCapabilitiesAccessibility", kOSBooleanFalse);
        caps->setObject("kSurfaceAcceleratorCapabilitiesColorManager", kOSBooleanFalse);
        caps->setObject("IOSurfaceAcceleratorCapabilitiesDirectionalScaling", kOSBooleanFalse);
        setProperty("IOSurfaceAcceleratorCapabilitiesDict", caps);
        caps->release();
    }
    registerService(kIOServiceSynchronous);
    return true;
}

// ---- the user client --------------------------------------------------------------------------------------------------
bool IOSurfaceAcceleratorParavirtClient::initWithTask(task_t task, void *token, UInt32 type, OSDictionary *properties)
{
    char name[32] = {};
    proc_selfname(name, sizeof name);
    uint32_t any = 0;
    PE_parse_boot_argn("asoft-scaler-any", &any, sizeof any);
    if (type != 0 || (!any && strncmp(name, "WindowServer", 12) != 0)) {
        IOLog("asoft-scaler: open by %s (pid %d, type %u) refused\n", name, proc_selfpid(), unsigned(type));
        return false;
    }
    if (!super::initWithTask(task, token, type, properties)) return false;
    owner = task;
    ownerPid = proc_selfpid();
    lock = IOLockAlloc();
    queue = static_cast<Job *>(IOMallocZero(sizeof(Job) * kQueue));
    uAxis = static_cast<Axis *>(IOMallocZero(sizeof(Axis) * kMaxDim));
    vAxis = static_cast<Axis *>(IOMallocZero(sizeof(Axis) * kMaxDim));
    nearest = 1;
    PE_parse_boot_argn("asoft-scaler-filter", &nearest, sizeof nearest);      // 1 bilinear (default), 0 nearest
    nearest = nearest ? 0 : 1;
    stripLock = IOLockAlloc();
    strips = 4;
    PE_parse_boot_argn("asoft-scaler-threads", &strips, sizeof strips);      // pieces done at once; 1: the worker alone
    if (strips < 1) strips = 1;
    if (strips > kStrips) strips = kStrips;
    gpuWaitMs = kGpuWaitMs;
    PE_parse_boot_argn("asoft-scaler-gpu-wait", &gpuWaitMs, sizeof gpuWaitMs);   // milliseconds at most; 0: none
    if (gpuWaitMs > 1000) gpuWaitMs = 1000;
    return lock && stripLock && queue && uAxis && vAxis && halfTables();
}

bool IOSurfaceAcceleratorParavirtClient::start(IOService *provider)
{
    if (!super::start(provider)) return false;
    OSDictionary *match = IOService::nameMatching("IOSurfaceRoot");
    if (match) {
        root = IOService::waitForMatchingService(match, 5ULL * NSEC_PER_SEC);
        match->release();
    }
    if (!root) {
        IOLog("asoft-scaler: no IOSurfaceRoot\n");
        return false;
    }
    startPieces();
    retain();
    thread_t t;
    if (kernel_thread_start(&IOSurfaceAcceleratorParavirtClient::thread, this, &t) != KERN_SUCCESS) {
        stopPieces();
        release();
        return false;
    }
    thread_deallocate(t);
    started = true;
    IOLog("asoft-scaler: opened by pid %d (%s, %u pieces, GPU wait up to %u ms)\n", ownerPid, nearest ? "nearest" : "bilinear",
          strips, gpuWaitMs);
    return true;
}

IOReturn IOSurfaceAcceleratorParavirtClient::clientClose()
{
    if (lock && started) {
        IOLockLock(lock);
        closing = true;
        IOLockWakeup(lock, &count, true);
        while (!exited) IOLockSleep(lock, &exited, THREAD_UNINT);
        IOLockUnlock(lock);
    }
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void IOSurfaceAcceleratorParavirtClient::free()
{
    if (queue) {
        for (unsigned i = 0; i < kQueue; ++i) {
            OSSafeReleaseNULL(queue[i].srcEvent);
            OSSafeReleaseNULL(queue[i].dstEvent);
        }
        IOFree(queue, sizeof(Job) * kQueue);
        queue = nullptr;
    }
    for (unsigned i = 0; i < kCache; ++i) dropSurface(&cache[i]);
    if (uAxis) { IOFree(uAxis, sizeof(Axis) * kMaxDim); uAxis = nullptr; }
    if (vAxis) { IOFree(vAxis, sizeof(Axis) * kMaxDim); vAxis = nullptr; }
    if (notifyPort) { IOUserClient::releaseNotificationPort(notifyPort); notifyPort = 0; }
    if (stripLock) { IOLockFree(stripLock); stripLock = nullptr; }
    OSSafeReleaseNULL(root);
    if (lock) { IOLockFree(lock); lock = nullptr; }
    super::free();
}

IOReturn IOSurfaceAcceleratorParavirtClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t)
{
    if (type != 0) return kIOReturnBadArgument;
    IOLockLock(lock);
    if (notifyPort) IOUserClient::releaseNotificationPort(notifyPort);
    notifyPort = port;
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

IOReturn IOSurfaceAcceleratorParavirtClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
                                                   OSObject *, void *)
{
    switch (selector) {
    case 1:
        return submit(a);
    case 2: case 3:                      // AbortTransfers / AbortCaptures: nothing queued for long
        return kIOReturnSuccess;
    case 5:                              // GetID
        if (a->scalarOutputCount >= 1) {
            a->scalarOutput[0] = 1;
            a->scalarOutputCount = 1;
        }
        return kIOReturnSuccess;
    default: {
        static unsigned seen;
        if (seen++ < 20) IOLog("asoft-scaler: selector %u (in %u bytes, %u scalars) unsupported\n", selector,
                               unsigned(a->structureInputSize), unsigned(a->scalarInputCount));
        return kIOReturnUnsupported;
    }
    }
}

IOReturn IOSurfaceAcceleratorParavirtClient::submit(IOExternalMethodArguments *a)
{
    if (a->structureInputSize != kRequestSize || !a->structureInput) return kIOReturnBadArgument;
    const uint8_t *req = static_cast<const uint8_t *>(a->structureInput);
    // The shared events are named by port names of the calling task: resolved here, on the caller's thread.
    OSObject *srcEvent = nullptr, *dstEvent = nullptr;
    if (rd32(req, 0x78)) srcEvent = asoft_iosurface_event_retain(current_task(), rd32(req, 0x78));
    if (rd32(req, 0x90)) dstEvent = asoft_iosurface_event_retain(current_task(), rd32(req, 0x90));
    IOLockLock(lock);
    if (closing || count >= kQueue) {
        statRefused++;
        IOLockUnlock(lock);
        OSSafeReleaseNULL(srcEvent);
        OSSafeReleaseNULL(dstEvent);
        return kIOReturnNoResources;
    }
    Job &job = queue[(head + count) % kQueue];
    memcpy(job.req, req, kRequestSize);
    job.srcEvent = srcEvent;
    job.dstEvent = dstEvent;
    const uint64_t seq = job.seq = ++submittedSeq;
    count++;
    statRequests++;
    IOLockWakeup(lock, &count, true);
    IOReturn status = kIOReturnSuccess;
    if (!rd64(req, 0x08)) {                      // no callback: the caller takes the return as "the picture is there"
        uint64_t deadline;
        clock_interval_to_deadline(2000, NSEC_PER_MSEC, &deadline);
        while (doneSeq < seq && !closing)
            if (IOLockSleepDeadline(lock, &doneSeq, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
        status = doneSeq >= seq ? doneStatus[seq % kQueue] : kIOReturnTimeout;
    }
    IOLockUnlock(lock);
    return status;
}

// ---- the worker ---------------------------------------------------------------------------------------------------------
void IOSurfaceAcceleratorParavirtClient::thread(void *self, wait_result_t)
{
    IOSurfaceAcceleratorParavirtClient *client = static_cast<IOSurfaceAcceleratorParavirtClient *>(self);
    client->run();
    client->release();
}

void IOSurfaceAcceleratorParavirtClient::run()
{
    IOLockLock(lock);
    for (;;) {
        if (!count && !closing) {
            uint64_t deadline;
            clock_interval_to_deadline(1000, NSEC_PER_MSEC, &deadline);
            IOLockSleepDeadline(lock, &count, deadline, THREAD_UNINT);
        }
        if (closing) {
            while (count) {
                Job &dead = queue[head];
                OSSafeReleaseNULL(dead.srcEvent);
                OSSafeReleaseNULL(dead.dstEvent);
                head = (head + 1) % kQueue;
                --count;
            }
            IOLockWakeup(lock, &doneSeq, false);
            break;
        }
        if (count) {
            work = queue[head];
            queue[head].srcEvent = queue[head].dstEvent = nullptr;
            head = (head + 1) % kQueue;
            --count;
            IOLockUnlock(lock);
            const uint64_t t0 = nowUs();
            fresh = false;
            const IOReturn status = process(work);
            const uint64_t us = nowUs() - t0;
            if (status == kIOReturnSuccess) {
                statCopied++;
                statUs += us;
                if (us > statMaxUs) statMaxUs = us;
                if (fresh) { statFresh++; statFreshUs += us; }
            } else {
                statRefused++;
            }
            OSSafeReleaseNULL(work.srcEvent);
            OSSafeReleaseNULL(work.dstEvent);
            complete(work.req, status);
            IOLockLock(lock);
            doneSeq = work.seq;
            doneStatus[work.seq % kQueue] = status;
            IOLockWakeup(lock, &doneSeq, false);
        }
        const uint64_t now = nowUs();
        if (now - statLastLog >= 10000000ULL) {
            if (statLastLog && (statRequests || statCopied || statRefused))
                IOLog("asoft-scaler: 10 s: %llu requests, %llu copied (mean %llu us, max %llu us; %llu of them with a new mapping, "
                      "mean %llu us; event waits mean %llu us), %llu refused, waits timed out: source %llu, destination %llu\n",
                      statRequests, statCopied, statCopied ? statUs / statCopied : 0, statMaxUs, statFresh,
                      statFresh ? statFreshUs / statFresh : 0, statCopied ? statWaitUs / statCopied : 0, statRefused,
                      statSrcTimeouts, statDstTimeouts);
            statRequests = statCopied = statRefused = statUs = statMaxUs = statSrcTimeouts = statDstTimeouts = 0;
            statFresh = statFreshUs = statWaitUs = 0;
            if (statCopies)
                IOLog("asoft-scaler: 10 s: GPU still drawing when a copy came: %llu of %llu (waited mean %llu us, max %llu us; %llu gave up); "
                      "new GPU work during %llu copies; the slowest piece, mean: began at %llu us, source cleaned %llu us, rows %llu us, "
                      "destination cleaned %llu us; whole copy %llu us\n",
                      statGpuBusy, statCopies, statGpuBusy ? statGpuUs / statGpuBusy : 0, statGpuMaxUs, statGpuLate, statGpuDuring,
                      statStartUs / statCopies, statSourceUs / statCopies, statRowsUs / statCopies, statTargetUs / statCopies,
                      statCopyUs / statCopies);
            statGpuBusy = statGpuUs = statGpuMaxUs = statGpuLate = statGpuDuring = 0;
            statCopies = statCopyUs = statStartUs = statSourceUs = statRowsUs = statTargetUs = 0;
            statLastLog = now;
        }
        IOLockUnlock(lock);
        // Mapping a surface again costs far more than the copy (cmb6: 50-110 ms for a new one), so a still screen keeps its
        // surfaces for a while.
        evictIdle(kIdleUs);
        IOLockLock(lock);
    }
    IOLockUnlock(lock);
    stopPieces();
    IOLockLock(lock);
    exited = true;
    IOLockWakeup(lock, &exited, true);
    IOLockUnlock(lock);
}

// The completion: an IOKit async result to the port WindowServer registered, calling its callback(refcon, status, argument).
void IOSurfaceAcceleratorParavirtClient::complete(const uint8_t *req, IOReturn status)
{
    const uint64_t callback = rd64(req, 0x08), refcon = rd64(req, 0x10), argument = rd64(req, 0x18);
    const uint64_t options = rd64(req, 0x20);
    if (!callback || (options & 0x400)) return;                 // none asked for, or SkipAsyncCallback
    IOLockLock(lock);
    const mach_port_t port = notifyPort;
    IOLockUnlock(lock);
    if (!port) return;
    OSAsyncReference64 ref;
    setAsyncReference64(ref, port, callback, refcon, owner);
    io_user_reference_t args[1] = { argument };
    sendAsyncResult64(ref, status, args, 1);
}

// A mirror copy names no event (events src 0 wait 0), and the render server asks for it once the GPU work that draws the
// source is submitted, not done: read at once, the picture is part old frame and part new (cmb7: a jumbled screen; scl3 hid
// it by cleaning the whole 36 MB source before the first read). So, as the display's own CPU copy does, wait for every fenced
// submission made before this moment.
void IOSurfaceAcceleratorParavirtClient::waitGpu(uint64_t order)
{
    if (!gpuWaitMs || droidvm_virtgpu_finished(order)) return;
    const uint64_t from = nowUs();
    uint64_t waited = 0;
    bool drawn = false;
    do {
        if (waited < kGpuSpinUs) IODelay(20);
        else IOSleep(1);
        drawn = droidvm_virtgpu_finished(order);
        waited = nowUs() - from;
    } while (!drawn && waited < uint64_t(gpuWaitMs) * 1000);
    statGpuBusy++;
    statGpuUs += waited;
    if (waited > statGpuMaxUs) statGpuMaxUs = waited;
    if (!drawn) statGpuLate++;
}

bool IOSurfaceAcceleratorParavirtClient::waitEvent(OSObject *event, uint64_t value, unsigned maxMs)
{
    if (!event || !value) return true;
    volatile uint64_t *at = asoft_iosurface_event_pointer(event);
    if (!at) return true;
    for (unsigned waited = 0; __atomic_load_n(at, __ATOMIC_ACQUIRE) < value; ++waited) {
        if (waited >= maxMs) return false;
        IOSleep(1);
    }
    return true;
}

void IOSurfaceAcceleratorParavirtClient::dropSurface(Surf *s)
{
    if (s->map) s->map->release();
    if (s->obj) s->obj->release();
    bzero(s, sizeof *s);
}

void IOSurfaceAcceleratorParavirtClient::evictIdle(uint64_t olderThanUs)
{
    const uint64_t now = nowUs();
    for (unsigned i = 0; i < kCache; ++i)
        if (cache[i].obj && now - cache[i].used > olderThanUs) dropSurface(&cache[i]);
}

Surf *IOSurfaceAcceleratorParavirtClient::surface(uint32_t id, bool write)
{
    OSObject *obj = asoft_iosurface_lookup(root, id, owner);
    if (!obj) obj = asoft_iosurface_lookup(root, id, kernel_task);
    if (!obj) return nullptr;
    Surf *slot = nullptr, *oldest = &cache[0];
    for (unsigned i = 0; i < kCache; ++i)
        if (cache[i].obj && cache[i].id == id) { slot = &cache[i]; break; }
    if (!slot) {
        for (unsigned i = 0; i < kCache; ++i) {
            if (!cache[i].obj) { oldest = &cache[i]; break; }
            if (cache[i].used < oldest->used) oldest = &cache[i];
        }
    }
    if (slot && slot->obj == obj && (slot->writable || !write)) {
        obj->release();                      // the cache holds one
        slot->used = nowUs();
        return slot;
    }
    if (slot) dropSurface(slot);
    else { slot = oldest; dropSurface(slot); }
    slot->id = id;
    slot->obj = obj;
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(obj);
    slot->format = native_legacy_surface_format(obj);
    slot->fmt = formatOf(slot->format, native_legacy_surface_planes(obj));
    slot->width = uint32_t(native_legacy_surface_width(obj));
    slot->height = uint32_t(native_legacy_surface_height(obj));
    slot->stride = uint32_t(native_legacy_surface_stride(obj));
    slot->writable = write;
    if (!memory || slot->fmt == fmtNone) {
        IOLog("asoft-scaler: surface %u: format %#x planes %u (%ux%u) not handled\n", id, slot->format,
              native_legacy_surface_planes(obj), slot->width, slot->height);
        slot->used = nowUs();
        return slot;                          // kept, unmapped: the caller refuses the request
    }
    fresh = true;
    slot->map = memory->map(kIOMapAnywhere | kIOMapCopybackCache | (write ? 0 : kIOMapReadOnly));
    if (slot->map) {
        slot->length = slot->map->getLength();
        const uint64_t row = uint64_t(slot->width) * (slot->fmt == fmtHalf ? 8 : 4);
        if (slot->width && slot->height && row <= slot->stride && uint64_t(slot->height - 1) * slot->stride + row <= slot->length)
            slot->base = reinterpret_cast<uint8_t *>(slot->map->getVirtualAddress());
        else
            IOLog("asoft-scaler: surface %u: %ux%u stride %u does not fit its %llu bytes\n", id, slot->width, slot->height, slot->stride, slot->length);
    }
    slot->used = nowUs();
    return slot;
}

// One piece: the source rows it reads are cleaned and invalidated (the producer wrote them behind this view, so lines of
// the previous frame must not be reused), the rows are made, and they are cleaned to memory for whoever reads next.
void IOSurfaceAcceleratorParavirtClient::doStrip(unsigned index)
{
    Strip &s = strip[index];
    s.began = nowUs();
    if (!s.plan.transpose) {
        int32_t a, b;
        sourceRows(vAxis, s.first, s.limit, &a, &b);
        flushRange(s.source.base, s.sourceLength, uint64_t(a) * s.source.stride, uint64_t(b) * s.source.stride);
    }
    s.sourceDone = nowUs();
    rows(s.source, s.target, s.tables, s.plan, uAxis, vAxis, s.first, s.limit);
    s.rowsDone = nowUs();
    if (s.flushTarget)
        flushRange(s.target.base, s.targetLength, uint64_t(s.plan.dy + s.first) * s.target.stride,
                   uint64_t(s.plan.dy + s.limit) * s.target.stride);
    s.done = nowUs();
}

// Each piece beyond the worker's own has a thread. Thread calls do not do: thread_call_allocate() uses XNU's "high" group,
// which runs one call at a time, so the pieces ran in turn and the last began 4.4 ms after the copy had started (cmb9).
void IOSurfaceAcceleratorParavirtClient::startPieces()
{
    for (unsigned i = 1; i < strips; ++i) {
        pieceArg[i - 1] = { this, i };
        IOLockLock(stripLock);
        stripThreads++;
        IOLockUnlock(stripLock);
        thread_t t;
        if (kernel_thread_start(&IOSurfaceAcceleratorParavirtClient::pieceThread, &pieceArg[i - 1], &t) != KERN_SUCCESS) {
            IOLockLock(stripLock);
            stripThreads--;
            IOLockUnlock(stripLock);
            strips = i;
            break;
        }
        thread_deallocate(t);
    }
}

// Only with no copy running: by the worker on its way out. It returns when the piece threads no longer use this object.
void IOSurfaceAcceleratorParavirtClient::stopPieces()
{
    IOLockLock(stripLock);
    stripQuit = true;
    IOLockWakeup(stripLock, &stripPending, false);
    while (stripThreads) IOLockSleep(stripLock, &stripThreads, THREAD_UNINT);
    IOLockUnlock(stripLock);
}

void IOSurfaceAcceleratorParavirtClient::pieceThread(void *arg, wait_result_t)
{
    Piece *piece = static_cast<Piece *>(arg);
    piece->client->pieceRun(piece->index);
}

void IOSurfaceAcceleratorParavirtClient::pieceRun(unsigned index)
{
    IOLockLock(stripLock);
    for (;;) {
        if (stripPending & (1u << index)) {
            stripPending &= ~(1u << index);
            IOLockUnlock(stripLock);
            doStrip(index);
            IOLockLock(stripLock);
            if (!--stripsLeft) IOLockWakeup(stripLock, &stripsLeft, true);
        } else if (stripQuit) {
            break;
        } else {
            IOLockSleep(stripLock, &stripPending, THREAD_UNINT);
        }
    }
    if (!--stripThreads) IOLockWakeup(stripLock, &stripThreads, true);
    IOLockUnlock(stripLock);          // the last use of the object by this thread
}

void IOSurfaceAcceleratorParavirtClient::copy(const Image &source, const Image &target, const Tables &tables, const Plan &p,
                                              uint64_t sourceLength, uint64_t targetLength, bool flushTarget)
{
    const int32_t total = p.v1 - p.v0;
    if (total <= 0 || p.u1 <= p.u0) return;
    const uint64_t from = nowUs();
    // A turned copy reads every source row for every destination row: one piece, the whole source cleaned first.
    if (p.transpose) flushRange(source.base, sourceLength, 0, sourceLength);
    unsigned n = (p.transpose || total < 64) ? 1 : strips;
    const int32_t each = (total + int32_t(n) - 1) / int32_t(n);
    for (unsigned i = 0; i < n; ++i) {
        const int32_t first = p.v0 + int32_t(i) * each;
        strip[i] = { source, target, tables, p, sourceLength, targetLength, first, first + each > p.v1 ? p.v1 : first + each, flushTarget, 0, 0, 0, 0 };
    }
    if (n > 1) {
        IOLockLock(stripLock);
        stripsLeft = n - 1;
        stripPending = ((1u << n) - 1u) & ~1u;
        IOLockWakeup(stripLock, &stripPending, false);
        IOLockUnlock(stripLock);
    }
    doStrip(0);
    if (n > 1) {
        IOLockLock(stripLock);
        while (stripsLeft) IOLockSleep(stripLock, &stripsLeft, THREAD_UNINT);
        IOLockUnlock(stripLock);
    }
    uint64_t began = 0, source_ = 0, rows_ = 0, target_ = 0;
    for (unsigned i = 0; i < n; ++i) {
        const Strip &s = strip[i];
        if (s.began - from > began) began = s.began - from;
        if (s.sourceDone - s.began > source_) source_ = s.sourceDone - s.began;
        if (s.rowsDone - s.sourceDone > rows_) rows_ = s.rowsDone - s.sourceDone;
        if (s.done - s.rowsDone > target_) target_ = s.done - s.rowsDone;
    }
    statCopies++;
    statStartUs += began;
    statSourceUs += source_;
    statRowsUs += rows_;
    statTargetUs += target_;
    statCopyUs += nowUs() - from;
}

IOReturn IOSurfaceAcceleratorParavirtClient::process(Job &job)
{
    const uint8_t *req = job.req;
    const uint32_t srcId = rd32(req, 0x00), dstId = rd32(req, 0x04);
    const uint64_t options = rd64(req, 0x20);
    Surf *src = surface(srcId, false);
    Surf *dst = surface(dstId, true);
    const bool log = fullLogs < kFullLogs;
    if (log) {
        fullLogs++;
        IOLog("asoft-scaler: #%u src %u %ux%u fmt %#x stride %u rect %llx,%llx %llx x %llx | dst %u %ux%u fmt %#x stride %u rect %d,%d %ux%u | options %#llx | "
              "events src %u wait %llu signal %llu, dst %u wait %llu signal %llu | fill %d,%d %ux%u rgba %u,%u,%u,%u\n",
              fullLogs, srcId, src ? src->width : 0u, src ? src->height : 0u, src ? src->format : 0u, src ? src->stride : 0u,
              rd64(req, 0x28), rd64(req, 0x30), rd64(req, 0x38), rd64(req, 0x40),
              dstId, dst ? dst->width : 0u, dst ? dst->height : 0u, dst ? dst->format : 0u, dst ? dst->stride : 0u,
              int32_t(rd32(req, 0x60)), int32_t(rd32(req, 0x64)), rd32(req, 0x68), rd32(req, 0x6c), options,
              rd32(req, 0x78), rd64(req, 0x80), rd64(req, 0x88), rd32(req, 0x90), rd64(req, 0x98), rd64(req, 0xa0),
              int32_t(rd32(req, 0xac)), int32_t(rd32(req, 0xb0)), rd32(req, 0xb4), rd32(req, 0xb8), rd32(req, 0xc0), rd32(req, 0xc4),
              rd32(req, 0xc8), rd32(req, 0xbc));
    }
    IOReturn status = kIOReturnSuccess;
    const bool wantScale = srcId != 0;           // no source: a fill alone
    const bool srcOk = src && src->base && src->fmt != fmtNone;
    if (!dst || !dst->base || dst->fmt == fmtNone || (wantScale && !srcOk)) {
        status = kIOReturnNotFound;
    } else {
        const uint64_t waitFrom = nowUs();
        if (wantScale && !waitEvent(job.srcEvent, rd64(req, 0x80), 100)) statSrcTimeouts++;
        if (!waitEvent(job.dstEvent, rd64(req, 0x98), 100)) statDstTimeouts++;
        statWaitUs += nowUs() - waitFrom;
        const uint64_t order = droidvm_virtgpu_submitted();
        if (wantScale) waitGpu(order);
        const unsigned xf = unsigned(options & 7);
        if (options & 0x38) {
            status = kIOReturnUnsupported;
            static unsigned seen;
            if (seen++ < 10) IOLog("asoft-scaler: transform bits %#llx not handled\n", options & 0x3f);
        } else {
            const Image target = { dst->base, dst->width, dst->height, dst->stride, dst->fmt };
            const Tables tables = { gHalfCode, gCodeHalf };
            if (options & 0x40000000) fill(target, tables, 0, 0, int32_t(dst->width), int32_t(dst->height), 0xff000000u);   // ZeroFill
            if (options & 0x10000000) {                                                                           // BorderFill
                auto channel = [&](unsigned at) { const uint32_t v = rd32(req, at); return v > 255 ? (v >> 8) & 0xff : v; };
                const uint32_t argb = 0xff000000u | (channel(0xc0) << 16) | (channel(0xc4) << 8) | channel(0xc8);
                fill(target, tables, int32_t(rd32(req, 0xac)), int32_t(rd32(req, 0xb0)), int32_t(rd32(req, 0xb4)), int32_t(rd32(req, 0xb8)), argb);
            }
            const bool filled = (options & 0x50000000) != 0;
            if (wantScale) {
                const Image source = { src->base, src->width, src->height, src->stride, src->fmt };
                Box16 from;
                Box to;
                rectangles(req, source, target, &from, &to);
                if (log) IOLog("asoft-scaler: #%u copies %lld,%lld %lldx%lld to %d,%d %dx%d%s\n", fullLogs, from.x >> 16, from.y >> 16,
                               from.w >> 16, from.h >> 16, to.x, to.y, to.w, to.h, rd64(req, 0x08) ? "" : " (synchronous)");
                Plan p;
                if (!plan(source, target, from, to, xf, nearest || (options & 0x80), uAxis, vAxis, int32_t(kMaxDim), &p))
                    status = kIOReturnBadArgument;
                else {
                    copy(source, target, tables, p, src->length, dst->length, !filled);
                    if (droidvm_virtgpu_submitted() != order) statGpuDuring++;
                }
            }
            // The destination was written through a cacheable view: cleaned to memory for whoever reads the surface next. The
            // copy cleans its own rows; a fill (or a request without a source) writes elsewhere too.
            if (status == kIOReturnSuccess && (filled || !wantScale)) flushRange(dst->base, dst->length, 0, dst->length);
        }
    }
    if (status != kIOReturnSuccess) {
        static unsigned seen;
        if (seen++ < 40) IOLog("asoft-scaler: request refused: status %#x (src %u dst %u options %#llx)\n", unsigned(status), srcId, dstId, options);
    }
    // Both events are signalled whatever happened: WindowServer waits on them.
    if (job.srcEvent && rd64(req, 0x88)) asoft_iosurface_event_signal(job.srcEvent, rd64(req, 0x88));
    if (job.dstEvent && rd64(req, 0xa0)) asoft_iosurface_event_signal(job.dstEvent, rd64(req, 0xa0));
    return status;
}

int gStage;     // 1 classes registered, 2 service published

}   // namespace asoft_scaler

using namespace asoft_scaler;

// Called from the display's late probe, on the board's late-start thread (class registration and kext loads run one after the other).
extern "C" void asoft_scaler_attach(void)
{
    if (gStage) return;
    uint32_t enabled = 1;
    PE_parse_boot_argn("asoft-scaler", &enabled, sizeof enabled);
    if (!enabled) {
        IOLog("asoft-scaler: off (boot argument asoft-scaler=0)\n");
        return;
    }
    void *module = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!module) {
        IOLog("asoft-scaler: the kernel's module could not be opened for class registration\n");
        return;
    }
    asoft_scaler_static_init();
    if (OSMetaClass::postModLoad(module)) {
        IOLog("asoft-scaler: the classes did not register\n");
        return;
    }
    gStage = 1;
    IOService *resources = IOService::getResourceService();
    AppleM2ScalerParavirtDriver *driver = OSTypeAlloc(AppleM2ScalerParavirtDriver);
    if (!driver || !resources || !driver->init() || !driver->attach(resources)) {
        OSSafeReleaseNULL(driver);
        IOLog("asoft-scaler: the service could not be made\n");
        return;
    }
    if (!driver->start(resources)) {
        driver->detach(resources);
        driver->release();
        IOLog("asoft-scaler: the service did not start\n");
        return;
    }
    driver->release();
    gStage = 2;
    IOLog("asoft-scaler: AppleM2ScalerParavirtDriver published (WindowServer only)\n");
}
