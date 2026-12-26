# runtime/bridges: the host side of OneiOS's hardware

Owner: the bridges agent. What each device is, on the phone and for iOS: `docs/hardware.md`. The kernel side:
`drivers/`.

```sh
make test          # host unit tests (ASan, UBSan); no phone, no Apple files
make               # build/android/libonebridges.a, oneios-audio, bridgectl, wifictl   (NDK r28c)
tests/host.sh      # both; CI runs it (Linux only: on a Mac, runtime/host-tests.sh runs it in Apple's container)
```

| Folder | What |
|---|---|
| `include/bridges/bridges.h` | every bridge's C API, with no dependency on xnuhost |
| `include/bridges/devices.h` | the virtio devices on xnuhost's transport (`runtime/xnuhost/src/xnuhost.h`) |
| `port/` | the phone's port file (`port=FILE`, `ASOFT_PORT`): the strict reader and the store `bridges/port.h` (a key absent = the code's own value, empty = the phone has no such thing), which the sites with a phone-specific name read: zone types, case sensors, thermal rules, brightness, touch IC, light sensor, haptics device, battery and GPU nodes, Bluetooth and Wi-Fi names, the modem's bind ids; `tests/test_port.c`, `tests/golden-s25.port.conf` |
| `cpu/` | host topology from sysfs, the vCPU plan (E first, then P), thread placement, the cpufreq register window |
| `haptics/` | evdev force feedback (`sec_vibrator_inputff`), a worker thread, the iOS-to-effect mapping |
| `net/` | the old route, only with xnuhost's `wifi=tap`: tap back end, the built-in DHCP answer, `oneios-net.sh` (routing and NAT, root) |
| `user/` | `wifi=user` (no root): the Wi-Fi station of `wifi/` over one made-up access point and user-mode NAT (libslirp); `deps/build-deps.sh` builds libslirp and glib for the NDK; see "Overlay mode and wifi=user" below |
| `publish/` | `br_publish`: a file replaced whole by a rename, for what the overlay mode tells the app (brightness, vibration) |
| `wifi/` | the phone's Wi-Fi for iOS (`docs/hardware.md` section 3): wlan0 is the guest's en0. `frames.c` (which frames cross, coalesced frames cut), `station.c` (the guest driver's station messages, `drivers/net/oneios_wifi_proto.h`), `sim.c` (a made-up radio, xnuhost's `wifi=sim`), `wlan.c` (AF_PACKET, nl80211 scans and signal, wlan0's settings kept and given back; three threads), `supplicant.c` (joins through the vendor's wpa_supplicant), `aidl_parcel.c` + `aidl_binder.c` (stable AIDL over `/dev/binder` without Android libraries) |
| `bt/` | the Bluetooth HAL (HIDL 1.0/1.1) over `/dev/hwbinder` without Android libraries (two threads: one answers the HAL's callbacks, one makes the calls from a queue, so a vCPU never waits on the HAL); packet checks; `br_hci_hidl_probe` for xnuhost's start; `hci_sim.c`: the stand-in controller of `bluetooth=sim` (a boot with no phone): Command Complete with a 5.4 controller's return parameters for every command (Command Status for the ones answered that way), Unknown HCI Command for vendor commands, one made-up device ("OneiOS sim") heard by an LE scan, data dropped; `test_bridges.c` checks its answers |
| `qmi/` | the modem over QMI on QRTR (AF_QIPCRTR) with no Android library: framing, the name service, a client, typed GET messages, the read-only allow-list; `tools/qmictl.c` (`lookup`, `status`, `raw`, `watch`; read-only GETs are safe beside One UI); its own `README.md` |
| `audio/` | the back end xnuhost links (`backend.c`) and the AAudio helper process (`aaudio_helper.c` -> `oneios-audio`) |
| `baseband/` | the guest's baseband channel (`baseband.c`: one QMUX proxy per qmux interface), the data link (`celldata.c`) and the sound of a call (`callaudio.c`: while the modem lists a call that needs it, audioserver gets what One UI's Telecom sends: `g_call_sim_slot`, `g_call_state`, `setPhoneState(IN_CALL)`; at the end `g_call_state=1` and `NORMAL`) |
| `brightness/` | the panel's backlight (sysfs, the curve, fades, restore), the light sensor `als_rear`, `brightctl` (the phone test); its own `README.md` and `Makefile` |
| `battery/` | the phone's battery for iOS: Android's `power_supply` nodes read every 3 s, normalized, changes sent to the guest; `batteryctl` (the phone test); its own `README.md` and `Makefile` |
| `camera/` | the camera (fable-camera): the helper process `oneios-camera`, the frame ring, xnuhost's end (`libonecamera.a`) and `camctl`; its own `Makefile` and `README.md` |
| `devices/` | `bridge_dev.c` (`oneios,bridge`), `virtio_net.c` (`droidvm,net`; a frame of the Wi-Fi station's own type waits up to 50 ms for a guest buffer, any other is dropped when there is none), `virtio_snd.c` (`droidvm,virtio-snd`) |
| `tools/bridgectl.c` | tries each bridge on the phone without xnuhost (root) |
| `tools/wifictl.c` | the Wi-Fi bridge on the phone without xnuhost (root): `status`, `scan`, `join`, `restore` |
| `tests/` | `test_bridges.c`, `host.sh`; `test_hidl_binder.c` (`make test-binder`, part of `make test`): the HAL client against a fake hwservicemanager and IBluetoothHci on a real binder driver, a binderfs mounted in a user namespace (the PC kernel's `CONFIG_ANDROID_BINDERFS`; no root; skipped without it). A kernel whose `CONFIG_ANDROID_BINDER_DEVICES` is empty (Ubuntu's; the Mac's container kernel) mounts a binderfs with only `binder-control`: the test asks it for `hwbinder` (`BINDER_CTL_ADD`). The fake HAL retries `BINDER_SET_CONTEXT_MGR` while the last scenario's killed HAL still holds it (`EBUSY`, up to 2 s). On a Mac: `runtime/host-tests.sh`, in Apple's `container` with a kernel built with binderfs ([building.md](../../docs/building.md) section 4); `test_wifi.c` (in `make test`): the Wi-Fi bridge's frames, the DHCP reader (the REQUEST forms of RFC 2131 4.3.2, iOS's and another station's, and their log lines), station, parcels, join plan and callbacks; `test_aidl_binder.c` (`make test-binder`): the supplicant client against a fake service manager and supplicant on the same binderfs |

## Overlay mode and wifi=user (an Android app's sandbox, no root)

`xnuhost --mode overlay` (`config.c`, `xh_bridge_set_for`) is the third mode beside `bench` (no bridges) and `takeover` (all of them, root). It
has the four bridges that need nothing an app is refused, and its log (`bridges: mode overlay: on: ...` / `off: ...`) lists what it leaves off:

| Bridge | In overlay | What the app does with it |
|---|---|---|
| audio | the AAudio helper, started from `liboneiosaudio.so` beside the xnuhost executable (`audio-helper=` names another); it holds no descriptor of xnuhost's (the RAM and trap memfds are CLOEXEC, and the helper closes whatever else it was handed and logs which: `closed N inherited descriptors`); `ASOFT_AUDIO_MEDIA_VOLUME=keep` (an app cannot reach AudioSystem: iOS's volume is on the samples) and `ASOFT_AUDIO_MIC_AHEAD_S=0` (the microphone opens at the guest's first recording, not ahead) unless the environment says otherwise | nothing for sound out; the microphone needs `RECORD_AUDIO` and, in use, a foreground service of type `microphone` (not built) |
| battery | `/sys/class/power_supply` if readable, else the app's copy of that tree, `<session>/power_supply` (`battery-dir=` names another) | writes `battery/{capacity,status,present,temp,voltage_now}` and `{usb,ac,wireless}/online` from the battery broadcast, before xnuhost starts and at each change |
| brightness | iOS's level, as `<session>/brightness`: one decimal, 1..65535, proportional to light (the slider squared), replaced whole at each fade step; the number in it at the start is where iOS starts from. No backlight node, touch IC or light sensor | applies sqrt(level / 65535) to the screen window's brightness (the phone's own while the display is off or at the lowest level) |
| haptics | `<session>/haptic`: `SEQ LENGTH_MS AMPLITUDE`, `SEQ 0 0` stops; AMPLITUDE 1..255 | `Vibrator.vibrate(createOneShot(length, amplitude))` on a new SEQ |

Off: the CPU plan and cpufreq window, the Bluetooth HAL, the thermal reads and the host's clock, GPU and charging limits (hostcap), the touch
boost, wlan0 and the tap, the baseband (rild), the camera, the touch ICs and the backlight of sysfs. In overlay `wifi=auto|tap`, `baseband=auto` and
`bluetooth=hidl` are refused at the start with their reason, and the default Wi-Fi is `off`; `baseband=sim` and `bluetooth=sim` need no root and
work. `bridges=0` turns every bridge off in any mode.

**wifi=user.** The guest's en0 is a Wi-Fi station (`docs/hardware.md` section 3, `OneiOSWifi.cpp`): it scans, joins and passes frames only while
joined, and a "link up" the guest did not ask for does not connect it. So `wifi=user` is the same station as `wifi=sim` and `wifi=auto` talk to, with
one made-up open access point (`wifi-ssid=`, default `ASoftware`) that every join of its name succeeds on, and user-mode NAT behind it: libslirp
answers ARP and DHCP (10.0.2.15, router 10.0.2.2, DNS 10.0.2.3), and the guest's TCP, UDP and ping leave through ordinary sockets of the xnuhost
process. Nothing of the phone's routing is touched. iOS has to join the network once (Settings > Wi-Fi > ASoftware; it keeps it in the Data
volume afterwards). `wifi-dns=A,B,C` gives the host's nameservers (IPv4 literals; the app reads them from `ConnectivityManager`): xnuhost writes
`<session>/resolv.conf` and libslirp forwards the guest's DNS to the first; none given: 8.8.8.8, 1.1.1.1 (the tap path's). IPv6 is off, and the
guest cannot reach the phone's own 127.0.0.1. A network iOS remembers is joined without a scan (the record is made on the spot), and at the stop
(`br_user_close`) nothing a sending vCPU may hold is freed: later frames are refused. Log lines: `wifi: user: a made-up access point ...`, `the guest joined`, `DHCP: ...`, the totals
every 30 s while they change, with the guest's DNS counted (`DNS: 12 queries, 11 answers (1 negative)`: queries to port 53 and answers from it,
so an offline phone shows as queries with no answers); after 3 queries and 15 s with no answer at all the log says so once (`DNS: the guest asked N
times in S s and nothing answered: the servers the NAT forwards to (...) do not reply; is the phone online?`). `br_user_dns_stats` gives the counts to tests.

**What iOS needs of a scan record to join a known network by itself (2026-11-23, phone runs k2c and k2e).** A tap in Settings joins; wifid's own
auto-join never did, in any boot, with the phone online and the captive probe done: every one of its scans ended `results=0` after
`CWFFilteredScanResults: All scan results are filtered out ... scanResults count: 1`. The filter is CoreWiFi's: with the scan's maximum age
(`maxCacheAge` 0, 5, 10 or 20 s in the log) or minimum timestamp it drops a result by `-[CWFScanResult age]` = `(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)
- TIMESTAMP) / 10^6`, and `TIMESTAMP` is the 64-bit value at **offset 0x8d0 of the driver's 24A446 scan record** (IO80211.framework's
`__addScanResultToList`: `CFNumberCreate(kCFNumberSInt64Type, record + 0x8d0)`; checked in the iOS 26.6 cache, the same offsets as OneiOS's reading
of 24A446). The guest driver (`OneiOSWifi.cpp`) leaves it 0, so every record is as old as the guest's uptime (wifid logs `age=240250160ms (0)`, equal
to the guest's clock) and nothing is a join candidate; Settings' list and a tap do not go through that filter. This is the guest kernel's, not this
directory's: `ow_bss.age_ms` is all the driver gets from here, and it turns it into the record's time (`seen = now - age_ms`). The fix is
`wifi/guest-driver-scan-timestamp.patch` (for OneiOS's `kernel/patches/oneios-hosted/net/OneiOSWifi.cpp`; it compiles with the kernel build's own recorded
command, which reproduces the build's `OneiOSWifi.o` byte for byte); a kernel built with it logs `ONEIOS WIFI: first scan record with a time (TIMESTAMP)`.
Nothing in this directory changes with it: the made-up access point is "seen just now" (`age_ms` 0), the nl80211 radio gives its real age.

libslirp and glib are built for the NDK, static, by `user/deps/build-deps.sh` (libffi 3.4.6, pcre2 10.44, glib 2.80.5, libslirp 4.8.0 with
`patches/0001`: its resolver file is settable, an app has no /etc/resolv.conf) into `SLIRP` (default `/root/asoft-rootless/slirp-deps/prefix`);
without them xnuhost builds with a `wifi=user` that says "this build has no libslirp".

Tests: `make test` here (`test_publish` in test_bridges, `test_user_net` on the PC's libslirp, `check-user-net`: the same test with the NDK build
under qemu-aarch64, DNS forwarding included) and `make -C ../xnuhost check-overlay` (the test kernel in `--mode overlay` as an app starts it: the
helper found beside the executable, the files, the log's lists, then again with `wifi=user`).

## Into xnuhost (bridges -> booter)

Link `build/android/libonebridges.a` (static, no library beyond libc) and add `-I runtime/bridges/include
-I drivers/bridge`. Ship `build/android/oneios-audio` as `bin/oneios-audio` (0755), `net/oneios-net.sh` as
`bin/oneios-net.sh` and `build/android/wifictl` as `bin/wifictl` in the runtime package.

```c
#include "bridges/devices.h"

br_log_sink = xnuhost_log;                              // optional: (int level, const char *line)

// CPU, before the device tree is made and the vCPUs start
br_cpu_topology host; br_cpu_plan plan;
br_cpu_read("/sys", &host);
br_cpu_plan_make(&host, config.ncpu, false, &plan);     // machine.cpu_cluster[i] = plan.v[i].type
br_cpufreq *cpufreq = br_cpufreq_create(&plan, tid_of_vcpu);
xh_mmio_add(&(xh_mmio_region){ .base = CPUFREQ_BASE, .size = plan.nvcpu * BR_CPUFREQ_WINDOW, .name = "cpufreq",
                               .opaque = cpufreq, .read = cpufreq_read, .write = cpufreq_write });   // thin wrappers
// in each vCPU thread:            br_cpu_place(0, &plan, index);
// when a vCPU runs an iOS thread: br_cpu_place(tid, &plan, index); br_cpu_request(tid, &plan, index, br_cpufreq_requested(cpufreq, index));

// One window and SPI each, as for xh_virtio_blk_create
br_bridge_config bridge = { .haptic = br_haptic_open(NULL), .hci_factory = br_hci_open_hidl };
br_bridge_create(base0, spi0, &bridge);                 // device tree: /arm-io/bridge, "oneios,bridge"

br_net_config net; br_net_config_defaults(&net);        // set net.guest_mac to en0's address
br_virtio_net_create(base1, spi1, &net, br_net_open_tap);   // /arm-io/net; then run bin/oneios-net.sh up

void *audio_ctx;
const br_audio_backend *audio = br_audio_helper("/data/runtime/bin/oneios-audio", &audio_ctx);
if (!audio) audio = br_audio_null(&audio_ctx);
br_virtio_snd_create(base2, spi2, audio, audio_ctx);    // /arm-io/virtio-snd
```

- Every create returns NULL (with a log line saying why) when its Linux side is missing; a missing device only
  turns that feature off. `br_haptic_open` and `br_hci_open_hidl` returning NULL are fine to pass on.
- Threads: each bridge has its own (haptic worker, tap receiver, binder looper, sound capture). They take the
  device's lock with `xh_virtio_lock`, as `input.c` does. None of them uses signals.
- The network: `br_wlan_prepare("wlan0", session_dir, net.guest_mac)` then `br_virtio_net_create_backend(base, spi,
  &net, the returned open, br_wlan_send)`; `br_wlan_close()` at the stop (the network left, the supplicant as it
  was found, wlan0's two settings back from `session_dir/wifi.state`).
- Stop: on `SIGTERM`, `br_haptic_close()` (stops the motor), `br_wlan_close()` (and `oneios-net.sh down` with
  `wifi=tap`); closing the descriptors does the rest (the kernel erases a closed file's force-feedback effects; the audio helper exits when its socket closes).
- Everything is under `/dev`, `/sys`, `/proc/sys/net` and the session's own files: nothing of One UI's `/data` is
  touched. System state changed: wlan0's GRO and `disable_ipv6` and its IPv4 addresses, and the supplicant's
  networks (`docs/hardware.md` section 3, "Return": what is left after a kill, and why it does not break One UI's
  Wi-Fi). With `wifi=tap` instead: the tap, the policy rules and the two iptables chains, which `down` removes.

## On the phone

```sh
adb push build/android/bridgectl build/android/oneios-audio /data/local/tmp/
adb shell su -c '/data/local/tmp/bridgectl cpu'
adb shell su -c '/data/local/tmp/bridgectl haptic 200 1000'
adb shell su -c '/data/local/tmp/bridgectl haptic-pattern'
adb shell su -c '/data/local/tmp/bridgectl bt'            # with Bluetooth off in One UI's settings (see below)
adb shell su -c '/data/local/tmp/bridgectl audio /data/local/tmp/oneios-audio'          # 2 s, then 0.5 s
adb shell su -c '/data/local/tmp/bridgectl audio /data/local/tmp/oneios-audio 12 record' # 12 s, then the microphone
```

`bt` takes the controller from One UI's Bluetooth app if that app has it open: turn Bluetooth off first. It prints
`HAL 1.1 registered`, `bluetooth: HAL 1.1 found, initialising ...`, `bluetooth: HAL initialisation complete: the
controller is on (status 0)`, `state 1`, two events `<- type 4, 6 bytes: 0e 04 01 03 0c 00` (Reset) and `<- type 4,
12 bytes: 0e 0a 01 09 10 00 <address, low byte first>` (Read BD_ADDR), `bt: ok: 2 events ...`, then `ok`. The
bridge's own lines (`error: bluetooth: ...`) say which step failed: not registered / find denied, `initialize`
refused, or no `initializationComplete` in 15 s (then look for `avc: denied` lines with `hal_bluetooth` in dmesg). `haptic`
and `audio` are harmless beside One UI.

**Wi-Fi** (`build/android/wifictl`, `bin/wifictl` in the runtime package):

```sh
adb shell su -c '/data/local/tmp/oneios/runtime/bin/wifictl status'    # read only
adb shell su -c '/data/local/tmp/oneios/runtime/bin/wifictl scan'      # read only (one scan, 6 s)
adb shell su -c '/data/local/tmp/oneios/runtime/bin/wifictl join NAME PASSPHRASE'   # takes the Wi-Fi from One UI while it runs
adb shell su -c '/data/local/tmp/oneios/runtime/bin/wifictl restore /data/local/tmp/oneios/session/wifi.state'
```

`status` and `scan` change nothing and are safe beside One UI and beside a session. A pass, as on the phone on
2026-11-12 beside One UI: `wlan0: 8e:f6:ae:01:7e:c9`, `supplicant: service
android.hardware.wifi.supplicant.ISupplicant/default, station interface wlan0, address 8e:f6:ae:01:7e:c9, 0
network(s):`, `signal poll: none (not joined)`, `ok`; and for `scan` one line a network (access point, frequency,
signal, security, name) and `scan: 53 networks`, `ok`. An `error: wifi: supplicant: no ... from the service manager`
line is a lookup refused or a service not registered; `no station interface wlan0` is One UI's Wi-Fi off.
`join` is the whole host path with the tool as the guest: it takes wlan0 as a session does (the supplicant's
networks removed, wlan0's IPv4 addresses removed, GRO and IPv6 off), scans, joins, sends a DHCP discover and prints
the offer (`DHCP: 192.168.x.y offered by ...`), stays 5 s, leaves and gives wlan0 back. Not during a session
(xnuhost's bridge has the supplicant). The passphrase is on the command line: use it on your own phone only.
`restore` puts wlan0's GRO and IPv6 settings back from a killed session's `wifi.state`.

`audio` plays a 440 Hz tone at -30 dBFS (quiet at any media volume) for S seconds, then 0.5 s later a 660 Hz one
for 0.5 s (the helper's stream lingers: no new open), and with `record` takes 2 s of the microphone. A pass, as on
the phone on 2026-11-12 beside One UI: `oneios-audio: speaker open: 48000 Hz, 2 channel(s), none, sharing shared,
mmap 0, burst 1600, buffer 3200 of 4800 frames`, the `speaker stopped by the guest` lines with `0 underruns` and
`latency about 130 ms`, `audio: microphone: 92400 frames in 2 s (96000 expected), peak ... RMS -52.0 dBFS` (room
noise), `ok`. `0 frames` or `all zero` is a silenced microphone; an `open speaker: ...` line is AAudio's refusal
(then `dmesg | grep avc`). The other tools have not been run yet.
