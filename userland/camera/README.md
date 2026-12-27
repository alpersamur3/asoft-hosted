# userland/camera: the capture plug-in (iOS side of the camera)

Owner: camera (was fable-camera). The host side: `runtime/bridges/camera`. The kernel side: `drivers/camera`. The
whole path: `docs/hardware.md` section 7.

**State (2026-12-23): built on Linux for iOS 27.3 (24C69), checked against that build's own files; the picture and feed parts
run on the host (reader 22, picture 40, feed 100 checks). Not run in iOS.** The Mac test of 2026-11-12 (35 checks, macOS
27's CMCapture) was of the version before the signed class records and has not been repeated.

## 24C69 against 24A446 [F, read in 24C69's cache and files]

- `sCameraDriverInfo` still pairs `AppleH9CamIn` with `H9ISP.mediacapture` and `H9ISPCaptureDeviceCreate`; the class layout
  is the same (base version 1, device 3, stream 2).
- **The class records' pointers are signed** (arm64e, address-diversified, one discriminator a field; `CMDerivedObjectCreate`
  authenticates them). The version of 2026-11-12 had plain pointers and would have crashed `cameracaptured`. They are now
  declared with `__ptrauth` and the values read in `H16ISP.mediacapture`.
- The plist is `CMCapture.framework/V68/AVCaptureSession.plist` on the iPhone Duo. No number is built in: the plug-in takes the
  first `V1`..`V199` folder there is, resolves `deviceInfoBase` files, and reads the sensor ids from `CameraSetup.plist`. So
  one plug-in serves every build of iOS 27.

## Which camera is which

CMCapture picks a port by the device type of the plist's entry, so the plug-in makes a stream for the entries there are:

| Plist entry | Port the plug-in reports | Phone's camera |
|---|---|---|
| back wide | `PortTypeBack` | back |
| outer front (types 7, 11, 18, 19, 23, 25) | `PortTypeFrontSuperWide` | front |
| inner front (types 22, 24, 28) | `PortTypeRenoFrontSuperWide` | front |
| front (2, 17), only without the two above | `PortTypeFront` | front |

The outer and inner streams share the one front camera: the kernel has one reader, the stream started last gets the
pictures, the other black ones. A black picture is also what every output gets while the host has no camera (permission
refused, taken by another app, not in front): the graph never waits for one.

## Which way up

A frame's `orientation` is the clockwise turn that makes it upright on the screen it is shown on. CMCapture turns a port's
pictures itself, by [I, static reading of 24C69, phone upright] 90 for the back, 270 for the outer front and 0 for the
inner front. `oneios_camera_turn` gives the graph the picture turned so that both together come out upright. To be
seen on the phone: a wrong constant shows as a picture on its side, in one line of the `known[]` table.

## Where the camera broke (iOS's own log, sessions of 2026-11-12)

iOS's capture stack never touched our camera. Every start of `cameracaptured` (21 a session) logged, in order:

```
<<<< FigCaptureCommon >>>> fcc_probeCameraDriverService_block_invoke: Camera driver not started in time
<<<< FigCaptureCommon >>>> FigCaptureGetCaptureDeviceCreateFunction: Failed to load CaptureDeviceCreate function
<<<< BWFigCaptureDeviceVendor >>>> -[BWFigCaptureDeviceVendor _createDevice:reason:clientPID:figCaptureDevice:]: Cannot create device without create function!
<<<< FigCaptureSourceBackingsProvider >>>> csu_createSourceInfoDictionariesFromAVCaptureSessionPlistForCaptureDeviceIDs: Error -12786 while creating FigCaptureDevice.
<<<< FigCaptureSourceBackingsProvider >>>> cs_getBackingsForBuiltInCameras: 0 total in-memory backings
```

So every client saw no camera (`callservicesd`: "Supports Back Camera: NO"). The kernel side was up
(`ONEIOS CAMERA: on: 3 cameras from the host so far`), but nothing in iOS read it: the old plug-in was in no image,
and nothing would have loaded it.

## How iOS 27 finds a camera [F, read in the 24A446 shared cache]

- `fcc_probeCameraDriverService` (CMCapture) adds an `IOServiceMatching(name)` first-match notification for each row
  of its table `sCameraDriverInfo` and waits 5 s:

  | Service class | Plug-in that is `dlopen()`ed | Function looked up |
  |---|---|---|
  | `AppleCamera` | `/System/Library/MediaCapture/ISP.mediacapture` | `ISPCaptureDeviceCreate` |
  | `AppleH16CamIn` | `/System/Library/MediaCapture/H16ISP.mediacapture` (in the shared cache) | `H16ISPCaptureDeviceCreate` |
  | `AppleH13CamIn`, `AppleH10CamIn`, **`AppleH9CamIn`**, `AppleH6CamIn` | `.../H13ISP`, `H10ISP`, **`H9ISP`**, `H6ISP.mediacapture` | **`H9ISPCaptureDeviceCreate`** for H9 |

- `FigCaptureGetCaptureDeviceCreateFunction` loads the matched row's plug-in and symbol, and
  `BWFigCaptureDeviceVendor` makes every device with it: `create(allocator, options, &device)` (x0, x1, x2 at the
  call in `_createDevice:reason:clientPID:figCaptureDevice:`).
- So the camera enters **through Apple's own plug-in loader**: no method of CMCapture is replaced, no
  `DYLD_INSERT_LIBRARIES`. The kernel publishes `AppleH9CamIn` (no kext of the collection has that class; the name
  is only in the sandbox profiles), and this plug-in is `/System/Library/MediaCapture/H9ISP.mediacapture`. That
  folder is empty on the sealed OS volume; hosted patch 0056 shows the Data seed's folder over it. `AppleCamera` is
  left alone: the ANE driver and `mobilerepaird` look for it.
- The object layout, read in `H16ISP.mediacapture` (`kH16ISPCaptureDeviceBaseClass`, `kH16ISPCaptureDeviceClass`,
  `kH16ISPCaptureStreamBaseClass`, `kH16ISPCaptureStreamClass`), is HakiOS's iOS 16.5 layout, its pointers signed: base class version 1
  (size, equal, invalidate, finalize, description, copyProperty, setProperty, ...), device class version 3
  (ProcessingSessionCreate, RequestStreams, RelinquishStreams, PearlCalibration), stream class version 2 (Start, Stop,
  AddAttachmentsToSampleBuffer).
- Frames: `cameracaptured` runs sandboxed. Its profile lists `AppleH9CamInUserClient` among the user clients it may
  open; `/dev/oneios-camera` is not known to be allowed. So the plug-in reads frames through that user client
  (`drivers/camera/OneiOSCameraService.cpp`), and uses the node only where the user client is not there.

## Files

| File | What |
|---|---|
| `OneiOSCaptureDevice.c` | `H9ISPCaptureDeviceCreate`: a FigCaptureDevice with a stream for each camera of the table above. Formats, sensor ids and module facts from the system's own plists. Opens the camera at a stream's Start, never at RequestStreams; closes it at Stop, at RelinquishStreams and with the device |
| `oneios_camera_feed.c`, `.h` | one kernel reader for all streams: who gets the pictures, the black ones, the try again each second, closed before the last stop returns |
| `oneios_camera_picture.c`, `.h` | turn, centre crop, zoom and scale into an output (420f, 420v, BGRA) |
| `OneiOSCamera.c`, `.h` | the log (`ONEIOS CAMERA: ios: <process>[pid]: ...` to the unified log, `/dev/console` and `/private/var/oneios/log/camera.log`, each where the sandbox lets it), the off switch, a line when it is loaded |
| `oneios_camera_reader.c`, `.h` | the kernel's frames: AppleH9CamIn's user client (`-DONEIOS_CAMERA_IOKIT`, the iOS build) or `/dev/oneios-camera`; checks each header; a waiting read is ended by `oneios_camera_reader_cancel` |
| `build.sh` | `out/userland/camera/H9ISP.mediacapture` and `cdhashes.txt` |
| `tests/host.sh` | CI: reader, picture and feed (ThreadSanitizer) against stand-ins, then `host-mac.sh` |
| `tests/host-mac.sh`, `test_device_mac.m` | on a Mac, our create function under macOS 27's own CMCapture: the device is of `FigCaptureDeviceGetClassID`'s class; the stream answers (port, formats from a stand-in plist, pixel size, clock, supported properties); **macOS's `BWFigCaptureDeviceVendor` makes a `BWFigCaptureDevice` over ours with our function**; a frame from a stand-in node reaches the PrimaryScaler's handler, scaled into the test's pool (35 checks) |

What the property names are worth: they are HakiOS's (iOS 16). Every property iOS 27 asks for that is not answered,
and every one it sets that is not used, is logged once by name. That list, from the first session with the
plug-in, is the next step.

## Getting it to the phone

```sh
userland/camera/build.sh          # -> out/userland/camera/H9ISP.mediacapture, cdhashes.txt
# on Linux: IOS_CLANG, IOS_LD (ld64), IOS_SDK (a macOS SDK's headers) and IOS_TBD (stubs of the guest's cache) in the environment
# then the image build (docs/building.md section 1): the image hook takes out/userland/camera (ONEIOS_CAMERA_PLUGIN=DIR for another)
```

- The image hook (`roottweak` tweak `camera-plugin`) writes it to
  `/private/var/oneios/addons/MediaCapture/H9ISP.mediacapture` in the Data seed and its CDHash to
  `overlay/userland/owner-trust.json` (library validation in `cameracaptured`). **A new seed starts the phone's Data
  store over** (settings, joined Wi-Fi networks, everything iOS wrote).
- **Without a new seed (hosted 0195):** the file as `camera/H9ISP.mediacapture` in the boot add-on `kernel.kc.gpuaddon` and
  its CDHash as `<hash> camera/H9ISP.mediacapture` in `kernel.kc.gpuaddon.cdhashes`. The kernel mounts the add-on's folder.
- The kernel must have AppleH9CamIn and hosted 0056 (one kernel build has both).
- Off without a rebuild: the boot argument `oneios-camera-plugin=0` (no AppleH9CamIn, no mount), or the file
  `/private/var/oneios/camera/off` (the plug-in makes no device).

## What the capture graph asks for (iOS 27.3, 24C69)

The first phone run (2026-12-23) opened the Camera app with a black picture: CMCapture took the graph down while building it,
so no stream was started. Two causes, read from iOS's log and CMCapture's code:

- Back camera: `ModuleInfo` had no `ModuleLensID`, `ModuleActuatorID`, `ModuleIntegratorID` (`FigMotionProcessingUtilities.c`,
  -12783). V68's `FocalLengthCharacterization` tables list 0 for each, which stands for any part.
- Front camera: the formats' `SupportedOutputs` lacked outputs the source node looks for (`StillImageRaw` and others); it ends
  with -12780 and no message of its own.

The answers and the hooks in `OneiOSCamera.c` (failing connections named in the log, pocket detection, responsive shutter,
smart styles, the outputs' colour) are OneiOS upstream's (MIT, origin/main 5ca05ecc). The raw outputs are listed and never
written, so a photograph may still wait for raw frames. This version has not run in iOS yet.

## What the next session's logs must show

Kernel log (`xnuhost.log`):

```
ONEIOS CAMERA: on: 3 cameras from the host so far, 3 frame buffers of 3110464 bytes, interrupt
ONEIOS CAMERA: AppleH9CamIn published: CMCapture's probe loads /System/Library/MediaCapture/H9ISP.mediacapture
oneios-camera-addon: /private/var/oneios/addons/MediaCapture over /System/Library/MediaCapture: stage 5, status 0 (...)
ONEIOS CAMERA: user client opened by cameracaptured
```

iOS's log (and `xnuhost.log` too if the sandbox lets `cameracaptured` write the console): `Camera driver AppleH9CamIn
is active` in place of "not started in time"; `ONEIOS CAMERA: ios: cameracaptured[..]: loaded`; `the device made:
stream 0 Back Camera (17 formats)`; no "Cannot create device without create function". When the Camera app opens:
`device: streams asked for`, `the graph starts the stream`, `the first frame`, `PrimaryScaler: the first picture
given`. Lines that say where it stops: `error '...' trying to load dylib` (the mount or the trust list),
`stage 1 status 2` (no plug-in in this Data store), `the kernel's camera: Operation not permitted` (the sandbox
refused the user client), `no answer for X` (a property to add).

## Not done

1. Run in iOS. Whether the 27 capture graph takes this device as it is, what it asks that is missing (the log
   lists it), and whether it needs more of HakiOS's replaced methods (stabilisation, noise reduction, the portrait
   prewarm): not known.
2. The two front cameras at once: one phone camera cannot serve two sizes; the older stream gets black.
3. The device tree nodes for MobileGestalt (`/arm-io/isp` `camera-rear`, `camera-front`, `/product/camera`): the
   Camera icon is there without them on this image; with them and no frames the app hangs (iOSPlus10). Add them
   only once a preview runs.
4. Stills above 1920x1080; focus, exposure and zoom from the sensor; the torch; two cameras at once.
