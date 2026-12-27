# drivers: the kernel side of OneiOS's hardware

Owner: the bridges agent. What each device is, on the phone and for iOS: `docs/hardware.md`.

These sources are built into the kernel (not loaded later). Each talks to its host bridge in xnuhost
(`runtime/bridges/`), never to hardware: One UI's kernel keeps the hardware.

| Folder | What | From |
|---|---|---|
| `bridge/` | `oneios_bridge_proto.h` (the message protocol, shared with xnuhost), `OneiOSBridge.c` (the guest end of the `oneios,bridge` virtio-mmio device), `oneios_bridge.h` (the API the drivers below use) | new; the transport follows UniXNU-droidvm's `DroidVMVirtioNet.c` |
| `haptics/` | `OneiOSVibrator.cpp` (the `vibrator` IOService and the closed-loop node), `OneiOSButtonHaptics.cpp` (off by default, `oneios-button-haptics=1`: a stand-in `AppleSPUHapticsAudioDriver` with the "Button Haptics Asset Interface", so that ButtonResolver gets ready; `docs/hardware.md` 5), `oneios_haptic.c` (the Actuator: the audio archive's Actuator IOAudio2Device and the stream node, requests to the host), `oneios_actuator.h` (samples to requests; host test `test_actuator.c`) | iOSPlus10 `2700-laurel-pmi632-haptics.patch`: the iOS side as is, the PMI632 motor replaced by the host |
| `bluetooth/` | bluetoothd's transport: `oneios_bt_sk.c` (the kernel control `com.apple.uart.sk.bluetooth` and its Skywalk kernel pipe: what iOS 27's bluetoothd opens; after UniXNU/QcaBluetooth's `qbt_transport.c`, APSL-2.0), `oneios_bt_ctl.c` (iOS 16's kernel control), `oneios_bt_dev.c` (`/dev` nodes), `oneios_bt_h4.c` (framing, answers; vendor commands as bluetoothd's own virtual controller answers them while bluetoothd is told `BT_HCI_TRANSPORT`), `oneios_bt_ios.c` (core), `oneios_bt.c` (start: the result line at the board's probe, bluetoothd's transport-encoding 10 and `BT_HCI_TRANSPORT=H4:POSIX` (`oneios_bt_env.h`, added at its exec by hosted 0087), the core, the controls and the nodes after the root mount), `OneiOSBluetooth.cpp` (device-tree nub: the address, transport-encoding), `test_bt_env.c` (host test, `drivers/tests/host.sh`) | iOSPlus10 `2600-laurel-bluetooth-wcn3990.patch`: the iOS side as is, UART/firmware/power replaced by the host |
| `brightness/` | `OneiOSBacklight.cpp` (the backlight service CoreBrightness drives; the host's light readings), `oneios_als_hid.h` and `OneiOSALSDevice.cpp` (the light sensor as a HID device; built into the hosted kernel's HID archive, `kernel/patches/oneios-hosted/hid`, not into this one) | iOSPlus10 `2201-laurel-backlight-panel-power.patch`, `9005-laurel-backlight-calibration.patch`: the iOS side as is, the DSI panel replaced by the host |
| `battery/` | `OneiOSBattery.cpp` (the `IOPMPowerSource` powerd reads: level, charging, power connected), `oneios_battery_props.h` (what is published for a host state and when powerd is told; host test `test_battery_props.c`) | new; shaped like UniXNU-droidvm's `DroidVMBattery.cpp`, fed by the host's messages instead of a goldfish device; `battery/README.md` |
| `camera/` | `oneios_camera.c` (the guest end of the `oneios,camera` virtio device: whole NV12 frames), `oneios_camera_dev.c` (`/dev/oneios-camera`), `oneios_camera_abi.h` (what the capture plug-in reads) | new; the node's layout is iOSPlus10's `/dev/negronicam` (HakiOS's, MIT) with finished pictures; `camera/README.md` |
| `cpu/`, `net/`, `audio/`, `gpu/` | notes only: these use UniXNU-droidvm's drivers unchanged, or are not built yet | `README.md` in each |

## Build

```sh
oneios-tool kernel drivers            # out/drivers/liboneiosdrivers.a + objects.json (the sources: drivers/sources.txt)
oneios-tool kernel drivers --check    # compile only, a few seconds
```

It needs the kernel build's compile records (`kernel/build-linux.sh` leaves them under
`out/kernel/unixnu/oneios/*/oneios/tree/build/xnu/ios-obj/<CONFIG>/`) and compiles each source with the recorded
command of its universe (Mach, BSD, IOKit) plus `-Wall -Wextra -Werror`. No Apple file is read.

## Into the kernel (drivers -> release-kernel)

1. Link `out/drivers/liboneiosdrivers.a` with `CONFIG_XNU_EXTRA_LD_ARCHIVES` (`-Wl,-force_load,...`).
2. Call `oneios_drivers_start()` once from the board's late probe, after the IOKit bootstrap (where
   `native_source_storage_start()` is called): it starts the bridge transport, haptics and Bluetooth. Each part
   prints one `ONEIOS <PART>: on|off: <why>` line and does nothing when its device or its host is missing.
   Its last call is `oneios_hid_input_start()`: the touch screen, the buttons and the light sensor's HID device,
   which subclass a class of the kernel collection and live in the hosted kernel's own archive
   (`kernel/patches/oneios-hosted/hid`); `OneiOSBridge.c` has an empty weak default for a kernel without it.
   The hosted bridge clears channel 7 key requests after the host returns their TX slots and clears replies
   after dispatch, before reposting the RX slots. See [KeyMint wrapping](../docs/keystore-tee.md).
3. Symbols it needs from the rest of the board: `armcpu_spi_attach` (ArmCpu). Everything else is XNU's.
4. For the CPU: `droidvm-amp.patch` in the series and `DroidVMCpufreq.c` in the board's devices archive
   (`cpu/README.md`).
5. No KernelConfigTables entry, no patch to XNU's `conf/files`: the vibrator service is made by hand.

Boot arguments: `oneios-bridge=0`, `oneios_haptic=0`, `oneios_haptic_ui=0`, `oneios_haptic_report=0` (no `ONEIOS HAPTIC: counters:` line), `oneios-button-haptics=1` (on; default 0), `oneios-button-haptics-slots=N`, `oneios_vib_cap=0`, `oneios_bt=0`, `oneios-bt-hci=0` (bluetoothd: the tree's transport-encoding as published and no `BT_HCI_TRANSPORT`; `=TRANSPORT:DRIVER` another of bluetoothd's pairs; default `H4:POSIX` with transport-encoding 10: `docs/hardware.md` 4, "Bluetooth powers on"), `oneios_bl=0`,
`oneios_bl_conform=0`, `oneios_battery=0`; `oneios-hid=0` (the HID archive: no touch, buttons or light sensor device).

## Device tree (drivers -> booter)

- `/arm-io/bridge`: `compatible = "oneios,bridge"`, `reg` (one 4 KiB virtio-mmio window), `interrupts` (its SPI),
  `dma-coherent`. Host device: `br_bridge_create()`.
- `/arm-io/cpufreq`, cpu nodes: `cpu/README.md`. `/arm-io/net`, `/arm-io/virtio-snd`: as booter's
  `runtime/loader/src/machine.rs` already names them.
- Bluetooth node: `docs/hardware.md` section 4, "Missing".
