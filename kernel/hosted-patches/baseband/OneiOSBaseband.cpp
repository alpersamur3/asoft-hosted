// SPDX-License-Identifier: MIT
// OneiOS, hosted kernel: the baseband CommCenter's libraries open (step one: load, find the driver, open the QMI channels
// and exchange QMUX frames with the host's proxy, every call traced).
//
// What user space looks for (24A446, libIOABP.dylib / libPCITransport.dylib / libTelephonyBasebandDynamic.dylib; the
// selectors below are read from libIOABP's disassembly, each one's place is in README.md):
//   AppleBaseband                 IOServiceMatching of libTelephonyBasebandDynamic: power, reset, device id (user client)
//   AppleBasebandPCIControl       property `bootstage`; the control user client; general-interest messages are the events
//   AppleBasebandPCIInterface     one per interface, property ABPInterfaceProtocol = the interface's name (qmux1, qmux2,
//                                 diag ...); IOABPClass::start_nl matches by that property
// Every interface is a frame pipe to the host (drivers/bridge, OB_CH_BASEBAND): what a read returns is one QMUX frame, what a
// write sends is one frame. Only qmux1 and qmux2 are served by the host's proxy; the others open, and read nothing.
//
// Every user-client call, match, open, close, byte count to and from the host is logged with the prefix "ONEIOS BB:",
// the first 64 of each kind verbatim and then at powers of two. asoft-baseband=0 leaves it all out (default on when the
// host announces a baseband); asoft-baseband-boot=1 also publishes the boot-image interfaces (pbl, rom, sahara, boot).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSSymbol.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include "oneios_bridge.h"

extern "C" {
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
}

extern kmod_info_t g_kernel_kmod_info;
extern "C" void oneios_late_init_baseband(void) __asm__("__GLOBAL__sub_I_OneiOSBaseband.cpp");
extern "C" void proc_selfname(char *buf, int size);

extern "C" {
// 1 classes registered, 2 services published, 3 host answered; 0x40 switched off, 0x80 | n failed at step n.
volatile uint32_t oneios_baseband_stage;
volatile uint64_t oneios_baseband_counts[6];   // calls, bytes to host, frames to host, frames from host, bytes from host, dropped
void oneios_baseband_start(void);
}

#define BB_LOG(...) IOLog("ASOFT BB: " __VA_ARGS__)

class AppleBasebandPCIInterface;

namespace {

constexpr uint32_t kMessageControlEvent = 0xe3ff8100;     // libIOABP: IOABPControlClass::generalInterestCallback's message type
constexpr uint32_t kMessageInterfaceEvent = 0xe3ff8101;    // IOABPClass::notificationCallback's
constexpr uint32_t kStageAMSS = 3;                        // GUESS: the control service's `bootstage` for mission mode; user space only
                                                          // asks "< 2" (TelephonyBasebandControllerIsBootStageDownABP)
// kMaxQueue: frames from the host that wait for CommCenter's next read. The proxy hands each of the modem's indications to
// every client that shares its endpoint, so one NAS indication at the start is 17 frames, and four of them came within
// 3 ms of each other (S25 Ultra, 2026-11-17 14:37): 64 waiting frames overflowed, a CTL answer (Get Client ID, txid 80)
// was dropped, CommCenter reset the baseband after its 25 s timeout ("ATCS_TIMEOUT on message for svc=0 client=0"),
// and every reset after it re-ran the SIM setup (Settings opened by CommCenter every 20 s). Every session before had
// 64-65 frames waiting at that moment. A frame is allocated only while it waits; the table is 8 KiB (the object has to stay
// under OSObject's 16 KiB).
constexpr unsigned kMaxQueue = 512, kMaxPending = 8, kMaxFrame = OB_BB_MAX_FRAME;

// ---- tracing -------------------------------------------------------------------------------------------------------
enum { kClsPlatform, kClsControl, kClsInterface, kClsCount };
const char *const kClsName[kClsCount] = { "AppleBasebandUserClient", "AppleBasebandPCIControlUserClient", "AppleBasebandPCIUserClient" };
uint32_t gSeen[kClsCount][40];

bool loud(uint32_t *counter)
{
    const uint32_t n = __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
    return n <= 64 || (n & (n - 1)) == 0;
}

void trace_call(unsigned cls, const char *proc, const char *iface, uint32_t selector, IOExternalMethodArguments *a, IOReturn ret, const char *note)
{
    __atomic_add_fetch(&oneios_baseband_counts[0], 1, __ATOMIC_RELAXED);
    if (!loud(&gSeen[cls][selector < 40 ? selector : 39])) {
        return;
    }
    const uint64_t *in = a->scalarInput;
    BB_LOG("%s[%s] %s%s%s sel %u async %d: in %u scalars (%llx %llx %llx %llx) struct %u%s, out %u scalars, struct %u -> 0x%x%s%s\n", proc, kClsName[cls], iface ? "if " : "",
        iface ? iface : "", iface ? "" : "", selector, a->asyncWakePort != MACH_PORT_NULL, a->scalarInputCount,
        a->scalarInputCount > 0 ? in[0] : 0, a->scalarInputCount > 1 ? in[1] : 0, a->scalarInputCount > 2 ? in[2] : 0, a->scalarInputCount > 3 ? in[3] : 0,
        a->structureInputDescriptor ? (uint32_t)a->structureInputDescriptor->getLength() : a->structureInputSize, a->structureInputDescriptor ? " (descriptor)" : "",
        a->scalarOutputCount, a->structureOutputDescriptor ? (uint32_t)a->structureOutputDescriptorSize : a->structureOutputSize, ret, note ? " " : "", note ? note : "");
}

// The user client's async reference, kept for a completion that comes later.
struct AsyncRef {
    io_user_reference_t ref[8];
    uint32_t count;
};
bool take_async(IOExternalMethodArguments *a, AsyncRef *out)
{
    if (a->asyncWakePort == MACH_PORT_NULL || a->asyncReference == nullptr || a->asyncReferenceCount == 0 || a->asyncReferenceCount > 8) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->count = a->asyncReferenceCount;
    memcpy(out->ref, a->asyncReference, a->asyncReferenceCount * sizeof(io_user_reference_t));
    return true;
}
// sendAsyncResult64 is protected: a nested helper of a subclass may call it.
struct AsyncSender : public IOUserClient {
    static IOReturn send(io_user_reference_t *ref, IOReturn result, io_user_reference_t *args, uint32_t n)
    {
        return IOUserClient::sendAsyncResult64(ref, result, args, n);
    }
};
// callback(refcon, result, args...): the arguments are what the library's completion functions take after the status.
void finish(AsyncRef *r, IOReturn result, const uint64_t *args, uint32_t n)
{
    io_user_reference_t values[4] = {};
    for (uint32_t i = 0; i < n && i < 4; i++) {
        values[i] = args[i];
    }
    IOReturn rc = AsyncSender::send(r->ref, result, values, n);
    if (rc != kIOReturnSuccess) {
        BB_LOG("completion not delivered: 0x%x\n", rc);
    }
}

// The bridge: one listener for the channel, the interfaces by number.
AppleBasebandPCIInterface *gIf[24];
IOService *gControl;
volatile uint32_t gLink, gStage, gHostStates;

}  // namespace

// ---- AppleBaseband: power, reset, device id --------------------------------------------------------------------------
class AppleBaseband : public IOService {
    OSDeclareDefaultStructors(AppleBaseband);
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    void event(uint32_t n, const char *name);
};
OSDefineMetaClassAndStructors(AppleBaseband, IOService);

class AppleBasebandUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleBasebandUserClient);
    char fProc[32];
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleBasebandUserClient, IOUserClient);

// ---- AppleBasebandPCIControl ---------------------------------------------------------------------------------------------
class AppleBasebandPCIControl : public IOService {
    OSDeclareDefaultStructors(AppleBasebandPCIControl);
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    void setStage(uint32_t stage);
    void event(uint32_t kind, uint64_t a, uint64_t b);
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControl, IOService);

class AppleBasebandPCIControlUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleBasebandPCIControlUserClient);
    char fProc[32];
    bool fOpen;
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControlUserClient, IOUserClient);

// ---- AppleBasebandPCIInterface -------------------------------------------------------------------------------------------
class AppleBasebandPCIUserClient;
class AppleBasebandPCIInterface : public IOService {
    OSDeclareDefaultStructors(AppleBasebandPCIInterface);
public:
    uint32_t fIface;
    char fName[16];
    IOLock *fLock;
    AppleBasebandPCIUserClient *fOwner;          // the client that opened it last: frames go to it
    struct { uint8_t *data; uint32_t size; } fQueue[kMaxQueue];
    unsigned fHead, fCount, fDeepest;            // fDeepest: the most frames that waited at once (logged as it grows)
    struct Pending { IOMemoryDescriptor *md; uint64_t size; AsyncRef ref; } fPending[kMaxPending];
    unsigned fNPending;

    bool setup(uint32_t iface, const char *name);
    void free(void) APPLE_KEXT_OVERRIDE;
    bool matchPropertyTable(OSDictionary *table, SInt32 *score) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    void deliver(const uint8_t *frame, uint32_t length);        // from the host
    IOReturn queueRead(IOMemoryDescriptor *md, uint64_t size, const AsyncRef &ref);
    void abortReads(IOReturn why);
    bool takeFrame(uint8_t *out, uint32_t *length);             // a queued frame, for a sync read
};
OSDefineMetaClassAndStructors(AppleBasebandPCIInterface, IOService);

class AppleBasebandPCIUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleBasebandPCIUserClient);
public:
    char fProc[32];
    task_t fTask;
    AppleBasebandPCIInterface *fInterface;
    bool fOpen;
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) APPLE_KEXT_OVERRIDE;
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
    IOReturn doExternal(uint32_t selector, IOExternalMethodArguments *args, const char **note);
};
OSDefineMetaClassAndStructors(AppleBasebandPCIUserClient, IOUserClient);

// ===================================================================================================================
// The platform service
// ===================================================================================================================
IOReturn
AppleBaseband::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    char name[32] = "";
    proc_selfname(name, sizeof(name));
    AppleBasebandUserClient *client = OSTypeAlloc(AppleBasebandUserClient);
    if (client == nullptr || !client->initWithTask(owningTask, securityID, type, properties)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoMemory;
    }
    if (!client->attach(this) || !client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    BB_LOG("%s opens AppleBaseband (user client type %u)\n", name, (unsigned)type);
    return kIOReturnSuccess;
}

// The interest messages libTelephonyBasebandDynamic's _TelephonyBasebandEventCallback takes (read from its jump table, 24A446): the
// message type is 0xe3ff8000 + n: 0 reset detected, 1 baseband alive, 2 powering down, 3 powered on, 4 baseband down, 5 baseband up,
// 6 PCI Cpl, 7 wake asserted, 8 wake deasserted, 9 PCIAER, 10 PCI link down, 11 PCI bad request, 12 OCP read ready, 13 coredump
// ready, 14 OCP write, 15 billboard ready, 16 GNSS wake ack, 17 GNSS trap ack. The argument is not read yet: none is sent.
void
AppleBaseband::event(uint32_t n, const char *name)
{
    BB_LOG("AppleBaseband: event 0xe3ff%04x (%s) to the registered clients\n", 0x8000 + n, name);
    messageClients(0xe3ff8000u + n, nullptr, 0);
}

bool
AppleBasebandUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
    proc_selfname(fProc, sizeof(fProc));
    return IOUserClient::initWithTask(owningTask, securityID, type, properties);
}

IOReturn
AppleBasebandUserClient::clientClose(void)
{
    BB_LOG("%s closes AppleBaseband\n", fProc);
    terminate();
    return kIOReturnSuccess;
}

// libTelephonyBasebandDynamic's _TelephonyBasebandControllerCallMethod: power on, reset, powercycle, state, properties, the
// SPMI, PPM, GNSS ones: selectors 0x00..0x34 (the numbers read from the callers' `mov w1, #n`, see README.md). Their shapes are
// not read: every selector answers success with zeros for every output the caller made room for, and the call is traced.
// Selector 0x34 (GetBasebandDeviceID, "Baseband device ID = %llu") answers 1.
// The selectors, by the wrapper that passes each as `w1` to CallMethod (a scalar call: IOConnectCallScalarMethod with an input array
// and an output array) in libTelephonyBasebandDynamic 24A446; 15 is the self-identification (a 64-byte structure, a name string).
static const struct { uint32_t sel; const char *name; } kSel[] = {
    { 0x00, "ForceResetModem/ResetModem" }, { 0x01, "PowerOnModem" }, { 0x02, "EnableModemMux" }, { 0x03, "GetReset" },
    { 0x06, "PowercycleModem" }, { 0x08, "EnableModemVBUS" }, { 0x0b, "GetPMUExtOn/ResetModem" }, { 0x0f, "SelfIdentify(struct 64)" },
    { 0x12, "PollGPIO/GetResetReq" }, { 0x13, "SetModemCoredumpGPIO" }, { 0x14, "APTimeSync" }, { 0x16, "SetManagerState" },
    { 0x17, "GetManagerState" }, { 0x1a, "GetBasebandState" }, { 0x1b, "SetBasebandState" }, { 0x1c, "GetBasebandProperty" },
    { 0x1d, "SetBasebandProperty" }, { 0x20, "ClearFreqListExt" }, { 0x22, "RemoveFreqListExt" }, { 0x23, "ResetSPMI" },
    { 0x2a, "GetCoredumpReadyStatus" }, { 0x2b, "CrashModemWithSPMI" }, { 0x2d, "GNSSTrigger" }, { 0x2e, "PowerDebugUnblock" },
    { 0x31, "SetCPMSBudgetPolicy" }, { 0x33, "GetPPMBudget" }, { 0x34, "GetBasebandDeviceID" },
};
static const char *sel_name(uint32_t sel)
{
    for (const auto &e : kSel) {
        if (e.sel == sel) {
            return e.name;
        }
    }
    return "?";
}

// State the library reads back (shapes read from the wrappers: Get* has no input and one scalar out, Set* one scalar in and none out):
// 0x16/0x17 manager state, 0x1b/0x1a baseband state. The sequence seen on a PC boot is SetManagerState(3), (0), later (1), so they are
// stored as given. GetReset (3): the library reads one scalar and says "in reset" when it is not 0 (0 = out of reset).
static volatile uint64_t gManagerState, gBasebandState;

IOReturn
AppleBasebandUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *)
{
    for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
        args->scalarOutput[i] = 0;
    }
    char note[96];
    snprintf(note, sizeof(note), "%s", sel_name(selector));
    const uint64_t in0 = args->scalarInputCount > 0 ? args->scalarInput[0] : 0;
    switch (selector) {
    case 0x34:
        if (args->scalarOutputCount > 0) {
            args->scalarOutput[0] = 1;
        }
        break;
    case 0x16:
        gManagerState = in0;
        break;
    case 0x17:
        if (args->scalarOutputCount > 0) {
            args->scalarOutput[0] = gManagerState;
        }
        break;
    case 0x1b:
        gBasebandState = in0;
        break;
    case 0x1a:
        if (args->scalarOutputCount > 0) {
            args->scalarOutput[0] = gBasebandState;
        }
        break;
    default:
        break;
    }
    if (selector == 0x0f && args->structureInputDescriptor == nullptr && args->structureInput != nullptr) {
        char who[65] = "";
        memcpy(who, args->structureInput, args->structureInputSize < 64 ? args->structureInputSize : 64);
        who[64] = 0;
        snprintf(note, sizeof(note), "SelfIdentify \"%.40s\"", who);
    }
    if (args->structureOutputDescriptor == nullptr && args->structureOutput != nullptr && args->structureOutputSize != 0) {
        bzero(args->structureOutput, args->structureOutputSize);
    }
    if (args->scalarOutputCount > 0) {
        char more[40];
        snprintf(more, sizeof(more), " out0=%llu", (unsigned long long)args->scalarOutput[0]);
        strlcat(note, more, sizeof(note));
    }
    trace_call(kClsPlatform, fProc, nullptr, selector, args, kIOReturnSuccess, note);
    // GUESS: PowerOnModem is followed by the interest messages powered on, up, alive (libTelephonyBasebandDynamic's event callback
    // takes them; their trigger in the real driver is not read).
    AppleBaseband *provider = OSDynamicCast(AppleBaseband, getProvider());
    if (provider != nullptr && selector == 1) {
        provider->event(3, "powered on");
        provider->event(5, "baseband up");
        provider->event(1, "baseband alive");
    }
    // ResetModem: the reset is reported, then the modem alive again (it never went down; the host's link stays up). Without them
    // ABM's ResetDetection keeps the "Baseband Crash Recovery" entry it stored for this reset; the next boot adds it again,
    // which signals the stored one, and BootModule takes that for a crash: "** baseband crash detected", another reset, every
    // ~20 s for the rest of the session (S25 Ultra, 2026-11-17: 82 resets after one lost answer). GUESS: the real driver sends
    // reset detected when the modem goes down and alive when it is back; here both come at once.
    if (provider != nullptr && selector == 0) {
        provider->event(0, "reset detected");
        provider->event(1, "baseband alive");
    }
    return kIOReturnSuccess;
}

// ===================================================================================================================
// The control service
// ===================================================================================================================
IOReturn
AppleBasebandPCIControl::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    char name[32] = "";
    proc_selfname(name, sizeof(name));
    AppleBasebandPCIControlUserClient *client = OSTypeAlloc(AppleBasebandPCIControlUserClient);
    if (client == nullptr || !client->initWithTask(owningTask, securityID, type, properties)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoMemory;
    }
    if (!client->attach(this) || !client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    BB_LOG("%s opens AppleBasebandPCIControl (user client type %u)\n", name, (unsigned)type);
    return kIOReturnSuccess;
}

void
AppleBasebandPCIControl::setStage(uint32_t stage)
{
    OSNumber *n = OSNumber::withNumber(stage, 32);
    if (n != nullptr) {
        setProperty("bootstage", n);
        n->release();
    }
    BB_LOG("control: bootstage property now %u\n", stage);
}

// The message libIOABP's generalInterestCallback hands to the client's event block: type 0xe3ff8100, the argument a struct
// { u32 kind; u32 pad; u64 a; u64 b } (it loads w1 = [arg], x2 = [arg+8], x3 = [arg+16]). The kinds are abpErrorType values
// (the library prints them with getABPErrorTypeString): none is sent yet; this is the way for one.
void
AppleBasebandPCIControl::event(uint32_t kind, uint64_t a, uint64_t b)
{
    struct { uint32_t kind, pad; uint64_t a, b; } message = { kind, 0, a, b };
    BB_LOG("control: event kind %u (%llx %llx) to the registered clients\n", kind, a, b);
    messageClients(kMessageControlEvent, &message, sizeof(message));
}

bool
AppleBasebandPCIControlUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
    proc_selfname(fProc, sizeof(fProc));
    fOpen = false;
    return IOUserClient::initWithTask(owningTask, securityID, type, properties);
}

IOReturn
AppleBasebandPCIControlUserClient::clientClose(void)
{
    BB_LOG("%s closes the control client\n", fProc);
    terminate();
    return kIOReturnSuccess;
}

// IOABPControlClass: 0 open (1 scalar), 1 close, 2 readLogsAsync (async: (buffer, size, flag); held, never completed),
// 3 loggerTune (4 scalars: subsystem, index, arg1, arg2).
IOReturn
AppleBasebandPCIControlUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *)
{
    IOReturn ret = kIOReturnSuccess;
    const char *note = nullptr;
    switch (selector) {
    case 0: fOpen = true; note = "open"; break;
    case 1: fOpen = false; note = "close"; break;
    case 2:
        if (args->asyncWakePort == MACH_PORT_NULL) {
            ret = kIOReturnNotReady;                 // libIOABP: "no async port"
        }
        note = "readLogsAsync: held, never completed";
        break;
    case 3: note = "loggerTune: ignored"; break;
    default: ret = kIOReturnUnsupported; note = "unknown selector"; break;
    }
    trace_call(kClsControl, fProc, nullptr, selector, args, ret, note);
    return ret;
}

// ===================================================================================================================
// The interfaces
// ===================================================================================================================
bool
AppleBasebandPCIInterface::setup(uint32_t iface, const char *name)
{
    // init() first: setProperty on an IOService whose init has not run dereferences its (still null) property table. This was
    // the first phone session's panic (a translation fault in IORegistryEntry::setProperty, called from here).
    if (!init()) {
        return false;
    }
    fIface = iface;
    fHead = fCount = fDeepest = 0;
    strlcpy(fName, name, sizeof(fName));
    fLock = IOLockAlloc();
    if (fLock == nullptr) {
        return false;
    }
    OSString *protocol = OSString::withCString(name);
    OSNumber *unit = OSNumber::withNumber((uint64_t)0, 32);
    if (protocol == nullptr || unit == nullptr) {
        OSSafeReleaseNULL(protocol);
        OSSafeReleaseNULL(unit);
        return false;
    }
    setProperty("ABPInterfaceProtocol", protocol);      // IOABPClass::start_nl's matching dictionary key (an interface's name)
    setProperty("ABPInterfaceUnit", unit);              // the kext has the key; the value is a guess (0)
    protocol->release();
    unit->release();
    return true;
}

// libIOABP's matching dictionary is IOServiceMatching("AppleBasebandPCIInterface") plus a top-level ABPInterfaceProtocol (and
// maybe ABPInterfaceUnit): IOKit ignores top-level keys it does not know, so without this every lookup matched every interface
// and all of CommCenter's channels landed on the first one (PC boot of 2026-11-15: qmux1 and qmux2 both opened "dpl").
bool
AppleBasebandPCIInterface::matchPropertyTable(OSDictionary *table, SInt32 *score)
{
    if (!IOService::matchPropertyTable(table, score)) {
        return false;
    }
    return compareProperty(table, "ABPInterfaceProtocol") && compareProperty(table, "ABPInterfaceUnit");
}

void
AppleBasebandPCIInterface::free(void)
{
    abortReads(kIOReturnAborted);
    if (fLock != nullptr) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    IOService::free();
}

IOReturn
AppleBasebandPCIInterface::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    char name[32] = "";
    proc_selfname(name, sizeof(name));
    AppleBasebandPCIUserClient *client = OSTypeAlloc(AppleBasebandPCIUserClient);
    if (client == nullptr || !client->initWithTask(owningTask, securityID, type, properties)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoMemory;
    }
    client->fInterface = this;
    if (!client->attach(this) || !client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    BB_LOG("%s opens interface %s (user client type %u)\n", name, fName, (unsigned)type);
    return kIOReturnSuccess;
}

IOReturn
AppleBasebandPCIInterface::queueRead(IOMemoryDescriptor *md, uint64_t size, const AsyncRef &ref)
{
    IOLockLock(fLock);
    if (fCount > 0) {                                    // a frame was waiting: complete at once
        uint8_t *data = fQueue[fHead].data;
        uint32_t length = fQueue[fHead].size;
        fHead = (fHead + 1) % kMaxQueue;
        fCount--;
        IOLockUnlock(fLock);
        uint32_t n = length < size ? length : (uint32_t)size;
        md->writeBytes(0, data, n);
        IOFreeData(data, length);
        md->complete();
        md->release();
        AsyncRef copy = ref;
        uint64_t arg = n;
        finish(&copy, length > size ? kIOReturnOverrun : kIOReturnSuccess, &arg, 1);
        return kIOReturnSuccess;
    }
    if (fNPending == kMaxPending) {
        IOLockUnlock(fLock);
        return kIOReturnNoResources;
    }
    fPending[fNPending++] = { md, size, ref };
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

void
AppleBasebandPCIInterface::abortReads(IOReturn why)
{
    if (fLock == nullptr) {
        return;
    }
    IOLockLock(fLock);
    Pending list[kMaxPending];
    unsigned n = fNPending;
    memcpy(list, fPending, n * sizeof(Pending));
    fNPending = 0;
    IOLockUnlock(fLock);
    for (unsigned i = 0; i < n; i++) {
        uint64_t zero = 0;
        list[i].md->complete();
        list[i].md->release();
        finish(&list[i].ref, why, &zero, 1);
    }
}

bool
AppleBasebandPCIInterface::takeFrame(uint8_t *out, uint32_t *length)
{
    bool got = false;
    IOLockLock(fLock);
    if (fCount > 0) {
        uint32_t n = fQueue[fHead].size < *length ? fQueue[fHead].size : *length;
        memcpy(out, fQueue[fHead].data, n);
        IOFreeData(fQueue[fHead].data, fQueue[fHead].size);
        fHead = (fHead + 1) % kMaxQueue;
        fCount--;
        *length = n;
        got = true;
    }
    IOLockUnlock(fLock);
    return got;
}

// On the bridge's worker thread: one frame from the host. One frame per read; with none pending it waits in the queue.
void
AppleBasebandPCIInterface::deliver(const uint8_t *frame, uint32_t length)
{
    __atomic_add_fetch(&oneios_baseband_counts[3], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&oneios_baseband_counts[4], length, __ATOMIC_RELAXED);
    IOLockLock(fLock);
    if (fNPending > 0) {
        Pending p = fPending[0];
        memmove(&fPending[0], &fPending[1], (fNPending - 1) * sizeof(Pending));
        fNPending--;
        IOLockUnlock(fLock);
        uint32_t n = length < p.size ? length : (uint32_t)p.size;
        p.md->writeBytes(0, frame, n);
        p.md->complete();
        p.md->release();
        uint64_t arg = n;
        if (loud(&gSeen[kClsInterface][38])) {
            BB_LOG("%s: frame of %u bytes from the host completes a read (%u taken)\n", fName, length, n);
        }
        finish(&p.ref, length > p.size ? kIOReturnOverrun : kIOReturnSuccess, &arg, 1);
        return;
    }
    if (fCount < kMaxQueue) {
        uint8_t *copy = (uint8_t *)IOMallocData(length ? length : 1);
        if (copy != nullptr) {
            memcpy(copy, frame, length);
            fQueue[(fHead + fCount) % kMaxQueue] = { copy, length };
            fCount++;
            const bool deeper = fCount > fDeepest;
            if (deeper) {
                fDeepest = fCount;
            }
            const unsigned waiting = fCount;
            IOLockUnlock(fLock);
            if (deeper && waiting >= 32 && waiting % 16 == 0) {
                BB_LOG("%s: %u frames from the host wait for a read (the most so far; room for %u)\n", fName, waiting, kMaxQueue);
            }
            if (loud(&gSeen[kClsInterface][37])) {
                BB_LOG("%s: frame of %u bytes from the host queued (no read pending)\n", fName, length);
            }
            return;
        }
    }
    IOLockUnlock(fLock);
    __atomic_add_fetch(&oneios_baseband_counts[5], 1, __ATOMIC_RELAXED);
    BB_LOG("%s: frame of %u bytes from the host dropped (queue full)\n", fName, length);
}

bool
AppleBasebandPCIUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
    proc_selfname(fProc, sizeof(fProc));
    fTask = owningTask;
    fOpen = false;
    fInterface = nullptr;
    return IOUserClient::initWithTask(owningTask, securityID, type, properties);
}

IOReturn
AppleBasebandPCIUserClient::clientClose(void)
{
    if (fInterface != nullptr) {
        BB_LOG("%s closes interface %s%s\n", fProc, fInterface->fName, fOpen ? " (it was open)" : "");
        if (fOpen) {
            fOpen = false;
            struct ob_bb_if m = { fInterface->fIface };
            oneios_bridge_send(OB_CH_BASEBAND, OB_BB_CLOSE, &m, sizeof(m));
        }
        if (fInterface->fOwner == this) {
            fInterface->fOwner = nullptr;
        }
        fInterface->abortReads(kIOReturnAborted);
    }
    terminate();
    return kIOReturnSuccess;
}

IOReturn
AppleBasebandPCIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *)
{
    const char *note = nullptr;
    IOReturn ret = fInterface != nullptr ? doExternal(selector, args, &note) : kIOReturnNotAttached;
    trace_call(kClsInterface, fProc, fInterface != nullptr ? fInterface->fName : "?", selector, args, ret, note);
    return ret;
}

// The selectors of IOABPClass (libIOABP, the `mov w1, #n` of each call):
//  0 open, 1 close, 2 write / writeAsync (scalars 0, 0 + struct in; async: scalars (buffer, size)), 3 read / readAsync (sync:
//  2 scalars, struct out; async: (buffer, size)), 4 sendImage(Async), 5 readRegister (1 scalar, struct out), 6 abortChannelAsync
//  (direction), 7 startChannelAsync (direction), 8 timeSyncAsync (domain, buffer, size), 9 mapMemoryAsync (region, buffer,
//  size), 10 unmapMemoryAsync (region), 11 registerTimeEvent (domain), 12 deregisterTimeEvent (domain).
// Completion callbacks get (refcon, result, args...): the number of args is the library's completion function's: 1 for
// read/write/timesync (bytes done), 2 for sendImage, 0 for the others.
IOReturn
AppleBasebandPCIUserClient::doExternal(uint32_t selector, IOExternalMethodArguments *args, const char **note)
{
    AppleBasebandPCIInterface *interface = fInterface;
    AsyncRef ref;
    const bool async = take_async(args, &ref);
    uint64_t one = 0;
    switch (selector) {
    case 0: {                                        // open
        fOpen = true;
        interface->fOwner = this;
        struct ob_bb_if m = { interface->fIface };
        oneios_bridge_send(OB_CH_BASEBAND, OB_BB_OPEN, &m, sizeof(m));
        *note = "open: host told";
        return kIOReturnSuccess;
    }
    case 1: {                                        // close
        fOpen = false;
        struct ob_bb_if m = { interface->fIface };
        oneios_bridge_send(OB_CH_BASEBAND, OB_BB_CLOSE, &m, sizeof(m));
        *note = "close: host told";
        return kIOReturnSuccess;
    }
    case 2: {                                        // write
        uint8_t message[sizeof(struct ob_bb_if) + kMaxFrame];
        uint32_t size = 0;
        struct ob_bb_if header = { interface->fIface };
        memcpy(message, &header, sizeof(header));
        IOMemoryDescriptor *md = nullptr;
        if (async) {
            if (args->scalarInputCount < 2 || args->scalarInput[1] > kMaxFrame) {
                *note = "write: bad scalars or frame too large";
                return kIOReturnBadArgument;
            }
            size = (uint32_t)args->scalarInput[1];
            md = IOMemoryDescriptor::withAddressRange(args->scalarInput[0], size, kIODirectionOut, fTask);
            if (md == nullptr || md->prepare() != kIOReturnSuccess) {
                OSSafeReleaseNULL(md);
                *note = "write: the user buffer cannot be mapped";
                return kIOReturnVMError;
            }
            md->readBytes(0, message + sizeof(header), size);
            md->complete();
            md->release();
        } else if (args->structureInputDescriptor != nullptr) {
            size = (uint32_t)args->structureInputDescriptor->getLength();
            if (size > kMaxFrame) {
                *note = "write: frame too large";
                return kIOReturnMessageTooLarge;
            }
            args->structureInputDescriptor->readBytes(0, message + sizeof(header), size);
        } else {
            size = args->structureInputSize;
            if (size > kMaxFrame) {
                *note = "write: frame too large";
                return kIOReturnMessageTooLarge;
            }
            memcpy(message + sizeof(header), args->structureInput, size);
        }
        int rc = oneios_bridge_send(OB_CH_BASEBAND, OB_BB_DATA, message, sizeof(header) + size);
        __atomic_add_fetch(&oneios_baseband_counts[1], size, __ATOMIC_RELAXED);
        __atomic_add_fetch(&oneios_baseband_counts[2], 1, __ATOMIC_RELAXED);
        if (rc != 0) {
            *note = "write: the bridge refused (queue full or not up)";
            return kIOReturnNoResources;
        }
        if (async) {
            one = size;
            finish(&ref, kIOReturnSuccess, &one, 1);
        }
        *note = async ? "write: sent, completed" : "write: sent";
        return kIOReturnSuccess;
    }
    case 3: {                                        // read
        if (async) {
            if (args->scalarInputCount < 2 || args->scalarInput[1] == 0 || args->scalarInput[1] > (1u << 20)) {
                *note = "read: bad scalars";
                return kIOReturnBadArgument;
            }
            IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(args->scalarInput[0], args->scalarInput[1], kIODirectionIn, fTask);
            if (md == nullptr || md->prepare() != kIOReturnSuccess) {
                OSSafeReleaseNULL(md);
                *note = "read: the user buffer cannot be mapped";
                return kIOReturnVMError;
            }
            IOReturn rc = interface->queueRead(md, args->scalarInput[1], ref);
            if (rc != kIOReturnSuccess) {
                md->complete();
                md->release();
                *note = "read: too many reads pending";
                return rc;
            }
            *note = "read: pending (or completed from the queue)";
            return kIOReturnSuccess;
        }
        // The sync read (libPCITransport: "client cannot issue read for async transport"): whatever is queued, else not ready.
        uint32_t room = args->structureOutputDescriptor != nullptr ? (uint32_t)args->structureOutputDescriptorSize : args->structureOutputSize;
        uint8_t message[kMaxFrame];
        if (room > kMaxFrame) {
            room = kMaxFrame;
        }
        if (!interface->takeFrame(message, &room)) {
            *note = "sync read: nothing queued";
            return kIOReturnNotReady;
        }
        if (args->structureOutputDescriptor != nullptr) {
            args->structureOutputDescriptor->writeBytes(0, message, room);
        } else {
            memcpy(args->structureOutput, message, room);
        }
        args->structureOutputSize = room;
        *note = "sync read: a queued frame";
        return kIOReturnSuccess;
    }
    case 4:                                          // sendImage / sendImageAsync: no firmware to send; accepted and dropped
        if (async) {
            uint64_t two[2] = { 0, 0 };
            finish(&ref, kIOReturnSuccess, two, 2);
        } else if (args->scalarOutputCount > 0) {
            args->scalarOutput[0] = 0;
        }
        *note = "sendImage: accepted, dropped (no boot images here)";
        return kIOReturnSuccess;
    case 5:                                          // readRegister: zeros
        if (args->structureOutputDescriptor == nullptr && args->structureOutput != nullptr) {
            bzero(args->structureOutput, args->structureOutputSize);
        }
        *note = "readRegister: zeros";
        return kIOReturnSuccess;
    case 6:                                          // abortChannelAsync(direction): 0 in? (abpDirection, kABPDirectionIn first)
        if (args->scalarInputCount > 0 && args->scalarInput[0] == 0) {
            interface->abortReads(kIOReturnAborted);
        }
        if (async) {
            finish(&ref, kIOReturnSuccess, nullptr, 0);
        }
        *note = "abortChannel: pending reads aborted if direction 0";
        return kIOReturnSuccess;
    case 7: case 9: case 10: case 11: case 12:       // start channel, map / unmap region, (de)register time event: succeed
        if (async) {
            finish(&ref, kIOReturnSuccess, nullptr, 0);
        }
        *note = "accepted (no effect)";
        return kIOReturnSuccess;
    case 8:                                          // timeSyncAsync(domain, buffer, size): the buffer is left as it is
        if (async) {
            one = args->scalarInputCount > 2 ? args->scalarInput[2] : 0;
            finish(&ref, kIOReturnSuccess, &one, 1);
        }
        *note = "timeSync: completed, buffer untouched";
        return kIOReturnSuccess;
    default:
        *note = "unknown selector";
        return kIOReturnUnsupported;
    }
}

// ===================================================================================================================
// The data interfaces: pdp_ip0 .. pdp_ip9
// ===================================================================================================================
// Each of CommCenter's packet contexts owns a network interface pdp_ip<N> (its DarwinPDPManager: "Cellular WAN: pdp_ip%d";
// with none: "Failed to create interface object: pdp_ip1"). On an iPhone the baseband's PCI driver makes them. Here they are
// raw-IP interfaces of the cellular family made with the BSD interface KPI: what the stack sends on pdp_ip<N> goes to the
// host as one OB_BB_PACKET with the unit, what the host sends for the unit comes in. Addresses, routes and DNS stay
// CommCenter's and configd's business (from the modem's answers over WDS), as on an iPhone.
namespace {

enum { kPdpMtu = 1500, kPdpMaxPacket = 2048 };
ifnet_t gPdp[OB_BB_DATA_UNITS];
uint32_t gPdpCounts[4];               // packets to the host, from the host, dropped on the way out, dropped on the way in

errno_t pdp_output(ifnet_t ifp, mbuf_t m)
{
    struct {
        struct ob_bb_packet header;
        uint8_t bytes[kPdpMaxPacket];
    } message;
    const size_t length = mbuf_pkthdr_len(m);
    bool sent = false;
    if (length != 0 && length <= sizeof(message.bytes) && mbuf_copydata(m, 0, length, message.bytes) == 0) {
        message.header.unit = ifnet_unit(ifp);
        sent = oneios_bridge_send(OB_CH_BASEBAND, OB_BB_PACKET, &message, (uint32_t)(sizeof(message.header) + length)) == 0;
    }
    mbuf_freem(m);
    if (sent) {
        ifnet_stat_increment_out(ifp, 1, (u_int32_t)length, 0);
        uint32_t n = __atomic_add_fetch(&gPdpCounts[0], 1, __ATOMIC_RELAXED);
        if (n <= 4) {
            BB_LOG("pdp_ip%u: packet %u to the host, %u bytes\n", ifnet_unit(ifp), n, (uint32_t)length);
        }
    } else {
        ifnet_stat_increment_out(ifp, 0, 0, 1);
        __atomic_add_fetch(&gPdpCounts[2], 1, __ATOMIC_RELAXED);
    }
    return 0;
}

// No link header: the protocol is the packet's version.
errno_t pdp_demux(ifnet_t, mbuf_t m, char *, protocol_family_t *protocol)
{
    uint8_t first = 0;
    if (mbuf_copydata(m, 0, 1, &first) != 0) {
        return ENOENT;
    }
    if ((first >> 4) == 4) {
        *protocol = PF_INET;
        return 0;
    }
    if ((first >> 4) == 6) {
        *protocol = PF_INET6;
        return 0;
    }
    return ENOENT;
}

errno_t pdp_add_proto(ifnet_t, protocol_family_t protocol, const struct ifnet_demux_desc *, u_int32_t)
{
    return protocol == PF_INET || protocol == PF_INET6 ? 0 : ENOPROTOOPT;
}

errno_t pdp_del_proto(ifnet_t, protocol_family_t)
{
    return 0;
}

errno_t pdp_ioctl(ifnet_t ifp, unsigned long command, void *data)
{
    switch (command) {
    case SIOCSIFMTU:
        return ifnet_set_mtu(ifp, (u_int32_t)static_cast<struct ifreq *>(data)->ifr_mtu);
    case SIOCSIFFLAGS:
        return 0;
    default:
        return EOPNOTSUPP;
    }
}

void pdp_detached(ifnet_t ifp)
{
    ifnet_release(ifp);
}

errno_t pdp_proto_input(ifnet_t, protocol_family_t protocol, mbuf_t m, char *)
{
    if (proto_input(protocol, m) != 0) {
        mbuf_freem(m);
    }
    return 0;
}

errno_t pdp_proto_pre_output(ifnet_t, protocol_family_t protocol, mbuf_t *, const struct sockaddr *, void *, char *frame_type, char *)
{
    memcpy(frame_type, &protocol, sizeof(protocol));
    return 0;
}

// The plumber of the cellular family (an iPhone's baseband driver registers one): IPv4 and IPv6 straight on the interface.
errno_t pdp_attach_proto(ifnet_t ifp, protocol_family_t protocol)
{
    struct ifnet_attach_proto_param param;
    bzero(&param, sizeof(param));
    param.input = pdp_proto_input;
    param.pre_output = pdp_proto_pre_output;
    errno_t result = ifnet_attach_protocol(ifp, protocol, &param);
    return result == EEXIST ? 0 : result;
}

void pdp_from_host(const uint8_t *payload, uint32_t length)
{
    struct ob_bb_packet header;
    memcpy(&header, payload, sizeof(header));
    const uint32_t size = length - (uint32_t)sizeof(header);
    ifnet_t ifp = header.unit < OB_BB_DATA_UNITS ? gPdp[header.unit] : nullptr;
    mbuf_t m = nullptr;
    if (ifp == nullptr || size == 0 || mbuf_allocpacket(MBUF_DONTWAIT, size, nullptr, &m) != 0) {
        __atomic_add_fetch(&gPdpCounts[3], 1, __ATOMIC_RELAXED);
        return;
    }
    if (mbuf_copyback(m, 0, size, payload + sizeof(header), MBUF_DONTWAIT) != 0) {
        mbuf_freem(m);
        __atomic_add_fetch(&gPdpCounts[3], 1, __ATOMIC_RELAXED);
        return;
    }
    mbuf_pkthdr_setlen(m, size);
    mbuf_pkthdr_setrcvif(m, ifp);
    mbuf_pkthdr_setheader(m, mbuf_data(m));
    struct ifnet_stat_increment_param stats;
    bzero(&stats, sizeof(stats));
    stats.packets_in = 1;
    stats.bytes_in = size;
    if (ifnet_input(ifp, m, &stats) != 0) {          // it has freed the packet
        __atomic_add_fetch(&gPdpCounts[3], 1, __ATOMIC_RELAXED);
        return;
    }
    uint32_t n = __atomic_add_fetch(&gPdpCounts[1], 1, __ATOMIC_RELAXED);
    if (n <= 4) {
        BB_LOG("pdp_ip%u: packet %u from the host, %u bytes\n", header.unit, n, size);
    }
}

void pdp_thread(void *, wait_result_t)
{
    // The interface KPI needs the BSD network stack, which comes up after the drivers' start: lo0 is the sign of it.
    ifnet_t lo = nullptr;
    for (unsigned waited = 0; ifnet_find_by_name("lo0", &lo) != 0; waited++) {
        if (waited == 1200) {
            BB_LOG("data interfaces: no lo0 after 120 s, none made\n");
            return;
        }
        IOSleep(100);
    }
    ifnet_release(lo);
    IOSleep(500);
    const errno_t v4 = proto_register_plumber(PF_INET, IFNET_FAMILY_CELLULAR, pdp_attach_proto, nullptr);
    const errno_t v6 = proto_register_plumber(PF_INET6, IFNET_FAMILY_CELLULAR, pdp_attach_proto, nullptr);
    unsigned made = 0;
    for (uint32_t unit = 0; unit < OB_BB_DATA_UNITS; unit++) {
        char id[16];
        snprintf(id, sizeof(id), "pdp_ip%u", unit);
        struct ifnet_init_params init;
        bzero(&init, sizeof(init));
        init.uniqueid = id;
        init.uniqueid_len = (u_int32_t)strlen(id);
        init.name = "pdp_ip";
        init.unit = unit;
        init.family = IFNET_FAMILY_CELLULAR;
        init.type = IFT_CELLULAR;
        init.output = pdp_output;
        init.demux = pdp_demux;
        init.add_proto = pdp_add_proto;
        init.del_proto = pdp_del_proto;
        init.ioctl = pdp_ioctl;
        init.detach = pdp_detached;
        ifnet_t ifp = nullptr;
        errno_t result = ifnet_allocate(&init, &ifp);
        if (result == 0) {
            (void)ifnet_set_mtu(ifp, kPdpMtu);
            (void)ifnet_set_addrlen(ifp, 0);
            (void)ifnet_set_hdrlen(ifp, 0);
            (void)ifnet_set_flags(ifp, IFF_MULTICAST | IFF_POINTOPOINT, 0xffff);
            result = ifnet_attach(ifp, nullptr);
            if (result == 0) {
                (void)ifnet_set_flags(ifp, IFF_RUNNING, IFF_RUNNING);
                gPdp[unit] = ifp;
                made++;
            } else {
                ifnet_release(ifp);
            }
        }
        if (result != 0) {
            BB_LOG("data interfaces: pdp_ip%u could not be made (%d)\n", unit, result);
        }
    }
    BB_LOG("data interfaces: pdp_ip0 .. pdp_ip%u, %u made; cellular plumbers IPv4 %d, IPv6 %d\n", (unsigned)OB_BB_DATA_UNITS - 1, made, v4, v6);
}

void pdp_start(void)
{
    thread_t thread;
    if (kernel_thread_start(pdp_thread, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        BB_LOG("data interfaces: no thread to make them from\n");
    }
}

}  // namespace

// ===================================================================================================================
// The bridge's messages and the start
// ===================================================================================================================
namespace {

void from_host(void *, uint16_t type, const uint8_t *payload, uint32_t length)
{
    if (type == OB_BB_DATA && length >= sizeof(struct ob_bb_if)) {
        struct ob_bb_if header;
        memcpy(&header, payload, sizeof(header));
        AppleBasebandPCIInterface *interface = header.iface < 24 ? gIf[header.iface] : nullptr;
        if (interface == nullptr) {
            BB_LOG("frame of %u bytes from the host for interface %u, which is not published: dropped\n", length - (uint32_t)sizeof(header), header.iface);
            return;
        }
        interface->deliver(payload + sizeof(header), length - (uint32_t)sizeof(header));
    } else if (type == OB_BB_PACKET && length > sizeof(struct ob_bb_packet)) {
        pdp_from_host(payload, length);
    } else if (type == OB_BB_STATE && length >= sizeof(struct ob_bb_state)) {
        struct ob_bb_state state;
        memcpy(&state, payload, sizeof(state));
        uint32_t before = gStage;
        gLink = state.link;
        gStage = state.stage;
        uint32_t n = __atomic_add_fetch(&gHostStates, 1, __ATOMIC_RELAXED);
        if (n <= 16 || state.stage != before) {
            BB_LOG("host state: link %u, stage %u%s\n", state.link, state.stage, state.stage != before ? " (changed)" : "");
        }
        if (gControl != nullptr && state.stage != before && before != 0) {
            static_cast<AppleBasebandPCIControl *>(gControl)->setStage(state.stage ? kStageAMSS : 0);
            static_cast<AppleBasebandPCIControl *>(gControl)->event(0, state.stage, state.link);
        }
    } else {
        BB_LOG("message type %u (%u bytes) from the host: not understood\n", type, length);
    }
}

struct IfRow {
    uint32_t iface;
    const char *name;
    bool boot;           // a boot-image interface: published only with asoft-baseband-boot=1
};
const IfRow kInterfaces[] = {
    { OB_BB_IF_QMUX1, "qmux1", false }, { OB_BB_IF_QMUX2, "qmux2", false }, { OB_BB_IF_DIAG, "diag", false }, { OB_BB_IF_REFS, "refs", false },
    { OB_BB_IF_ARI, "ari", false }, { OB_BB_IF_TRACE, "trace", false }, { OB_BB_IF_AT, "at", false }, { OB_BB_IF_DPL, "dpl", false },
    { OB_BB_IF_MEDIACTL, "mediactl", false }, { OB_BB_IF_VCOM, "vcom", false }, { OB_BB_IF_GNSS, "gnss", false }, { OB_BB_IF_QDSS, "qdss", false },
    { OB_BB_IF_TIMESYNC, "virtual_timesync", false }, { OB_BB_IF_BOOT_LOGGER, "boot_logger", false },
    { OB_BB_IF_PBL, "pbl", true }, { OB_BB_IF_ROM, "rom", true }, { OB_BB_IF_SAHARA, "sahara", true }, { OB_BB_IF_BOOT, "boot", true },
};

bool publish(IOService *service, IOService *parent, const char *what, bool inited = false)
{
    if (service == nullptr || (!inited && !service->init()) || !service->attach(parent)) {
        BB_LOG("%s: the service could not be made or attached\n", what);
        OSSafeReleaseNULL(service);
        return false;
    }
    if (!service->start(parent)) {
        service->detach(parent);
        BB_LOG("%s: the service did not start\n", what);
        service->release();
        return false;
    }
    service->registerService();
    service->release();
    return true;
}

// One line for the device-tree node launchd's CommCenter jobs are gated on, and one per property it carries.
void dump_node()
{
    IORegistryEntry *node = IORegistryEntry::fromPath("/baseband", gIODTPlane);
    if (node == nullptr) {
        BB_LOG("device tree: no /baseband node (launchd loads CommCenter-noncellular)\n");
        return;
    }
    BB_LOG("device tree: /baseband present (class %s)\n", node->getMetaClass()->getClassName());
    OSDictionary *props = node->dictionaryWithProperties();
    if (props != nullptr) {
        OSCollectionIterator *it = OSCollectionIterator::withCollection(props);
        while (it != nullptr) {
            OSSymbol *key = OSDynamicCast(OSSymbol, it->getNextObject());
            if (key == nullptr) {
                break;
            }
            OSObject *v = props->getObject(key);
            OSData *d = OSDynamicCast(OSData, v);
            char text[48] = "";
            if (d != nullptr) {
                const uint8_t *b = (const uint8_t *)d->getBytesNoCopy();
                for (unsigned i = 0; i < d->getLength() && i < 16; i++) {
                    snprintf(text + strlen(text), sizeof(text) - strlen(text), "%02x", b[i]);
                }
            }
            BB_LOG("device tree: /baseband %s (%u bytes) %s\n", key->getCStringNoCopy(), d ? (unsigned)d->getLength() : 0, text);
        }
        OSSafeReleaseNULL(it);
        props->release();
    }
    node->release();
}

bool name_taken(const char *name)
{
    const OSSymbol *symbol = OSSymbol::withCString(name);
    const bool taken = symbol != nullptr && OSMetaClass::getMetaClassWithName(symbol) != nullptr;
    OSSafeReleaseNULL(symbol);
    return taken;
}

void start_thread(void *, wait_result_t)
{
    uint32_t forced = 0xffffffff, boot = 0;
    (void)PE_parse_boot_argn("asoft-baseband", &forced, sizeof(forced));
    (void)PE_parse_boot_argn("asoft-baseband-boot", &boot, sizeof(boot));
    // The host's hello comes from the bridge's worker thread; wait for it (a PC without a baseband never announces one).
    for (unsigned waited = 0; !oneios_bridge_ready() && waited < 200; waited++) {
        IOSleep(50);
    }
    const bool announced = oneios_bridge_ready() && (oneios_bridge_channels() & (1u << OB_CH_BASEBAND)) != 0;
    if (forced == 0) {
        oneios_baseband_stage = 0x40;
        BB_LOG("off: asoft-baseband=0\n");
        return;
    }
    if (!announced && forced != 1) {
        oneios_baseband_stage = 0x41;
        BB_LOG("off: the host announces no baseband (baseband=off there); asoft-baseband=1 forces it on\n");
        return;
    }
    if (!announced) {
        BB_LOG("forced on (asoft-baseband=1) though the host announces no baseband: its channel will stay silent\n");
    }
    dump_node();
    static const char *const classes[] = { "AppleBaseband", "AppleBasebandUserClient", "AppleBasebandPCIControl", "AppleBasebandPCIControlUserClient",
                                           "AppleBasebandPCIInterface", "AppleBasebandPCIUserClient" };
    for (const char *name : classes) {
        if (name_taken(name)) {
            oneios_baseband_stage = 0x81;
            BB_LOG("off: a class %s exists already (Apple's baseband kexts are in the kernel collection): nothing started\n", name);
            return;
        }
    }
    void *module = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (module == nullptr) {
        oneios_baseband_stage = 0x81;
        return;
    }
    oneios_late_init_baseband();
    if (OSMetaClass::postModLoad(module)) {
        oneios_baseband_stage = 0x81;
        BB_LOG("off: the baseband classes did not register\n");
        return;
    }
    oneios_baseband_stage = 1;
    IOService *resources = IOService::getResourceService();
    if (resources == nullptr) {
        oneios_baseband_stage = 0x82;
        return;
    }
    oneios_bridge_listen(OB_CH_BASEBAND, from_host, nullptr);
    // The control service first, with its bootstage, then the interfaces, then AppleBaseband: user space waits for the last
    // (TelephonyBasebandControllerInitContext "Timeout for waiting for the driver!") and then opens the others.
    AppleBasebandPCIControl *control = OSTypeAlloc(AppleBasebandPCIControl);
    if (control != nullptr) {
        gControl = control;
        control->retain();
    }
    if (!publish(control, resources, "AppleBasebandPCIControl")) {
        oneios_baseband_stage = 0x83;
        gControl = nullptr;
        return;
    }
    static_cast<AppleBasebandPCIControl *>(gControl)->setStage(kStageAMSS);
    unsigned made = 0;
    for (const IfRow &row : kInterfaces) {
        if (row.boot && !boot) {
            continue;
        }
        AppleBasebandPCIInterface *interface = OSTypeAlloc(AppleBasebandPCIInterface);
        if (interface == nullptr || !interface->setup(row.iface, row.name)) {
            BB_LOG("interface %s could not be made\n", row.name);
            OSSafeReleaseNULL(interface);
            continue;
        }
        gIf[row.iface] = interface;
        interface->retain();                         // the table's reference: the registry keeps the other
        if (publish(interface, resources, row.name, true)) {
            made++;
        } else {
            gIf[row.iface] = nullptr;
            interface->release();                    // the table's reference
        }
    }
    if (!publish(OSTypeAlloc(AppleBaseband), resources, "AppleBaseband")) {
        oneios_baseband_stage = 0x84;
        return;
    }
    oneios_baseband_stage = 2;
    oneios_bridge_send(OB_CH_BASEBAND, OB_BB_QUERY, nullptr, 0);
    pdp_start();
    BB_LOG("on: AppleBaseband, AppleBasebandPCIControl (bootstage %u) and %u interfaces published%s; host %s\n", kStageAMSS, made,
        boot ? " (boot-image interfaces too)" : "", announced ? "announces a baseband" : "does not announce one");
}

}  // namespace

extern "C" void
oneios_baseband_start(void)
{
    static bool tried;
    if (tried) {
        return;
    }
    tried = true;
    thread_t thread;
    if (kernel_thread_start(start_thread, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        oneios_baseband_stage = 0x80;
        BB_LOG("off: no thread to start from\n");
    }
}
