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
| `OneiOSKeyboardDevice.cpp` | The hardware keyboard: a HID device of its own for xnuhost's "OneiOS keyboard" (see "Hardware keyboard") |
| `OneiOSCrownDevice.cpp`, `OneiOSCrown.inc`, `test_crown.c` | visionOS's Digital Crown: a HID device of its own; descriptor and reports; the host test (see "The Digital Crown") |
| `OneiOSPointerDevice.cpp` | The mouse: a HID device of its own for xnuhost's "OneiOS mouse" (see "The pointer") |
| `OneiOSPointer.inc`, `OneiOSPointerQueue.inc`, `test_pointer.c` | The transport's part for it; motion and report queue; the host test |
| `OneiOSKeyboardQueue.inc`, `test_keyboard.c` | When the keyboard is published and its report queue; the host test (`kernel/tests/host.sh`) |
| `test_touch_time.c` | Host test of `OneiOSTouchTime.inc` with the transport's parts stubbed and its worker simulated (`kernel/tests/host.sh`) |

Sources taken unchanged and staged with anchored edits by the build (a changed anchor stops the build):
`external/NativeHidInput/NativeHidInput.cpp` (UniXNU/ShengHidInput **24f1f3f**, its arm64e source; BSD-2-Clause-Patent)
and `external/UniXNU-droidvm/package/DroidVMVirtioInput.c` (BSD-2-Clause-Patent). The edits: report 2 gets the
ringer bit and takes Home and the ringer from the button sink; the edge band is 3 mm of the phone's panel (54 of 1320 px across, 54 of 2868 down, as shares of
the axes), not of the iPad's; the edge wrapper follows a change of event driver; product names; the transport reads the side keys from any device, and takes a device with side
keys and no touch screen; the transport keeps each touch frame's scan time and the touch report carries it (see "Latency").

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

## Hardware keyboard (2026-12-23)

**Why keys went nowhere.** xnuhost (`keyboard=1`) gives the guest "OneiOS keyboard" (`/arm-io/input-1`); the transport
takes it (`KIND_KEYBOARD`), makes a boot report of the keys at each `SYN_REPORT` and calls the sink of
`native_keyboard_set_sink`. Only the macOS HID code set one. In this archive the sink stayed null and `keyboard_publish`
returned. (The buttons device's old keyboard collection, report 1, was never fed either, and is gone since variant 1.)

**The device.** `OneiOSKeyboard` "ASoftware Keyboard": Generic Desktop / Keyboard, transport `USB`, not Built-In, vendor
0x1af4, product 0x1052; the boot report without a report ID (8 modifier bits, a reserved byte, 6 keys) and the five LEDs,
taken and ignored. It has a personality of its own for the kernel's `IOHIDEventDriver` (transport `USB`, pair (1, 6)).
The buttons device, the touch screen and the head pose are not changed: a keyboard collection on the buttons device
made iOS drop the side key.

**When.** Only when the transport found a keyboard device, and by `asoft-hid-keyboard`:

| Value | What |
|---|---|
| 0 | none (the default except on visionOS) |
| 1 | published at the first key pressed (**the default on visionOS**, told by the device tree's `model`, `RealityDevice*`) |
| 2 | published at the start with the other devices |

The app adds `keyboard=1` to every rootless start, and iOS takes away its keyboard on the screen while a hardware
keyboard is attached. So the default waits for somebody to type: a modifier alone does not count (xnuhost holds Shift on
this device for a trackpad's horizontal scroll). The first reports are queued until backboardd has opened the event
service. Once published the device stays until the guest restarts. With xnuhost's `asoft-osk=1` its keys come through the
same device and publish it too.

Releases: xnuhost sends every held key's release when its client goes. Repeat is the guest's (xnuhost and the transport
drop evdev's repeats). Log: `oneios-hid: keyboard:` lines, counts only, never which keys.

## The pointer (k19)

visionOS's own pointer follows xnuhost's "OneiOS mouse" (`mouse=1`), and what it is over lights up without a press.

**What moves visionOS's pointer** (read in the guest, visionOS 27.2 24N120):

- `RealitySimulation`, `+[RSPointerInputProvider matchingCriteria]`: unless the default `TrackpadOnly` is set (it is not
  registered, so it is off), the pointer's HID services are those with Generic Desktop / Mouse (page 1, usage 2).
- `-[RSPointerInputProvider handleEvent:]` takes from them HID events of type Scroll (6), Pointer (17) and 35 only, and
  gives them to the trackpad event provider (`RCPTrackpadEventProvider`), whose ray cast picks what is under the pointer.
- `-[RSSimulationInputManager mousePointerIOHIDServicesAdded:]`: with `TrackpadOnly` off every mouse service is told
  `BKReadyToReceivePointerEvents`; with it on, others than Apple's trackpads raise a "mouse not supported" alert.
- IOHIDFamily's `IOHIDEventDriver`: only **relative** X and Y become Pointer events; absolute X and Y of a mouse are
  parsed as a digitizer stylus (`parseDigitizerElement`), whose events that provider does not take.

So the device is a relative mouse. A digitizer contact with In Range and no Tip was not tried here.

**The device.** `OneiOSPointer` "ASoftware Mouse": transport `USB`, vendor 0x1af4, product 0x1053; report without an ID:
3 buttons, X and Y (16 bits, relative), Wheel, Consumer AC Pan. A personality of its own for the kernel's
`IOHIDEventDriver` (`USB`, pair (1, 2)). The touch screen, the buttons, the keyboard and the head pose are not changed.

**From a position to motion** (`OneiOSPointerQueue.inc`). xnuhost gives 0..32767 across and down; the report carries the
change in counts (the range is 1920 across, 1080 down, remainders kept). A change of more than 8192 is not motion: the
app keeps its position away from the edges by bringing it back to the middle. `BTN_MIDDLE` never reaches the guest: while
it is held the wheel is horizontal. Steps nobody has taken yet add up; a button change keeps its own step.

**When.** By `asoft-hid-pointer`:

| Value | What |
|---|---|
| 0 | none (**the default, on visionOS too**: with a mouse present visionOS makes its windows follow the user, seen on a phone); the transport leaves the mouse alone, so there is no `<session>/mouse` and the app draws its own pointer |
| 1 | the device taken at the start, published at the first motion, button or wheel step |
| 2 | published at the start |

Log: `oneios-hid: pointer:` lines, counts only.

**Checked** (PC, no display): host tests (`test_pointer.c`); a boot with `mouse=1` where the device was published at the
first event, `IOHIDEventDriver` took it, backboardd opened it (1 user client) and its client was handed the events; a
boot with `asoft-hid-pointer=0` with no pointer device and no `<session>/mouse`. backboardd aborts in a loop there (no
Metal device), in both boots: whether the pointer is drawn and entities light up has to be seen on a phone.

## The Digital Crown

visionOS 27.2 changes an environment's immersion by the crown's turn. Who takes it, read in SurfBoardFramework of 24N120
(shared-cache addresses), 2026-12-23:

| Where | What it does |
|---|---|
| `-[SFBRealityDialObserver initWithQueue:]` 0x18172c6c0 | an `IOHIDEventSystemClient` with one matching dictionary (0x1e1d6c970): `PrimaryUsagePage` 0xFF0B, `PrimaryUsage` 1, `Built-In` true |
| `-[SFBRealityDialObserver _handleHIDEvent:]` 0x18193fcdc | only events of type 6 (Scroll); passed on when `scrollStep` is not 0 |
| `+[SFBRealityDialEvent eventForIOHIDEvent:]` 0x18175ef6c | `scrollStep` = the integer of field 0x60001 (ScrollY), and the event's time |
| `-[SFBSystemGestureController _realityDialDidScroll:]` 0x181793e50 | a `SFBSHardwareTurnCrownGesture` (delta = the step); by default `handleRealityDialScrollEvent:` |
| `-[SFBRealityDialController immersionValueForEvent:...]` 0x1817971f4 | level + step x `RealityDialStep` (default 0.00375), within the environment's limits; negated by the feature flag `InvertImmersionDialDirection` (not set in 24N120) |
| `-[SFBImmersionManager _shouldGuardAgainstAccidentalScroll:]` 0x1817b9780 | with no portal visible, turns are ignored until 0.1 x (step's size + reports - 1) passes 1.0; a pause of 0.4 s starts over |

`SFBImmersionLevelController` turns the steps into volume instead where its dial behaviour is not immersion
(`DialControlsImmersion` is on in 24N120). The real crown's own HID descriptor was never read: the device here gives what
the reader above takes, and no more.

**The device.** `OneiOSCrown` "ASoftware Crown": application collection 0xFF0B / 1, one relative Generic Desktop / Wheel
byte, transport `Virtual`; `IOHIDEventDriver` by a personality of its own that carries `Built-In`. Published at the start
on visionOS. Boot argument `asoft-crown=0` turns it off. Its turns come on the touch screen's virtio device as `EV_KEY`
0x2e7 (value: signed steps, positive for more immersion), so `asoft-hid-pointer=0` changes nothing; xnuhost passes that
code from the app's input socket (`XH_CROWN_CODE`). The app sends it where the log says `oneios-hid: crown: on`.
That `IOHIDEventDriver` puts the wheel on ScrollY with the same sign is from IOHIDFamily's published source, not read in
this kernel; the direction has to be seen on a phone.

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
device alone; `asoft-hid-buttons=0|1|2` picks the buttons device's variant (see "Buttons"; 1 when absent); `asoft-hid-keyboard=0|1|2`: see
"Hardware keyboard"; `asoft-hid-pointer=0|1|2`: see "The pointer".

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

## A contact that hovers (visionOS's pointer)

visionOS's simulation (RealitySimulation, RSDigitizerInput) takes the gaze, and with it the pointer dot and the highlight,
from x/y of every digitizer event, touching or not; only a change of Touch pinches, and neither the hand nor the head
converter acts on an event without one. So an absolute pointer needs no second device: the touch screen reports one more
contact that is in range without touching.

`asoft-hid-hover` (default 1 on a RealityDevice, else 0; the log says "oneios-hid: hover pointer: on" or "off"):

- A virtio contact whose last ABS_MT_PRESSURE was negative hovers; a new ABS_MT_TRACKING_ID clears that. It has HID id 29
  and is not moved to an edge.
- The finger collections then carry In Range (without it IOHIDEventDriver drops a report that never touches). Hovering:
  In Range without Touch; touching: both. The report's size is unchanged.
- A change between hover and touch is one report of its own (a tap in two frames back to back is still a tap).
- While only hovering contacts are listed nothing is resent and the worker sleeps as long as with no finger.
- When the contact goes, IOHIDEventDriver drops the range exit of a contact that never touched; the gaze stays where it was.

Tests: kernel/tests (test_hover.c).

**Checked** (k20 = k19 with this hid archive): host tests; the generator and the link give k19's archive and kernel byte
for byte from k19's sources. PC boots with a hovering contact sent through the input socket: every hovering frame is one
report, none begins a contact and none is resent; press, drag and release on it is one contact; a tap in two frames back
to back stays a tap. With asoft-hid-hover=0 the pressure is ignored (the contact touches as soon as it comes, as on k19),
so a client must send it only when the log says "hover pointer: on". The PC has no Metal: the pointer and the highlight
were not seen.
