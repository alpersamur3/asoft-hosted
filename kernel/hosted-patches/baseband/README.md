# kernel/patches/oneios-hosted/baseband: the baseband CommCenter's libraries open

Owner: radio (step one of the cellular work, 2026-11-14). One archive of the hosted kernel,
`build/oneios-baseband/liboneiosbaseband.a`, hooked into `kernel/build-hosted.sh` like `net/`: no numbered patch, the start is
`oneios_baseband_start`, called from `oneios_drivers_start` (`drivers/bridge/OneiOSBridge.c`, a weak default there). Host side:
`runtime/bridges/baseband` (`docs/hardware.md`, "Baseband"). Plain `IOService` / `IOUserClient` subclasses of the kernel itself:
nothing is bound to an original class of the collection.

```
 CommCenter -> libTelephonyBasebandDynamic (IOServiceMatching "AppleBaseband", power / reset / device id)
            -> libPCITransport -> libIOABP.dylib (IOServiceMatching "AppleBasebandPCIControl", "AppleBasebandPCIInterface")
   -> AppleBaseband + AppleBasebandUserClient                          OneiOSBaseband.cpp
   -> AppleBasebandPCIControl (+ control user client), property bootstage
   -> AppleBasebandPCIInterface x N (+ AppleBasebandPCIUserClient)      property ABPInterfaceProtocol = "qmux1" ...
   -> oneios_bridge_send / _listen, OB_CH_BASEBAND                      drivers/bridge
   -> xnuhost br_baseband: one qmux_proxy per qmux interface            runtime/bridges/baseband
   -> QRTR -> the modem (baseband=auto) or the canned endpoint (baseband=sim)
```

## What it publishes

| Service (class = name) | Properties | User client | Read in |
|---|---|---|---|
| `AppleBaseband` (IOResources) | none | `AppleBasebandUserClient`, any type | libTelephonyBasebandDynamic: `_TelephonyBasebandControllerCallMethod`, `...InitContext` ("Timeout for waiting for the driver!") |
| `AppleBasebandPCIControl` | `bootstage` = 3 (OSNumber, 32 bit) | `AppleBasebandPCIControlUserClient` | libTelephonyBasebandDynamic `IsBootStageDownABP` (reads the property as a 32-bit number, "down" is `< 2`); libIOABP `IOABPControlClass::start` (matching), `getLastKnownBootStage` |
| `AppleBasebandPCIInterface` x 14, 18 with `asoft-baseband-boot=1` | `ABPInterfaceProtocol` = the interface's name (OSString), `ABPInterfaceUnit` = 0 | `AppleBasebandPCIUserClient` | libIOABP `IOABPClass::start_nl` (the matching dictionary: class + `ABPInterfaceProtocol` = the name passed to `start`), libPCITransport `abpKernel::pciTransportInterfaceToABP` (number -> name table at 0x2d180adf8) |

Interface numbers and names (libPCITransport's table, 24A446): 0 pbl, 1 sahara, 2 diag, 3 refs, **4 qmux1, 5 qmux2**, 6 rom, 7 boot,
8 ari, 9 trace, 10 at, 11 dpl, 12 mediactl, 13 vcom, 14 gnss, 15 qdss, 17 virtual_timesync, 22 boot_logger. Published by default:
all but pbl, rom, sahara and boot (the boot-image interfaces: a BBUpdater that sees them may start pushing firmware to a modem
that is not there). Only qmux1 and qmux2 are served by the host; the others open, accept writes (sent to the host, which logs and
drops them) and never complete a read.

The three user-client classes are created in `newUserClient` of their service (as `drivers/camera` does); a client is not made
to match through an `IOUserClientClass` property.

## The data interfaces

`pdp_ip0` .. `pdp_ip9`: ten raw-IP network interfaces of the cellular family (`IFNET_FAMILY_CELLULAR`, `IFT_CELLULAR`,
point-to-point, MTU 1500), made with the BSD interface KPI once `lo0` exists. CommCenter names them itself (one per packet
context: "Setting interface pdp_ip0 expensive cost flag", "Failed to create interface object: pdp_ip1" when there is none) and
configures them from the modem's answers; nothing here knows an address. A packet the stack sends on `pdp_ip<N>` goes to the
host as one `OB_BB_PACKET` (`struct ob_bb_packet` with the unit, then the packet), a packet the host sends for the unit is
input there. The host carries unit N on the phone's `rmnet_data<7 + N>` (runtime/bridges/baseband/celldata.c), the link the
QMUX proxy binds that context's WDS clients to. The driver also registers the cellular family's protocol plumbers for IPv4 and
IPv6 (XNU has none of its own; an iPhone's baseband driver brings them). They are plain interfaces with no IOKit object behind
them. Packets above 2048 bytes are dropped on the way out.

## Selectors implemented (user clients)

`IOABPClass` (the interface user client). Argument shapes are from the callers' registers in libIOABP's disassembly
(`IOConnectCallMethod` / `IOConnectCallAsync*Method` with their counts); the async ones pass `{wake port, callback, refcon}` as the
reference and the completion is `callback(refcon, result, args...)` through `sendAsyncResult64`.

| Sel | Call (libIOABP symbol) | Input | What the driver does |
|---|---|---|---|
| 0 | `open_nl` | 1 scalar (0) | marks it open, this client receives the frames; tells the host `OB_BB_OPEN` |
| 1 | `close_nl` | none | tells the host `OB_BB_CLOSE` |
| 2 | `write` / `writeAsync` | sync: 2 scalars (0, 0) + the frame as structure input; async: scalars (user address, size) | sends the frame (`OB_BB_DATA`); async: reads the user buffer through an `IOMemoryDescriptor` on the client's task, completes with 1 argument = bytes written |
| 3 | `read` / `readAsync` | sync: 2 scalars (0, 0), structure out; async: scalars (user address, size) | async: one pending read per call (up to 8), completed by the next frame from the host (a frame that is queued first completes it at once; up to 512 frames wait, 64 were too few for the proxy's fan-out of NAS indications at start): the frame is written into the user buffer, the completion has 1 argument = bytes, result `kIOReturnOverrun` when the frame was longer than the buffer (cut). Sync: a queued frame, else `kIOReturnNotReady` |
| 4 | `sendImage` / `sendImageAsync` | struct in (+ scalars) | accepted and dropped (no firmware here); async: completes, 2 arguments 0, 0 |
| 5 | `readRegister` | 1 scalar | zeros |
| 6 | `abortChannelAsync` | 1 scalar (direction; 0 = in) | direction 0: pending reads complete `kIOReturnAborted` |
| 7 | `startChannelAsync` | 1 scalar (direction) | completes at once |
| 8 | `timeSyncAsync` | 3 scalars (domain, buffer, size) | completes at once, 1 argument = size; the buffer is untouched |
| 9 / 10 | `mapMemoryAsync` / `unmapMemoryAsync` | (region, buffer, size) / (region) | completes at once, no effect |
| 11 / 12 | `registerTimeEvent` / `deregisterTimeEvent` | 1 scalar (domain) | succeeds, the event never fires |

With no async port an async call returns `kIOReturnNotReady` (libIOABP's own "no async port" value, 0xe00002d8, read at `0x2c00f..` in
`writeAsync`'s error path).

`IOABPControlClass` (control user client): 0 open (1 scalar), 1 close, 2 readLogsAsync (async; held, never completed), 3 loggerTune (4
scalars, ignored). Events: libIOABP registers `IOServiceAddInterestNotification(IOGeneralInterest)` itself; the driver's
`AppleBasebandPCIControl::event` sends message `0xe3ff8100` with `{u32 kind, pad, u64 a, u64 b}` (what `generalInterestCallback` hands
to the block). Only a stage change reported by the host sends one (kind 0).

`AppleBasebandUserClient` (AppleBaseband): libTelephonyBasebandDynamic's `_TelephonyBasebandControllerCallMethod` selectors (the
`mov w1, #n` of each wrapper: 0 force reset, 1 power on, 2 mux, 3 reset / get reset, 6 powercycle, 8 VBUS, 0x12 poll GPIO, 0x13
coredump GPIO, 0x14 AP time sync, 0x16/0x17 set/get manager state, 0x1a/0x1b get/set baseband state, 0x1c/0x1d get/set property,
0x20 clear freq list, 0x22 remove freq list, 0x23 reset SPMI, 0x24-0x25 SPMI raw write/read, 0x29 SPMI events, 0x2a coredump
ready, 0x2b crash with SPMI, 0x2d GNSS, 0x2e power debug unblock, 0x2f-0x33 PPM / CPMS, 0x34 get baseband device id): every
selector answers success with zeros for the outputs the caller has room for; 0x34 answers scalar 1. The per-selector shapes were not
read.

## Tracing

Every call: `ONEIOS BB: PROCESS[ClientClass] if NAME sel N async A: in K scalars (a b c d) struct S, out K scalars, struct S -> 0xRET
note`; every service open (`PROCESS opens ... (user client type T)`) and close; every frame from the host (`NAME: frame of N bytes
from the host completes a read | queued | dropped (queue full)`, and `N frames from the host wait for a read (the most so far ...)` at
32, 48, ...), host state messages (`host state: link L, stage S`), classes, publication. The first 64 of
each (class, selector) are printed, then the powers of two. Counters for a debugger: `oneios_baseband_stage` (1 classes registered, 2
published, 0x40 off by boot argument, 0x41 host announces none, 0x8n failed at step n), `oneios_baseband_counts` (calls, bytes to host,
frames to host, frames from host, bytes from host, dropped). The host's lines (`xnuhost I baseband: ...`) show each frame of the proxy.

## Boot arguments

`asoft-baseband=0`: nothing. Default: on when the host's hello announces the baseband channel (`baseband=sim|auto` in xnuhost);
`asoft-baseband=1` forces it on without. `asoft-baseband-boot=1`: also the pbl, rom, sahara and boot interfaces.
The `/baseband` node of the device tree (what lets launchd load the cellular CommCenter job) comes from xnuhost with the same
setting: guest driver and node must agree.

## Launchd jobs gated on the node

`/System/Library/LaunchDaemons` of 24A446, plists with `baseband` in `_LimitLoadToDeviceTree` / `_LimitLoadFromDeviceTree`: only two,
both label `com.apple.CommCenter`: `com.apple.CommCenter.plist` (`_LimitLoadToDeviceTree baseband`: loads with the node) and
`com.apple.CommCenter-noncellular.plist` (`_LimitLoadFromDeviceTree baseband`: loads without). `com.apple.abm-helper.plist` has no
gate (it is `KeepAlive: Crashed` and starts when something asks for its Mach service). CommCenter's cellular job adds the Mach
services `com.apple.CellularPlanDaemon.xpc` and `com.apple.commcenter.carrierspace.xpc` over the non-cellular one.

## Guesses (each one logged where it matters)

1. `bootstage` = 3 for mission mode (AMSS): user space only tests `< 2`; the kext has the exec envs Invalid / PBL / SBL / AMSS
   (`kABPMAVDeviceExecEnv*`) in an unread order.
2. `ABPInterfaceProtocol` is the interface name as a string (`start_nl` sets it from a `CFString` made of its `name` argument; the
   names are libPCITransport's table); `ABPInterfaceUnit` = 0 (the key exists in AppleBasebandPCIMAVControl, its value unread).
3. One frame per read: libPCITransport's message boundary on qmux channels is not read; the QMUX header carries the length, so a
   byte stream would also work if the library reassembles. A frame longer than the buffer is cut and completes with
   `kIOReturnOverrun`.
4. Completion arguments (1 = bytes done for read / write / timeSync, 2 for sendImage, 0 for the rest) and their order are the library's
   completion function signatures (`PFvPviS2_E` and the like), not a measured delivery.
5. Which interfaces exist at all (the boot-image ones left out by default); the abpDirection numbering (0 = in).
6. A second client opening the same interface: allowed, the latest receives the frames.
7. Control events: only the message type `0xe3ff8100` and its layout are read; the kind numbers (`abpErrorType`) are not, so none is
   sent but a stage change.
8. The interface message `0xe3ff8101` (`IOABPClass::notificationCallback`: link state, AER, BHI ...) is never sent.

## Not done

The kext's own data classes (AppleBasebandPCIPDPManagerBase; the interfaces above stand in for them), the trace backend (`AppleBasebandPCITraceBackendRaw`), the boot sequence
(BBUpdater / ABMHelper images), selector shapes of AppleBaseband, the Apple-only QMI services (bsp, awd, audio) CommCenter may insist
on, and any test against CommCenter itself (step one only compiled and prelinked it).
