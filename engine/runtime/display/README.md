# The display helper

Puts iOS's frames on the phone's panel during a OneiOS session. xnuhost keeps the guest's frame in a memfd and
serves it on `session/display.sock` (`docs/booter.md` 2.8); One UI's surfaceflinger and composer keep running and
hold the panel. `oneios-display` runs on One UI's side, as root, outside xnuhost's mount namespace: it takes the
frame from the socket and shows it on a surfaceflinger layer above everything else.

**Never run on a phone so far.** It builds, and the host tests pass; the first run is `displayctl test` below.

What the guest shows comes from its framebuffer driver (`kernel/patches/oneios-hosted/display/`): the kernel
console until `backboardd`'s first frame, then iOS. On the PC, `display-capture.py` in that folder is a client of
`display.sock` in this helper's place: it says when the picture changed and writes it as PNGs.

```sh
make               # build/android: oneios-display, liboneios-display.so, oneios-display.dex, displayctl
make test          # host tests: the socket protocol, the fit, the damage rectangles, the copy, displayctl,
                   # and the choice of the panel's native mode (tests/TestModes.java, on the host's JVM)
```

Needs NDK 28.2, a JDK (`javac`) and `d8` from the Android SDK's build-tools (`ANDROID_SDK_ROOT`, `ANDROID_HOME`,
or the SDK the NDK is in). No `android.jar`: the Java source reaches the framework by reflection only.

| File | What it is |
|---|---|
| `src/xhd.c`, `xhd.h` | the portable core: `display.sock` client (and the serving side for the tests), hello checks, damage rectangles, letterbox fit, row copy |
| `src/jni.c` | `liboneios-display.so`: the socket, the mapped frame, the copy into the layer's buffers, the stop signals |
| `java/OneiOSDisplay.java` | `oneios-display.dex`: the layers (`SurfaceControl`, `BLASTBufferQueue`), the panel's mode, the placement |
| `src/launcher.c` | `oneios-display`: finds the dex and the library next to itself and execs `app_process` (same pid) |
| `src/displayctl.c` | `displayctl`: the phone test; stands in for xnuhost with a moving pattern |
| `tests/test_display.c` | the host tests |

## How the layer is made, and why

By a dex that `app_process` runs, on the framework's hidden `SurfaceControl` classes: a `SurfaceControl.Builder`
BLAST layer with no parent, a `BLASTBufferQueue` on it, and the queue's `Surface`. This is what the OneOS fork's
`OneOSBootStatus` does for its entry and return screens (`switcher/patches/OneOSBootStatus.java`), which draw
while the framework is down, so it is the one way already shown to work with surfaceflinger alone on these
phones. `app_process` starts its own runtime; no zygote and no system_server are needed, only surfaceflinger and
servicemanager.

Not native libgui through `dlopen`: `SurfaceComposerClient` and `Surface` are C++ with mangled, unversioned
symbols and class layouts that change between Android releases (this phone is on Android 17), and there is no NDK
call that makes a parentless layer (`ASurfaceControl_create` needs a parent). The Java classes are the same
library underneath with a surface that changes far less; where a method was renamed, the dex falls back.

The frame's path is native all the same. The dex only makes and places the layers; the copy goes through the
NDK's `ANativeWindow` on that `Surface`, from the mapped memfd straight into the layer's gralloc buffer.

## What it does

- **Protocol.** Connects to `display.sock` (waiting for it to appear, `--wait`), works out the panel (below), sends
  `panel {"XHDP", width, height, hz, 0}`, the mode the layers will be placed in, from which xnuhost sizes the guest's
  frame in a session (`docs/booter.md` 2.8), then takes the hello and the memfd and
  maps the frame read-only. The session folder is writable by the guest, so nothing is trusted: the path must be
  a socket (not a link), the sizes are bounded, the stride must cover a row, the frame must fit in the memfd,
  flush rectangles are clipped, unknown messages are ignored.
- **Layers.** The frame's layer has buffers of the guest's size. The guest renders the panel's native mode
  (1440x3120), so in a session the layer covers the panel pixel for pixel: no matrix, no bars, no background
  layer (the log says `the frame is the panel's size: shown 1:1, not scaled`). A frame of another size (a
  mismatch: an override on xnuhost's side, or a panel that stayed in a lower mode) is scaled by the compositor
  to the largest rectangle of its aspect, centred, over a black layer that fills the bars (1320x2868 on
  1440x3120: 1436x3120 at x = 2). Both layers are at the top of the built-in display's stack.
- **The panel.** The modes come from surfaceflinger (`DisplayControl`, the way scrcpy reads them): the active
  one, and the native one, which is the largest the panel has at its highest refresh rate. With `--takeover` (a
  session: system_server is gone) a panel that One UI left in a lower mode (FHD+ 1080x2340 is One UI's default
  resolution setting) is put in the native mode: the display's desired mode specs are read, their default mode
  replaced and their refresh ranges opened to that mode's rate, and written back
  (`SurfaceControl.setDesiredDisplayModeSpecs`); the helper waits up to a second for the mode to become active.
  Then the display's projection is set to the active mode, unrotated, so the layer space is the panel's own
  pixels whatever rotation One UI left. If the mode is refused the panel stays as it was and the frame is
  scaled. The return restarts surfaceflinger, which forgets both. Without `--takeover` nothing of the display is
  changed and the logical size comes from the display manager. The layer votes for the mode's highest refresh
  rate (`setFrameRate`, 120 Hz on this panel), which is the rate the guest's vsync tick runs at.
  The specs are written in every takeover, also when the panel is in its native mode already (since 2026-11-17):
  One UI's last specs stay in surfaceflinger when system_server stops, and a hot or dimmed lock screen leaves them at
  `primaryRanges physical=[10, 30]` (the S25 Ultra, 18:15): a whole session ran at 30 Hz, the helper's buffers waiting
  3-6 ms each for surfaceflinger to let go. The vote alone cannot help: surfaceflinger lets a layer's vote leave the
  primary range only for a focused layer, and nothing has input focus in a session (the dump showed the vote, 120 Hz,
  and a frame rate override `{uid 0, 30 Hz}`). The helper logs the specs it found (`the display's mode specs as
  found: ...`). That Android 16 (One UI 8.5) has `setDesiredDisplayModeSpecs(IBinder, DesiredDisplayModeSpecs[])`, an
  array, not the single object of AOSP: the helper tries both, reads the specs back, and when they still stop below the
  mode's rate (or neither call exists) sends surfaceflinger's debug transaction 1035 with the mode's id, which holds that
  mode until surfaceflinger restarts (`service call SurfaceFlinger 1035 i32 ID` as root does the same; while it holds,
  surfaceflinger answers spec writes with success and ignores them).
  Whether One UI's resolution setting is a panel mode or only a logical size on this phone is not known; the
  helper's `panel modes: active ..., native ...` line of the first run says.
- **Own buffers (the default).** On Android 16 and later (ASurfaceControl_fromJava, setBufferWithRelease) the helper
  allocates four B,G,R,A AHardwareBuffers of the guest's size and hands xnuhost their dma-bufs (`xhd.h`: buffer,
  ready). xnuhost then writes each guest frame straight into a free one and names it (show); the helper sets it on
  the layer (`ASurfaceTransaction_setBufferWithRelease`) and gives it back with its release fence when surfaceflinger
  lets it go (release). The frame is copied once (guest pages to the buffer) instead of twice, and the helper does no
  copy at all: on the phone (2026-11-17, One UI, 120 frames a second) its CPU went from 6 ms a frame to 0.3.
  `--copy`, an older Android, or an xnuhost that does not answer the buffers within 3 s: the copying path below.
- **Frames (`--copy`).** One copy per frame, of the damaged rectangle only: the window copies back what the last buffer had
  and hands out the rectangle to draw. `B,G,R,A` buffers take the guest's bytes as they are (`memcpy`; the layer
  is marked opaque); if the phone gives no such buffer the helper falls back to `R,G,B,X` and swaps while it
  copies. Pacing is the buffer queue's: the next buffer is handed out when surfaceflinger has taken the last, so
  the loop runs at the panel's vsync and every flush that came meanwhile is one post.
- **Leaving.** On SIGTERM, SIGINT or SIGHUP it removes its layers and exits 0. When xnuhost closes the socket without
  that (since 2026-12-06, upstream OneiOS c5bdeea2), it removes its layers and **connects again**, up to 8 times
  (`connecting again (N of 8; a guest restart in place)`, as many as xnuhost's own in-place restarts,
  `XNUHOST_RESTARTS` in `runtime/xnuhost/src/main.c`): a guest restart in place (iOS restarting itself, or its kernel
  starting the Data store over for a new seed, the first boot of every new image) re-execs xnuhost, which makes
  `<session>/display.sock` again and waits 10 s for a helper. Before, the helper left there, xnuhost logged
  `display: no helper connected within 10 s`, and iOS ran on with nothing on the panel. When xnuhost ended for good the
  return kills the helper (`oneios_return.sh`); else its `--wait` ends the next connect, and the exit code is then 3.
  After the 8th reconnection a further close ends it with exit 0. A helper that a newer one superseded is told so first
  (`XHDX`, queued before the close) and exits 0 without connecting again: else the two would shut each other down in
  turn. Killed with SIGKILL, surfaceflinger drops a dead
  client's layers. The app's in-process screen (`app/src/main/cpp/xhscreen.c` in the app repository, adapted from
  `src/jni.c`) needs the same, and must treat `XHDX` as a stop: when its run loop ends with the socket closed and no stop was asked, connect to
  `<session>/display.sock` again (up to 8 times) instead of ending the screen; not done here.

```
oneios-display (--session DIR | --socket PATH) [--takeover] [--wait SECONDS] [--logical WxH]
               [--hz N] [--format bgra|rgbx] [--no-projection]
```

Exit codes: 0 the session ended or it was asked to stop, 2 usage or a missing file, 3 no socket or no usable
hello, 4 the layer's buffers failed, 5 an exception (the framework's classes changed; the trace is on stderr).

It grabs no input device, uses no realtime thread, writes nothing under `/sys/power`, and changes nothing that
outlives surfaceflinger.

## In a session

The OneOS fork (`oneios` branch) starts it from `oneios_switch.sh` once xnuhost runs, from the runtime the
preflight hashed: `runtime/bin/oneios-display --session <stage>/session --takeover --wait 60`, in a session of
its own, in the cgroup `oneios_session`, pid in `control/display.pid`, output in `control/display.log` (the
guest cannot write `control/`). It is not needed for the session to run: with a runtime that has no helper, or
a helper that fails, the session goes on with a dark screen and the way back works as before.
`oneios_return.sh` ends it after xnuhost (SIGTERM, one second, SIGKILL) before it restarts the composer and
surfaceflinger; the watcher kills it before it starts the return; the cgroup kill gets it in any case.

In the runtime package: `bin/oneios-display`, `bin/liboneios-display.so`, `lib/oneios-display.dex`.

## The phone test: `displayctl`

With One UI running, as root. `displayctl` makes a session folder of its own under `/data/local/tmp`, serves a
1440x3120 frame the way xnuhost does, starts the helper on it and draws for 5 s: eight colour bars, darker at the
top, inside a white frame two pixels wide, with a white square that bounces. Then it closes the socket; the
helper removes its layer and One UI is back. Nothing of the display's state is changed (no `--takeover`).

```sh
make -C runtime/display
adb shell 'mkdir -p /data/local/tmp/oneios-display-test'
adb push runtime/display/build/android/oneios-display runtime/display/build/android/liboneios-display.so \
         runtime/display/build/android/oneios-display.dex runtime/display/build/android/displayctl \
         /data/local/tmp/oneios-display-test/
adb shell su -c 'chmod 0755 /data/local/tmp/oneios-display-test/oneios-display /data/local/tmp/oneios-display-test/displayctl'
adb shell su -c '/data/local/tmp/oneios-display-test/displayctl test'
```

What to see: the pattern over everything (status bar and navigation bar included), the white frame whole on all
four sides of the picture, at the very edges of the screen when One UI's resolution setting is WQHD+ (with FHD+
or HD+ the test, which changes nothing of the display, shows the frame scaled to that size), the square moving smoothly, colours in this
order from the left: white, yellow, cyan, green, magenta, red, blue, dark grey. Red and blue swapped means the
buffer format is not what the copy assumed.

What to send back: the command's whole output. It ends with `displayctl: ok` when the helper connected, took
the frames and exited 0 after the socket closed. The helper's own lines (`oneios-display: ...`) say the guest
frame, the panel, the placement, the buffer it got and the number of frames.

Variants:

```sh
# longer, or another frame size (a mismatch: scaled, with bars)
adb shell su -c '/data/local/tmp/oneios-display-test/displayctl test --seconds 20 --size 1320x2868'
# options after -- go to the helper: the swapping copy, a fixed refresh rate
adb shell su -c '/data/local/tmp/oneios-display-test/displayctl test -- --format rgbx'
adb shell su -c '/data/local/tmp/oneios-display-test/displayctl test -- --hz 60'
# what surfaceflinger has while it runs (second shell)
adb shell su -c 'dumpsys SurfaceFlinger --list' | grep OneiOS
# clean up
adb shell su -c 'rm -rf /data/local/tmp/oneios-display-test'
```

If the helper hangs, `displayctl` ends it 3 s after the test; if `displayctl` itself is killed,
`adb shell su -c 'pkill -f OneiOSDisplay'` removes the layer.

## Not done

- No run on the phone yet, so every framework call is unproven on Android 17: the hidden methods used are all
  in `java/OneiOSDisplay.java`, and each has a fallback or a logged failure.
- The copy is not zero-copy. For that xnuhost would have to keep the guest's frame in a gralloc buffer
  (`AHardwareBuffer`) instead of a memfd and pass that; `virtio_gpu.c` and the socket's hello would change.
- The native-mode request (`setDesiredDisplayModeSpecs` by reflection) is unproven like the rest; a refusal is
  logged and the frame is scaled. At 1440x3120 a full-frame copy is 18 MB, 2.2 GB/s at 120 Hz when every frame
  is all damage.
- A guest that truncates the memfd kills the helper (SIGBUS) and the screen goes dark; the session and the way
  back are not affected.
- The guest can write the frame while a row is copied: tearing is possible, as there is no frame handshake in
  the protocol.
- Rotation: the picture is the guest's portrait frame; the panel is not rotated.

## When the panel goes dark while iOS draws (2026-11-12)

In the 15:35 session the helper printed `the socket closed after 7 frames` and `layer removed` about a minute into
the boot, while xnuhost went on flushing frames: the panel stayed dark until the helper was started again by hand
(the switch script's own command). Neither side said why. Now:
- xnuhost closes the helper's socket only when the helper is gone (`EPIPE`, `ECONNRESET`, `ENOTCONN`) and logs
  `display: the helper's socket is gone (...): closed`. Any other send error (a full queue, `ENOBUFS`, `ENOMEM`)
  drops that one flush and keeps the socket: `display: a flush to the helper failed (...): dropped, the socket
  kept (N so far)`, once per 1000.
- The helper logs why its read ended: `oneios-display: xnuhost closed the socket` or `oneios-display: reading
  xnuhost's socket failed: <error>`.
To get the picture back by hand during a session (as root on the phone, the switch script's own command):
`busybox setsid /data/local/tmp/oneios/runtime/bin/oneios-display --session /data/local/tmp/oneios/session --takeover --wait 60 >> /data/local/tmp/oneios/control/display.log 2>&1 &`
Not run on the phone yet.
