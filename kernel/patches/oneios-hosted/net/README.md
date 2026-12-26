# kernel/patches/oneios-hosted/net: the Wi-Fi, en0 on the phone's radio

Owner: radio, then radio2 (2026-11-12). One archive of the hosted kernel, `build/oneios-net/liboneiosnet.a`, hooked
into `kernel/build-hosted.sh` like `hid/`. There is no numbered patch: the start, `oneios_net_start`, is called from
`oneios_drivers_start` (`drivers/bridge/OneiOSBridge.c`, a weak default there). The design, the host's side and what
was tested: `docs/hardware.md` section 3.

```
 iOS: wifid (Apple80211 requests on en0, IEEE 802.11 kernel events), configd (DHCP, IPv6, DNS)
   -> IO80211Interface / IO80211Controller / OneiOSWifiController        OneiOSWifi.cpp, this archive
      under the collection's IOEthernetInterface / IOEthernetController  Apple's IONetworkingFamily, unchanged, in kernel.kc
   -> DroidVMVirtioNet.c (staged)                                         the transport, in the kernel
   -> virtio-net (/arm-io/net)                                            runtime/bridges/devices/virtio_net.rs
   -> runtime/bridges/wifi: frames to and from wlan0, the station's messages to nl80211 and the vendor's supplicant
```

## Files

| File | What |
|---|---|
| `OneiOSWifi.cpp` | The classes, the Apple80211 requests and events, the station (scan, join, leave: messages to the host), frames in and out, `oneios_net_start`, plus `en0` AWDL capability bit 32, `VIRTUAL_IF_CREATE`/`DELETE`/`STATE`, jumbo `OW_AWDL_TX` (up to `OW_AWDL_MAX_PAYLOAD = 1616` B), and `OW_AWDL_*` / `OW_AWDL_TX_DONE` dispatch |
| `OneiOSWifiLayout.cpp` | `IONetworkInterface::setInterfaceSubType`'s store (the Wi-Fi subfamily). That function is not virtual, so it has no slot to bind it by; this file does what it does with the family's own member layout (the header with its private members visible; the classes' sizes are asserted) |
| `OneiOSAwdl.{h,cpp}`, `OneiOSAwdlNeighbor.{h,c}`, `OneiOSAwdlPresence.h`, `OneiOSAwdlInput.h` | Guest `awdl0` driver (ported from `brunostjohn/ios-on-switch-lmao` through `fdf962b832`, per-file `BSD-2-Clause-Patent`): `IFEF_AWDL`/`ND6ALT` `ifnet` (MTU 1560 when host supports `max_frame >= 1600` — 40 B `awdl_data_encap` + 1560 = 1600 B —, fallback 1420), `OneiOSAwdlInterface` (`IO80211InterfaceRole="AirLink"`, `NativeSandboxGrantProcess="wifip2pd,wifid"`), `OneiOSAwdlUserClient` (64 KiB event ring), `awdl_core` driven over `OW_AWDL_*` + `OW_AWDL_TX_DONE` completion into xnuhost's Wonder 1.5/1.6 bridge (translating host radiotap TSFT smoothly into `gClock`'s epoch via `oneios_awdl_tsf_map_sample`, statelessly NAT'ing `wifip2pd`'s `awdl0` MAC/EUI-64 link-local <-> Wonder's hardware `vdev_mac` via `oneios_awdl_nat_{tx,rx}` so `wifip2pd` never resets `awdl0` IPv6 on mismatch, boot-arg `oneios-awdl-probe=1` data probe, and 60 s/stop `awdl_core_stats()` logging), and lock-free `oneios_awdl_active()` + `oneios_awdl_infra_freq()` for 3-mode Bluetooth coex. Subclasses only kernel-builtin `IOService`/`IOUserClient` (`oneios-awdl=0` disables it) |
| `drivers/net/awdl/*.c` | Portable C11 AWDL protocol engine (`awdl_core`, `awdl_wire`, `awdl_data`, `awdl_schedule`, `awdl_services`, `awdl_tx`, `awdl_radio`, `awdl_apple80211`), compiled into `liboneiosnet.a` with `-DONEIOS_AWDL_IOS27=1` |
| `oneios-tool kernel layout net` (was `layout.py` here) | Reads the two original classes from the kernelcache into `IONetworking-24A446-v54.json` (run by hand; needs `out/kernel-inputs/24A446/kernelcache.macho` and a `kernel.kc.prelink.json`) |
| `IONetworking-24A446-v54.json` | What the kernelcache says of `IOEthernetController` (0x118 bytes, 250 slots) and `IOEthernetInterface` (0x148 bytes, 221 slots): metaclass, vtable, each slot's target, pointer-authentication discriminator and whether the target is the family's code, the constructor, the base destructor. Addresses and numbers only: no Apple code, so it is committed |
| `oneios-tool kernel gen net` | Fetches IONetworkingFamily-188's headers, checks them against the record, compiles the sources, generates the bindings, makes the archive |
| `drivers/net/oneios_wifi_proto.h` | The station's messages (shared with `runtime/bridges/wifi`) |

## Why the original classes, and how they are checked

Apple's `com.apple.iokit.IONetworkingFamily` is a root of the collection, and 25 of the 130 roots link it (the
Skywalk family, the USB network classes, IOUserEthernet and others). Droid-VM, on the same 24A446 kernelcache,
compiles IONetworkingFamily-188 into its kernel and leaves Apple's copy out of its collection; here that would take
those 25 roots out too. So the Wi-Fi classes subclass the collection's own `IOEthernetController` and
`IOEthernetInterface`, as `hid/` does with `IOHIDDevice`, and the collection is not changed.

They are compiled against the headers of
[IONetworkingFamily-188](https://github.com/apple-oss-distributions/IONetworkingFamily) (APSL 2.0, commit `bb910e2`,
cloned once into `out/sources/IONetworkingFamily`) with `__PRIVATE_SPI__`, which is how Apple builds the family
(it changes `IONetworkController`'s and `IONetworkInterface`'s layout). That these headers describe the classes of
the iPhone's kernelcache is checked at every build, before anything else is compiled: a probe subclass of each
parent is compiled and its vtable is compared with the record, slot by slot: the number of slots (250 and 221), each
slot's discriminator (it is the hash of the mangled name and so of the method's name and argument types), and
whether the slot's function is the family's or the kernel's. One difference stops the build with the slot's name.
The instance sizes are asserted in `OneiOSWifiLayout.cpp` and compared with the live metaclasses at the start.

Calls into the family go through generated stubs (`bti c; b <name>.original`, the target an absolute symbol at the
function's address in the collection, which XnuPrelink's emitter retargets; `oneios-tool prelink stubs-check` checks
every one in `kernel.kc`): 159 functions on 2026-11-12, all of them virtual functions bound by their slot, the two
constructors and the two base destructors. **Nothing calls a non-virtual function of the family**: such a function
has no slot, so its address would have to be found by hand. The build fails with the name when a source starts to
use one. What that rules out is replaced as follows: `IONetworkMedium::medium()` and `addMedium()` by
`OSMetaClass::allocClassWithName("IONetworkMedium")`, the virtual `init` and `publishMediumDictionary`;
`setInterfaceSubType` by `OneiOSWifiLayout.cpp`; `OSDynamicCast` to a family class is not used.

The start (`register_classes`): loads `com.apple.iokit.IONetworkingFamily`, compares the live metaclasses with the
bound ones (address and instance size; another collection stops here with one line), then runs the archive's static
initializer inside the kernel's own module load and sets the two superclass links, as `hid/` does.

## The medium: what makes en0 a Wi-Fi interface for IO80211.framework

24A446's IO80211.framework (`__getIfListCopy`) lists the Wi-Fi interfaces by `SIOCGIFMEDIA`: the current medium's
type must be IEEE 802.11. The family answers that request from the controller's selected and active medium, so the
controller calls `setSelectedMedium` with its one medium (`kIOMediumIEEE80211Auto`) at its start and gives the same
medium to every `setLinkStatus`, link up or down. Without it the framework's list is empty, wifid does not take the
interface, and nothing ever asks for a scan (the first phone session). `docs/hardware.md` section 3 has the evidence.

## en0's name: the reserved unit

configd's InterfaceNamer (configd's `Plugins/InterfaceNamer/ifnamer.c`, `copyUnitForEstablishedInterface`) names a
network interface at once only when it knows it: its naming database (`NetworkInterfaces.plist` on the Data volume)
has the interface's prefix and **hardware address**, or the IORegistry reserves a unit for it (a property
`network-interface-unit-en`, one or two 32-bit units, on the interface or a parent in the service plane:
`NetworkInterfaceGetReservedRange`). Any other interface is new, and a new interface is named only once IOKit is quiet
(`waiting for quiet` in configd's log). IOKit's service root stays busy until the IOKit daemon (driverkitd on iOS) has
sent its dexts' personalities (`IOService::iokitDaemonLaunched`, the kernel's `KextLog: driverkitd is active`); 0042's
`oneios-iobusy:` lines name that root, `oneios,xnuhost (class IOPlatformExpertDevice)`, as the one busy service.

en0's address is wlan0's, which is a random one while One UI is not joined, so it changes between sessions and [I]
the database's entry did not match: en0 was then new and could wait for driverkitd. The iPhone's own Wi-Fi node reserves the
unit (24A446's device tree: `/arm-io/apcie/pci-bridge0/centauri-alpha` has `network-interface-unit-en = <0>`), so the
nub `oneios-wlan` has the same property now and InterfaceNamer names the interface en0 as soon as it appears. It still
refuses the unit when the database holds en0 at another registry path (`builtinAvailable`: then `has reserved unit 0,
but it's not available` in configd's log, and the wait for quiet as before).

**It did not make Wi-Fi earlier on the phone** (2026-11-13, main c1223f8): configd named en0 89 s after launchd with
`IOKit busy 0` (driverkitd was long done), `IFF_UP` 20 s later, wifid's first scan 70 s after that: about as late as
before the property. The PC took the reserved-unit path (`has reserved unit 0` in configd's log). So the quiet wait was
not what held en0 in that boot; what holds configd is being looked for (`docs/hardware.md` 3, "en0 late", and hosted
0061's sampler).

## Boot argument and log lines

`oneios-wifi=0` leaves the Wi-Fi out. The lines (`ONEIOS WIFI: ...`), in the order of a good boot: `classes
registered below the collection's IOEthernetController and IOEthernetInterface; starting /arm-io/net`, `on: the
phone's Wi-Fi, address ..; asking the host for its radio`, `the host has the phone's radio`, `first naming (en0 attached
to the network stack): by configd[PID], +S s after the driver's start, IOKit busy N` (one `first ...` line each for
the naming, `enable (IFF_UP)`, the first `Apple80211 request`, `power on`, the first `scan request` and `join
request`: who, when, and IOKit's busy count then; busy 1 at the naming means it did not wait for driverkitd, which
only a known address or the reserved unit allows; busy 0 says nothing by itself: compare the time with `KextLog:
driverkitd is active`), `the interface is enabled (en0 is up)`, `event N for en0, M bytes -> error` (the
first 24 events posted to the daemon, and any that fails: 10 is SCAN_DONE, 9 ASSOC_DONE, 4 LINK_CHANGED, 39 RSSI_CHANGED), `NAME[PID] gets|sets N: len .. val .. ->
error` (each Apple80211 request with the process that made it, for the first 150, then a type's first, and every
scan, join and leave), `NAME[PID]: interface request 0x..` (the first 24 other requests on en0), `NAME[PID] asks the
interface for a user client of type 0x.. -> 0x..` (the first 8), `scan
done: N networks`, `join: layout 656, authentication lower 0x.. upper 0x.., key of N bytes of kind K` (the request's
length, 656 on 24A446, picks its layout), `join: a network name of N bytes, a passphrase|a PSK|open`, `join done:
joined` or `join failed (status S, 802.11 code C)`, `link down (reason R)`, `signal: N dBm, noise N, N Mb/s: RSSI_CHANGED
record posted (592 B)` (the first six: "The signal" below), `power 0|1` (each change; `power 1 (as it was: no
event)` for the first four sets that change nothing), and once a minute while anything happened `60 s: events 10xN ...;
scans asked N (started, reused, joined, refused), done N (M networks), timed out N; records N; power sets N (changed N); by NAME
scans/records ...; signal records N (last N dBm, N Mb/s)` (the events posted by code, and who asked: the rate of iOS's requests; the signal part only when a record was posted). An `off: ...` line names what was missing. For a debugger:
`oneios_wifi_stage` (1 the family loaded, 2 the classes are the bound ones, 3 registered, 4 the controller
started), `oneios_wifi_requests`, `oneios_wifi_refused`, `oneios_wifi_rx`, `oneios_wifi_tx`, `oneios_wifi_dropped`.

## State

Built on the Mac (`HOSTED_OUT=radio`) and prelinked; the collection passes the import audit and the stub check.
What a boot on the phone showed: `docs/hardware.md` section 3, "Tested".

## Scan TIMESTAMP and channel list (fix-wifi-join, 2026-11-13)

`OneiOSWifi.cpp` fills the scan record's TIMESTAMP at 0x8d0 (it was zero, so CoreWiFi's auto-join filtered every
result out by age), answers `APPLE80211_IOC_CHANNELS_INFO` (207) from the host's channel list (`OW_CHANNELS`, which
the runtime sends), builds the supported-channel lists from it, and logs the first scan record of a boot
(`docs/hardware.md` 3, "Wi-Fi does not join"). Compiled in the integration kernel of 2026-11-13 (prelink audit 0
failures, stubs 666 good); not booted yet.

On the phone (2026-11-14) the record came out as written (`scan record 1 ... TIMESTAMP .. (3951 ms before now)`,
`channels info: 63 channels (the host's list)`), and auto-join still joined nothing. Since fix-wifi-join-2 the record
also carries PHY_MODE at 0x8e0 (the modes the band, rates and HT/VHT/HE elements show; it was zero) and an AGE (0x84)
as of the answer, and `scan record 1` (now in a shorter form the console keeps whole: `scan record 1 (2280 B): ch .. flags .. RSSI .. ... TIMESTAMP .. ns (.. ms ago) PHY 0x.. IEs .. B`) says the PHY mode. Why auto-join drops the results is to be read from
CoreWiFi's info-level lines, which hosted 0070 (`oneios-log-persist=com.apple.WiFiManager`) keeps.

## Events only for a change, scan records per reader (fix-settings-wifi-cpu, 2026-11-15)

`POWER_CHANGED` is posted only when a `POWER` set changes the state (every set posted one before); a scan request with
no radio is refused (`ENETDOWN`) instead of getting an empty `SCAN_DONE` at once; `SCAN_RESULT` keeps a cursor per
reading thread, reset by each finished scan (one cursor for all readers before); a scan request within 8 s of the end
of the last good scan gets its records again with no radio scan (locationd asked for two scans every 6 s on the PC);
and the `60 s:` rate line counts the events and requests. Why, and what the PC showed: `docs/hardware.md` 3, "Settings uses a full core while the password
sheet is open".

Built (`HOSTED_OUT=fixsw`; prelink audit 0 failures, `stubs-check` 666 good) and booted on the PC with `wifi=sim`: SCAN_DONE
20 a minute before and after (one per request: locationd's), radio scans 20 a minute before and 5 after. Not run on the
phone yet.

## en0 up at its attach (fix-wifi-late-enable, 2026-11-15)

`IO80211Interface::attachToDataLinkLayer` (after the family's) arms a thread call that sets `IFF_UP` with
`ifnet_set_flags` and `ifnet_ioctl(SIOCSIFFLAGS)` 50 ms later, so en0 is up when it is named, not when configd's
IPConfiguration gets to its service (49 s later on the phone of 8644ae9). `oneios-wifi-up=0` leaves it to configd. Line:
`en0 brought up by the driver when attached, +S s after the driver's start -> E`, or `en0 is up already (by configd)`.
Why and what the open source says: `docs/hardware.md` 3, "Wi-Fi off for three minutes".

## The signal (wifi-signal, 2026-11-23)

wifid follows the signal of the joined network by APPLE80211_M_RSSI_CHANGED (39), not by the RSSI request (16),
which it reads once at the join (24A446's `/usr/sbin/wifid`: `monitoring APPLE80211_M_RSSI_CHANGED failed`,
`Initializing lqm value: rawRssi %d, scaledRssi %f, ...`). Until then the driver posted only the join's LINK_CHANGED,
and the status bar's bars kept that signal for the whole session (the phone, 2026-11-23 18:24). Now `joined()` posts a
first record after LINK_CHANGED, and each `OW_STATE` of the host (every 2 s while joined) posts one when its RSSI is
3 dB or more from the last record's, or its transmit rate a quarter or more from it (`signal_due_locked`); a leave
starts again at the next join. The record is 592 bytes (`kLqmSize`), as 24A446's CoreWiFi reads event 39
(`CWFXPCRequestProxy`'s event handler refuses a shorter one: `Unexpected event payload length for
APPLE80211_M_RSSI_CHANGED`; the `CWFLinkQualityMetric` getters): RSSI valid at 0x00 and the RSSI (int32, dBm) at 0x04,
noise valid at 0x0e and the noise (int16) at 0x10, the transmit and receive rate in kb/s at 0x90 and 0x98 (the host
knows the transmit rate only: both get it). The event buffer of `post_event` is 16 + 592 bytes; hosted 0049 lets an
IEEE 802.11 event fill an mbuf cluster. Log lines: `signal: -56 dBm, noise -95, 433 Mb/s: RSSI_CHANGED record posted
(592 B)` for the first six records, then the `60 s:` line's `signal records N (last -60 dBm, 433 Mb/s)` (the events
show as `15+xN` there: codes above 14 share that slot). Built and prelinked with 0093 (`kernel.kc` `40eb1263...`); not
booted yet (docs/hardware.md 3,
"After the join"). Boot-arg `oneios-wifi-rssi=0` (2026-11-23, docs/switches.md) posts no record at all: the behaviour before this
change, read once at the driver's start, with the line `oneios-wifi-rssi=0: no RSSI_CHANGED records; ...`.
