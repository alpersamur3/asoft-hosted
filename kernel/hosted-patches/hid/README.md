# kernel/patches/oneios-hosted/hid: touch, buttons and the light sensor's HID device

Owner: fable-hid (job Q4b of the board's queue of 2026-11-11). One archive of the hosted kernel,
`build/oneios-hid/liboneioshid.a`, hooked into `kernel/build-hosted.sh` like `aes/`. There is no numbered patch: the
start is called from `oneios_drivers_start` (`drivers/bridge/OneiOSBridge.c`, a weak default there).

```
 S24's evdev (event5 touch, event0/2/4 keys; read, never grabbed)
   -> xnuhost input.c -> virtio-input (/arm-io/input-0)            runtime/xnuhost
   -> DroidVMVirtioInput.c (staged) + OneiOSSideKeys.inc           the transport, in the kernel
   -> NativeHidInput (staged) x 2, under the collection's IOHIDDevice
        "OneiOS touch screen"   Digitizer / Touch Screen, 10 fingers, Built-In, DisplayIntegrated
        "OneiOS buttons"        Consumer Menu (Home), Power, Volume +/-, Telephony Ring Enable, boot keyboard
   -> Apple's IOHIDInterface -> IOHIDEventDriver (unchanged, in kernel.kc; matched by two personalities
      this archive adds to the catalogue, see "Which event driver") -> backboardd
 OneiOSALSDevice (drivers/brightness)   Sensor / Ambient Light, same parent class, same archive
```

## Files

| File | What |
|---|---|
| `OriginalHidDeviceABI.h` | **The layout of the original `IOHIDDevice`** of the 24A446 iPhone18,2 collection ("v54"): members, every virtual in vtable order, the types their names mangle with. Its head lists each slot with its pointer-authentication discriminator and says where each fact was read. Any driver that subclasses `IOHIDDevice` includes it |
| `include/IOKit/hid/IOHIDDevice.h` | The same header under the public header's name, for sources written against IOHIDFamily (NativeHidInput's arm64e build) |
| `oneios-tool kernel layout hid` (was `layout.py` here) | Reads the class from the kernelcache into `IOHIDDevice-24A446-v54.json` (run by hand; needs `out/kernel-inputs/24A446/kernelcache.macho` and a `kernel.kc.prelink.json`) |
| `IOHIDDevice-24A446-v54.json` | What the kernelcache says: size, metaclass, vtable, the 207 slots (target, discriminator, whether the target is the family's code), constructor, base destructor. Addresses and numbers only |
| `oneios-tool kernel gen hid` | Checks the header against the record, stages and compiles the sources, generates the bindings, makes the archive |
| `OneiOSHidInput.cpp` | `oneios_hid_input_start`: loads IOHIDFamily and IOHIDEventDriver, registers the classes below the live `IOHIDDevice`, starts the transport, publishes the two devices under `IOHIDResource`, starts the light sensor's device; the log lines |
| `OneiOSSideKeys.inc` | The side keys of the transport: evdev key codes to the buttons device's report bits |
| `OneiOSTouchTime.inc` | Each touch frame's scan time (xnuhost's `EV_MSC` / `MSC_TIMESTAMP`): kept while the frame is reported, so the touch report goes to the family with `handleReportWithTime(scan time)`; the latency counts of the log line; the panel's frame period and the held-finger reports on the scan clock (`oneios_touch_still`, "Held finger") |
| `ASoftwarePointer.inc` | The pointer device of the transport (xnuhost's `mouse=1`), appended to the staged `DroidVMVirtioInput.c` (the macOS line's file, plus the gate): identification, frames, the sink the crown registers (see "Crown") |
| `test_crown.c` | Host test of `ASoftwarePointer.inc` with the transport's parts stubbed: the gate, the identification, the frames (`kernel/tests/host.sh`) |
| `test_touch_time.c` | Host test of `OneiOSTouchTime.inc` with the transport's parts stubbed and its worker simulated (`kernel/tests/host.sh`) |

Sources taken unchanged and staged with anchored edits by the build (a changed anchor stops the build):
`external/NativeHidInput/NativeHidInput.cpp` (UniXNU/ShengHidInput **24f1f3f**, its arm64e source; BSD-2-Clause-Patent)
and `external/UniXNU-droidvm/package/DroidVMVirtioInput.c` (BSD-2-Clause-Patent). The edits: report 2 gets the
ringer bit and takes Home and the ringer from the button sink; the edge band is 3 mm of the phone's panel (54 of 1320 px across, 54 of 2868 down, as shares of
the axes), not of the iPad's; the edge wrapper follows a change of event driver; product names; the transport reads the side keys from any device, and takes a device with side
keys and no touch screen; the transport keeps each touch frame's scan time and the touch report carries it (see "Latency").

## Crown (0132, the watch)

The watch's Digital Crown is a third device of the class, **"OneiOS crown"**: Generic Desktop / Mouse, QEMU's usb-crown report
descriptor byte for byte (`hw/usb/dev-hid.c`, `qemu_mouse_hid_report_descriptor`; 52 bytes: five buttons and three bits of padding,
then X, Y and Wheel as relative signed bytes, no report id, a report of four bytes). watchOS takes a mouse's Wheel as the crown (the
app grid zooms, lists scroll, about 1.7 guest pixels a step, a positive step scrolls a list down); a Wheel inside a Consumer
collection it ignores, and a full mouse steals the touch screen's clicks, so the device sends the Wheel only.

```
 xnuhost mouse=1 -> /arm-io/input-N  "OneiOS mouse"  (REL_WHEEL, BTN_LEFT/RIGHT/MIDDLE, ABS_RX/ABS_RY; REL_X/REL_Y with display2= or asoft-trackpad=)
   -> the transport's input_identify: ASoftwarePointer.inc, ASOFT_KIND_POINTER_HOVER -> asoft_pointer_publish -> native_pointer_set_sink
   -> NativeHidInput (crownOnly): crownNotify (a frame with a wheel step) -> one report [0, 0, 0, wheel] -> IOHIDEventDriver
      (personality Virtual, Generic Desktop / Mouse, probe score 100000, as the other two) -> backboardd / Carousel
```

How the guest tells the virtio-input devices apart: by what each says it has (the config space), never by its number. A device with
`ABS_MT_POSITION_X/Y` and `INPUT_PROP_DIRECT` is the touch screen (`KIND_TOUCH`); the pointer has `REL_WHEEL`, `BTN_LEFT`, `ABS_RX`
and `ABS_RY` and no `ABS_X` (`asoft_is_pointer`); a keyboard has `KEY_A` and `KEY_ENTER`. `/arm-io/input-N` counts the input devices
only, in the order the engine makes them: the touch screen is input-0, then the keyboard (`keyboard=1`), then the pointer (`mouse=1`);
the disks and the GPU have other names, so `ndev` (the engine's device index, which sets the MMIO window and the interrupt) is not
the N.

Where it is taken: the pointer is claimed only where this kernel has a HID device for it, so the iOS 27 and iOS 16 kernels built from
these sources leave a `mouse=1` device as they always did (a pointer the guest took and nothing read would be a mouse that no longer
clicks as a touch: once the guest posts buffers the engine writes `<session>/mouse` and the app sends a mouse as a pointer). Boot
argument `asoft-hid-crown`: 0 never, 1 whenever the host has a pointer device, not given: on a watch only (`asoft_crown_wanted`: the
device tree's root `model` starts with "Watch"; the set's `identity.adt` says "Watch7,1"). Without a pointer device nothing is
published and nothing is logged on a guest that did not ask for one; a watch without `mouse=1` says so once.

Log lines (the once-a-second state line of the other devices): `oneios-hid: crown: HID device started under IOHIDResource`,
`oneios-hid: crown: event driver IOHIDEventDriver attached`, `oneios-hid: crown: N wheel events, M HID reports (last result 0x..)`,
and the `HID events queued for the service's client(s)` line. N counts pointer frames with a wheel step, M the reports made of them
(a step that arrives before the event driver is attached is counted in N and dropped).

Not run: a watch with a mouse or wheel (the PC's qemu-user host could not run the arm64e kernel when this was written, and the phone
was not touched). Checked: the transport part and the gate by `test_crown.c`, the descriptor against QEMU's, the build, the audit.

## The layout header: evidence

A kext in the kernelcache has no symbols. `oneios-tool kernel layout hid` reads, for `IOHIDDevice` in `com.apple.iokit.IOHIDFamily`:

| Fact | Read from | Value |
|---|---|---|
| Instance size | the class's static initializer, `mov w3, #size` before the OSMetaClass constructor (site `0xfffffe000a0bb29c`) | `0xd0` |
| Metaclass object | the same initializer's `x0` | `0xfffffe000b9789e0` |
| Parent | its `x2` | `0xfffffe000b7b2e18` (IOService) |
| Vtable | the table whose slot 7 is the function returning the metaclass (`0xfffffe000a0b3874`) | `0xfffffe0008314580`, 207 slots |
| Each slot's discriminator | the authenticated fixup of the slot (IA key, address diversity) | in the record and in the header's table |
| Which slots are the class's own | the slot's target lies in the family's `__TEXT_EXEC` (`0xfffffe000a0a60e0`..`0xfffffe000a1231b0`) | 57: 0, 1, 7, 12, 14, 21, 23, 76, 77, 81, 82, 86, 87, 91, 92, 93, 101, 132, 140, and 168..206 but 180 |
| Abstract slot | the one slot from 168 on whose target is the kernel's (`__cxa_pure_virtual`) | 180, `newReportDescriptor` |
| Constructor `IOHIDDevice(const OSMetaClass *)` | the one function that stores vtable + 16; `bti c; pacibsp; ...; bl <parent's>` | `0xfffffe000a0b3834` |
| Base destructor | between it and getMetaClass: `bti c; b <parent's>` | `0xfffffe000a0b386c` |
| Abstract class | slots 0 and 1 are `bti c; brk #1` | yes |

The names come from Apple's public `IOHIDDevice.h` at the tag `IOHIDFamily-2238.120.5` (the OS profile's pin;
`external/IOHIDFamily`, `scripts/setup/get-references.sh IOHIDFamily`). A slot's discriminator is a hash of the
mangled name of the function that introduced it, so the header is right about a slot exactly when the compiler,
given the header, signs that slot as the kernelcache does. **`oneios-tool kernel gen hid` checks this at every build**: it
compiles a class that overrides only `newReportDescriptor`, and requires 207 slots, the record's discriminator in
each, an `IOHIDDevice` function exactly in the family's slots, and `sizeof(IOHIDDevice) == 0xd0` (0x88 of this
kernel's IOService + the 0x48 of the members). It also checks the header's comment table against the record.
What that does not prove: the meaning of a member (none is touched), and the argument types of a function whose
mangled name would hash the same by accident (1 in 65535 per slot).

Differences from the public header, each needed for the check to pass: no reserved slots (a kernel for arm64 has
`APPLE_KEXT_VTABLE_PADDING` 0); `IOHIDDevice_Methods` (the `Dispatch` override, from the generated DriverKit header
that is not in the source tree) is spelled out; `didTerminate` (slot 77) is an override in this build, as in the
source, though UniXNU's iOS 17 header did not have it.

The reference (RELEASE) build of the prelink was not needed for this class: the family's own functions are in no
build of ours, and IOService's 168 slots are checked by the same compile (their discriminators too must match).

## The bindings

For each original function the objects name, a stub in kernel text `bti c; b <name>.original`, with
`<name>.original` an absolute symbol at the function's address as linked in `kernel.kc`; XnuPrelink's emitter
retargets the branch when it places the kernel (as `aes/`). 56 functions: the 54 the family has in its slots, the
constructor, the base destructor. The slot of a function is the one its name fills in the check class's vtable.

Two things differ from `aes/`, both because the collection runs slid under xnuhost:

- **Calls by qualified name** (`IOHIDDevice::start(provider)` in a subclass). A kernel compiles these as a load from
  the named class's vtable (`-fapple-kext`), reached through the GOT. A GOT entry for an absolute symbol holds the
  link address, so the original vtable cannot be named. The archive defines `__ZTV11IOHIDDevice` itself: a table
  with every slot signed for its place there with the original discriminator, pointing at the stub (or at the
  kernel's function where the class inherits it). No object's vtable pointer points at it.
- **The metaclass** is an absolute symbol; `OneiOSHidInput.cpp` compares it with the live class after adding the
  slide and gives each owned metaclass the live one as its superclass before the classes register.
  `OSDynamicCast(IOHIDDevice, x)` in a source would use the unslid address: the build refuses it.

## Buttons

| Report 2 bit | Usage | Host key (evdev code) | On the S24 Ultra |
|---|---|---|---|
| 0 | Consumer / Menu (Home) | `KEY_HOMEPAGE` 172 | no such key; Home is the swipe from the bottom edge |
| 1 | Consumer / Power | `KEY_POWER` 116 | event2 |
| 2 | Consumer / Volume Increment | `KEY_VOLUMEUP` 115 | event0 (gpio-keys) |
| 3 | Consumer / Volume Decrement | `KEY_VOLUMEDOWN` 114 | event4 |
| 4 | Telephony / Ring Enable | `KEY_MUTE` 113 flips it; `oneios_hid_ringer_set()` | no ringer switch |

xnuhost reads the keys' devices without `EVIOCGRAB` (`runtime/xnuhost/src/input.c`, `docs/booter.md` 2.9): the
switch's Volume Up + Volume Down watcher sees every press too. iOS also sees both keys of that chord pressed.
Whether iOS 27 takes Ring Enable = 1 as "ring" is a guess from older releases; nothing sets the bit on this phone.

**Variants of the buttons device (boot argument `asoft-hid-buttons`, 2026-11-23).** Until then the device's one
application collection was NativeHidInput's boot keyboard (usage page 1, usage 6) with report 2's Consumer usages inside
it. iOS 27 took it as a hardware keyboard (backboardd: `eventSource: externalKeyboard; primaryUsagePage: 0x1;
primaryUsage: 0x6; transport: Virtual`, "Hardware keyboard attached"). Volume and Home reached SpringBoard; the side key
(Consumer / Power, 116) gave HID events for backboardd's client and no `SpringBoard.buttons:Lock` line, in any boot (the
iOS log of the 2026-11-20/21 rootless runs). Report 1, the keyboard's, is never sent: the collection was only what the
event driver's personality matched. The iOS 26 guest's `usb-consumer` (a Consumer Control collection, page 12 usage 1,
Home 0x40, Power 0x30, Volume 0xE9/0xEA) is the shape that reaches SpringBoard as `Lock page:0xC usage:0x30` there.

| Variant | Report descriptor | Personality's pair | Event service |
|---|---|---|---|
| 0 | the boot keyboard (1, 6) with report 2 inside it: what the kernel did before | (1, 6) | nothing set |
| 1 (default) | a Consumer Control application collection (12, 1) that holds report 2 alone (same usages, bits and report id 2; report 1 is gone) | (12, 1) | nothing set |
| 2 | as 1 | (12, 1) | `Built-In` on the event service and its interface, once per driver, as the touch screen's are |

`oneios_hid_buttons_variant` (OneiOSHidInput.cpp) is read once in `oneios_hid_input_start` from `asoft-hid-buttons=0|1|2`
(anything else logs and uses 1). NativeHidInput's `newReportDescriptor` picks the descriptor by it (staged/hid.rs), the
personalities and `native_hid_live_checkpoint` read it. The side-key transport, `OneiOSSideKeys.inc` and report 2's bit
positions do not change. Not run on a phone when this was written: whether the side key reaches SpringBoard as Lock under
variant 1 or 2 is the test; the "backboardd drops Power from a keyboard-classified service" reading is not proven.

## Touch

The transport takes the panel's own axis ranges from the device (`ABS_MT_POSITION_X/Y` minimum and maximum, as
xnuhost copies them from `EVIOCGABS`) and scales each axis to the digitizer's 0..32767, which iOS maps onto the
whole display: the panel's full range covers the guest's full mode, whatever the two resolutions are. This is right
when the guest's frame fills the panel (the display helper's layer does); a letterboxed frame would need the
offset here. Ten fingers by slot and tracking id; a finger that comes down in the bottom 4 % starts on the edge
(the Home swipe); edge contacts carry `kIOHIDDigitizerEventFromEdgeTip` (NativeHidInput's wrapper of the event
driver's dispatch), without which SpringBoard's edge gestures ignore them.

**Contact identifiers stay below 30 (2026-11-12).** backboardd drops every touch whose HID Contact Identifier is 30
or more: iOS's own log (the Data store's unified log, read on the Mac with Mandiant's macos-UnifiedLogs) has
`NN >= MAX_PATH_COUNT` from `TouchEvents` 8,711 times in the 12:30 session, NN 50..120, and the lowest dropped value
of every session since 2026-11-11 is 30. The transport gave `1 + tracking id % 120`, and Linux's tracking ids grow
with every contact for as long as the phone runs, so most touches were dropped, and at times every one: the
sessions where touch "worked only after a power-key wake" were the times the counter sat below 30. The staged
transport now gives each new finger the next free identifier of 1..28 (rotating, so the next finger of a slot gets
another one), and 29 to the pointer (`oneios-tool kernel gen hid`: the edit list `staged/hid_transport.rs`).

## Which event driver (lead, 2026-11-11)

The collection would give an `IOHIDInterface` of a Consumer or Digitizer device to the DriverKit event driver
(`AppleUserHIDEventDriver` of `com.apple.AppleUserHIDDrivers.dext`, `DeviceUsagePairs` with pages 12 and 13), and
defers its own kernel personalities (`IOMatchDefer`) until the IOKit daemon has sent every plist. On the S24 Ultra
(session of 2026-11-11, devices started at 14652.6):

| Time | Log |
|---|---|
| 14652.65 | `IOHIDInterface(...): matching deferred by IOHIDEventDriver` |
| 14764.6 | `DK: AppleUserHIDEventDriver-... waiting for server com.apple.driverkit.AppleUserHIDDrivers-...`; `AppleUserHIDEventService attached`, `edge wrapper 0` |
| 14781..14858 | gestures: reports accepted, `0 contacts begun`, nothing queued for backboardd |
| 14884.6 | `DK: ... failed to launch server` (the kernel's 120 s check-in limit, `kIOUserServerCheckInTimeoutMSecs`) |
| 14885.5 | `IOHIDEventDriver attached`, `edge wrapper 3`, backboardd's user client |
| 14896.5 | the DriverKit driver's process is there (pid 160): 12 s too late |
| 14927.. | `46 HID events queued for the service's client(s)` ... `447`, `11 contacts begun (7 at an edge)` |

So touch and buttons were dead for the first 233 s of that boot, and a test in that time shows nothing.
`oneios_hid_personalities` (in `OneiOSHidInput.cpp`, called when the classes are registered) adds two personalities
to the catalogue: `IOHIDEventDriver` on `IOHIDInterface`, `IOProbeScore` 100000, no `IOMatchDefer`, one with
`Transport` `SPI` and usage page 13 (the touch screen), one with `Transport` `Virtual` and the usage pair Generic
Desktop / Keyboard (1, 6) (the buttons). They match as the DriverKit personality does (`IOHIDDevice::matchPropertyTable`), start first, and take
the match category, so neither the DriverKit personality nor Apple's deferred ones start for these two devices.

**The buttons' pair (touch, 2026-11-12).** Until then the buttons' personality asked for usage page 12. The buttons
device has one application collection, NativeHidInput's boot keyboard (`05 01 09 06 A1 01`); report 2's Consumer
usages lie inside it, so the device's only usage pair is (1, 6) and the page-12 personality never matched. In the
phone's session of 2026-11-12 the buttons went to `AppleUserHIDEventService` at +136 s (after Apple's deferred "HID
Keyboard Driver" had deferred the match) and to the kernel's `IOHIDEventDriver` at +256 s, against +1 s for the touch
screen: the side keys did nothing in iOS for the first four minutes. With the (1, 6) pair the buttons' line
`event driver IOHIDEventDriver attached` comes with the touch screen's. Built; the boot that shows it is in
"Tested" below when it is made.
The light sensor (`Virtual`, Sensor page) is not matched by them. An iPhone's own touch screen and buttons are
kernel event services too (the multitouch and button kexts), not DriverKit ones. `oneios-hid-driverkit=1` adds
nothing (the old order). Why the DriverKit driver's process needs more than 120 s is not looked at; nothing here
uses it.

## What Droid-VM's touch fixes are here (lead, 2026-11-11)

| Droid-VM fix | Here |
|---|---|
| A held finger is sent again every 8 ms with x one axis unit off (`touch_still`, `DROIDVM_TOUCH_STILL_MS`) | replaced (2026-11-17, "Held finger" below): its 8 ms on the worker's clock fell between the S25 panel's 8.3 ms frames. `oneios_touch_still` (`OneiOSTouchTime.inc`) reports a held finger at the panel's measured rate on the scan clock; the source's `touch_still` runs only for frames without a scan time. The log line counts the sets resent |
| The touch screen as its own Digitizer device (`sheng-touch-split=1` on its board) | in since Q4b: `native_hid_touch_allocate`, a second `NativeHidInput`, with no boot argument |
| A finger down in the bottom 4 % starts on the edge (`DROIDVM_TOUCH_BOTTOM_SNAP`) | in, same file |
| A swipe from outside the display's black border starts at the border (its host's `EvdevEncoder`) | not here and not needed while the guest's frame fills the panel: there is no border inside the touch area. If the display helper ever letterboxes, xnuhost's `input.c` needs it |

## Build, boot arguments, log

Built by `kernel/build-hosted.sh` (needs `external/NativeHidInput` at 24f1f3f or later: `scripts/setup/get-references.sh
NativeHidInput`, after removing an older checkout). Boot arguments: `oneios-hid=0` starts nothing; `oneios-hid-log=0`
silences the state lines; `oneios-hid-driverkit=1` adds no personalities; `droidvm-input=0` leaves xnuhost's input
device alone; `asoft-hid-buttons=0|1|2` picks the buttons device's variant (see "Buttons"; 1 when absent).

Console lines (`guest` lines of xnuhost's log), in the order of a good start:

```
oneios-hid: buttons variant 1 (asoft-hid-buttons): a Consumer Control collection (page 12, usage 1), personality (12, 1), no Built-In
oneios-hid: IOHIDEventDriver personalities added for the touch screen and the buttons: the kernel's event driver takes them when they start, the DriverKit one is not waited for
droidvm input /arm-io/input-0: OneiOS touchscreen, touch
oneios-hid: virtio-input: 1 device(s) in the device tree, 1 started
oneios-hid: buttons: HID device started under IOHIDResource
oneios-hid: touch screen: HID device started under IOHIDResource
oneios-hid: buttons: event driver IOHIDEventDriver attached (registry id 0x...)
oneios-hid: buttons: Built-In published on the event service (variant 2)      [variant 2 only]
oneios-hid: touch screen: event driver IOHIDEventDriver attached (registry id 0x...)
oneios-hid: touch screen: Digitizer/Touch Screen, Built-In, DisplayIntegrated published on the event service; edge wrapper 3
oneios-hid: touch screen: 1 user client(s) on the event service: IOHIDEventServiceUserClient (pid N, backboardd)
oneios-hid: touch screen: N HID events queued for the service's client(s), 0 dropped
oneios-hid: touch screen: N virtio-input events, N frames, N finger sets, N HID reports (last result 0x0), N contacts begun (N at an edge); the last began at x 49.8% y 100.0%, the last lift was at x 51.2% y 41.0%; 212 sets resent for a held finger
oneios-hid: touch latency: N frames; the transport had each a/b/c us after its scan, its HID report was with the event driver d/e/f us after it (min/avg/max); interrupts +N, sleeps +N, timer ends +N (+N guard ends found a frame), 1 device(s) on the interrupt
```

The two positions are what Apple's event driver put in its events (read by the edge wrapper, 0 % at the left and
at the top of the guest's screen): a swipe up from the middle of the bottom edge begins near x 50 % y 100 % and
lifts at a smaller y. A begin that is not where the finger came down is a mapping fault (axes swapped or turned).

The user client line is how the kernel shows that backboardd took the service: it names the process that opened
it. "HID events queued" is the count each such user client keeps of the events Apple's event driver handed it
(its `DebugState`), read once a second while reports arrive. With `oneios-hid-driverkit=1`, between the two
"event driver" lines (`AppleUserHIDEventService`, then `IOHIDEventDriver` 120 s later) the reports are accepted
and go nowhere, and `contacts begun` stays 0.

## Latency (touch, 2026-11-12)

The path of one touch frame, and where each part is measured:

| Step | Where | Measured by |
|---|---|---|
| The touch IC scans; Samsung's driver reports the frame; the kernel stamps it | the phone's kernel | the event time (`CLOCK_MONOTONIC`, xnuhost's file only) |
| xnuhost's input thread reads it (`poll`, then `read` of up to 64 events) | `runtime/xnuhost/src/input.c` | `input: touch: ... read x/y/z us after the scan` (per gesture, at the last lift) |
| At the frame's `SYN_REPORT` the events go into the guest's posted buffers and the device's SPI is raised | `virtio_input.c` | `... K frames waited for the guest's buffers` (none posted) |
| The SPI wakes the transport's worker (`droidvm,intid`: it sleeps on the interrupt, no polling), which takes the frame | staged `DroidVMVirtioInput.c` | `oneios-hid: touch latency: ... the transport had each a/b/c us after its scan` |
| The finger set is published and NativeHidInput's sink makes the HID report on the caller's thread (`runAction` on its work loop); Apple's IOHIDEventDriver turns it into digitizer events and queues them for backboardd inside that call | staged `NativeHidInput.cpp` | `... its HID report was with the event driver d/e/f us after it` |
| backboardd reads its queue, SpringBoard or the app draws, the guest presents | iOS | `input: touch: ... the guest's next frame F ms after the touch-down` (touch-downs after 100 ms without a guest frame only) |
| The display helper shows the frame; surfaceflinger composes it at the next vsync | `runtime/display` | not measured here |

**The report's time.** Apple's driver gives every event the time its report arrived (`handleReport` passes "now").
A real digitizer stamps its scan. The staged NativeHidInput now calls `handleReportWithTime` with the frame's scan
time (xnuhost's `MSC_TIMESTAMP`, rebuilt to 64 bits against the counter now): the events backboardd gets carry the
time the finger was where they say, so a velocity that UIKit computes from them (a fling, a scroll, the Home swipe's
speed) is not bent by the delay of the path or its jitter. Each touch report's time is later than the one before it.
The held-finger reports carry the time they stand for (below); a frame without a usable scan time is stamped "now". A scan time is
used only when it is less than 1 s old and not in the future: the guest's `mach_absolute_time` is the host's
`CNTVCT_EL0` plus `cpu_base_timebase`, which XNU changes only at a wake from system sleep (never on this board).

**Measured on the phone** (2026-11-12, session from 11:32: kernel.kc 8eff915f from bd7c1fb, runtime 0.1.9-dev, the
owner's fingers on the lock screen, 15 gestures; per gesture min / avg / max):

| Step | Value |
|---|---|
| The IC's frame spacing (Synaptics S3916T) | 7.5-8.7 ms: 120 Hz (2 gestures had one gap of 16-18 ms) |
| xnuhost reads the frame, after the kernel's stamp | 14-24 us / 50-124 us / 0.2-7.0 ms |
| The guest's worker has the frame, after the scan | 0.15-0.24 ms / 1.6-3.5 ms / 16-59 ms |
| Its HID report is with Apple's event driver, after the scan | 0.19-0.30 ms / 2.1-3.9 ms / 17-59 ms |
| The guest's next frame after a touch-down on a still screen | none in 15 of 15 (iOS drew nothing in answer: the unlock problem, not this path's) |

So the host side costs about 0.1 ms and the guest side about 2-4 ms on average, with spikes to 59 ms. The time goes
between the virtio interrupt and the transport's worker. A minimum of 0.15 ms with an average near 2 ms looks like the
worker's 4 ms look while fingers are down, as if the interrupt did not wake it: the interrupt counts in the line above
(added after this session) say which. After the power key's sleep and wake at 3108-3112 the line counted no touch
frames any more, only key frames ("2 frames without a usable scan time"); not explained yet.

Tested (2026-11-12, Mac): xnuhost's `test_input_filter` passes (the filter's events, the scan time, the resync after
`SYN_DROPPED`, the still-screen timing; 13241 checks, 0 failed, in the arm64 Linux container); the kernel with the
staged edits builds and links (`HOSTED_OUT=touch`), and its `kernel.kc` prelinks. Measurements on the phone: below,
when they are made.

## Held finger (touch, 2026-11-17)

Linux sends no frame for a finger that does not move; iOS reads a held finger (SpringBoard's swipe-up-and-hold, a
long press that must not drift) from a digitizer that reports every contact on every scan. The transport's source
therefore published the finger set again, one axis unit off, when no frame had been handled for 8 ms
(`touch_still`, `DROIDVM_TOUCH_STILL_MS`), stamped "now".

The S25's panel scans at 120 Hz: 8.3 ms between frames, and 5..11.7 ms between the frames of a real swipe as the
kernel stamps them. The 8 ms ran from the time the worker handled the last frame, and the worker looks every 4 ms
while a finger is down, so the resend fell between the frames of a moving finger whenever the next frame was a little
late. In xnuhost's logs of real fingers (sessions of 2026-11-16 14:28 and 2026-11-17 10:09) 23-24 % of the quick
swipes (3..48 frames, at most 400 ms, no gap of 20 ms: no finger held in them) carried at least one resend: at least 46
of 202 swipes (61 resends) and 66 of 277 (83 resends), from the per-second `sets resent` count against the gestures that
ended in that second. Each one told iOS that the finger had stopped for 8 ms in the middle of the swipe or just before its lift; and as
it was stamped "now" while the frames carry their scan time, the next frame, scanned before that "now", was moved by
NativeHidInput's "each report later than the last" to 1 tick after it: a whole frame's travel in one tick. UIKit's
velocity at the lift, which decides whether a page swipe turns the page and how far a fling goes, read near zero or
absurd: a swipe snapped back as if it had not been made, or did something else.

`OneiOSTouchTime.inc` replaces it (the worker calls `oneios_touch_still`, an edit of the staged transport):

- the panel's frame period P is measured from the scan times of consecutive frames while a finger is down (1/16 of
  each difference; gaps more than half a period off the estimate are scans the panel did not report and are not
  counted; 120 Hz until measured, 2..20 ms);
- the set is reported again only when no frame has been scanned for 2.5 P (in the 612 real gestures of those two
  sessions the longest gap between frames was 15.8 ms, 1.9 P, once, and at most 12.3 ms in all others), and
  each such report is stamped where the panel's next scan would have been, the last report's time + P, and goes to
  the family with that time (`oneios_touch_frame_time`, as a frame's scan time does);
- before it, the worker looks at the queue once more (a frame handed over meanwhile goes first); at most one report
  a look; a worker that did not run for more than 4 P starts again 1.5 P before now;
- every other one is one axis unit off (an unchanged report is no event for iOS);
- a frame without a scan time (a host that sends none) leaves it to the source's `touch_still`.

So a held finger is reported at the panel's own rate on the scan clock, starting 2.5 P after it stopped, and a moving
finger never. The latency line gives the measured period (`the panel's frame period N us`).

Tested: `kernel/patches/oneios-hosted/hid/test_touch_time.c` (run by `kernel/tests/host.sh`): the file with the
transport's parts stubbed and the worker simulated on a 24 MHz counter. On the same 400 modelled quick swipes the
source's `touch_still` gives a stop or a jump in 243, `oneios_touch_still` in none; a 300 ms hold gives 34 reports one
period apart, the first standing for one period after the last move, alternately one unit off, the lift after them
at its own scan time; a frame found when a resend is due goes first; a stall of 1 s gives one report; the period is
8.3 ms after the 120 Hz swipes and 4.3 ms at 240 Hz with skipped scans. The staged transport and
`OneiOSHidInput.cpp` compile with the kernel build's own compile records (`-Wall -Wextra -Werror`); the generator's
golden tests pass; `golden/staged.sha256` has the new staged transport. Not built into a kernel, not run on the phone.

## Tested, not tested (2026-11-11)

On the PC, with main at `3202197` plus this work (series up to 0024, the display and the key store in), xnuhost
under `qemu-aarch64 -cpu cortex-a710`, 8 vCPUs, the real image set, guest mode 1440 x 3120, `--no-input
--input-script runtime/xnuhost/tools/input-demo.script` (a 1440 x 3120 panel; a tap, a swipe up from the bottom
edge and the three side keys, repeated), `docs/building.md` section 5:

| What | Seen |
|---|---|
| The header against the kernelcache | every build: 207 slots with the kernelcache's discriminators, 54 family functions placed, 0xd0 bytes |
| The transport | `droidvm input /arm-io/input-0: OneiOS touchscreen, touch`; `1 device(s) in the device tree, 1 started` |
| The devices | both `HID device started under IOHIDResource`, 10 s into the boot |
| Apple's event driver | the interfaces wait for driverkitd (`matching deferred by IOHIDEventDriver`); then the DriverKit driver is tried (`AppleUserHIDEventService`, `waiting for server com.apple.driverkit.AppleUserHIDDrivers`), its process does not start in this guest and after 120 s the kernel's `IOHIDEventDriver` attaches to both |
| backboardd | `touch screen: 1 user client(s) on the event service: IOHIDEventServiceUserClient (pid 53, backboardd)`, and the same for the buttons: it found the digitizer and holds it open |
| Events | the script's frames become HID reports the family accepts (`last result 0x0`), and Apple's event driver queues its events for backboardd: `touch screen: 444 HID events queued for the service's client(s), 0 dropped`, `buttons: 66 HID events queued ..., 0 dropped` (the user clients' own `DebugState` counts), growing at the script's pace |
| Edge contacts | `21 contacts begun (10 at an edge)`: the taps in the middle and the swipes from the bottom edge, the latter flagged |
| The light sensor | `oneios-hid: light sensor: OneiOSALSDevice(IOHIDInterface(AppleUSBALSService))` |
| xnuhost | `make -C runtime/xnuhost test`: 13190 checks, among them the script's parser and `xh_virtio_ready` |

Not shown: that backboardd or SpringBoard acts on an event (no user-space log was read; no frame is drawn yet).
The two minutes before the kernel's driver takes over are spent waiting for the DriverKit driver's process;
why it does not start is not looked at. Nothing has run on the phone: the real panel's axis ranges, the side
keys' devices and the chord beside iOS are untested.

## Where the start runs (lead, 2026-11-11)

`oneios_hid_input_start` loads IOHIDFamily and IOHIDEventDriver and registers the device classes on the caller's
thread (the board's late start, bsd_init's thread), then logs `oneios-hid: IOHIDFamily and IOHIDEventDriver loaded,
the device classes registered below IOHIDDevice; ...`. Only the wait for IOHIDResource and the devices' start are on
a thread of their own. Reason: class registration (`preModLoad` .. `postModLoad`) on a thread beside bsd_init's kext
loads can deadlock (class-loading lock against the kext lock; native-adreno met it). It was not seen to hang here.

A kernel with **no `oneios-hid` line at all** was built without the call: its `drivers/` came from another checkout
(`docs/building.md` 2, `ONEIOS_REPO`). That, not a hang, is what the first testing image's kernel had.
Tested: five 70 s boots with `--input-script`, both devices start in each.

## The phone (lead, 2026-11-11)

Read from the session log of the S24 Ultra (xnuhost `b528fd2`): xnuhost took `/dev/input/event8 "sec_touchscreen"`
(x 0..4095, y 0..4095) and left `event9 "sec_touchpad"`; both devices started 0.6 s into the boot; the table under
"Which event driver" is that session. Once the kernel's driver had the device, backboardd was sent 447 events and
11 contacts began, 7 of them at an edge. Whether the lock screen moved in that time was not recorded.
The personalities and the two positions in the log are built (kernel `xnu.macho` links) and **not run**: no boot
on the PC since the owner moved all boots to the phone.
