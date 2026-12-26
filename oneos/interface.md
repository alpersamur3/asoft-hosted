# What the OneOS fork expects (session ABI 1)

Owner: oneos. The fork is `akshaynexus/OneOS`, branch `oneios` (`/home/akshay/Documents/GitHub/OneOS`), and the
submodule `app/` of this repository (`.gitmodules`: `branch = oneios`; CI builds the head of that branch, not the
recorded commit: `docs/building.md` section 7, `docs/releases.md` "CI and releases"; recorded: `0d8fdf5` (2026-11-23: fork branch `takeover-session` on `ff2e4a6`, not merged into `oneios`: the opt-in Android takeover, section 4a; Gradle tests on the build laptop (:core:model:test :core:safety:test :core:root:testDebugUnitTest): 715, 0 failures) on `ff2e4a6` (2026-11-23: fork branch `sm8850-support` on `5568231`, for `oneios`: the tribalfs packages from their three GitHub Packages registries with the environment's token first, JitPack never asked for them (YMGPwcca/OneOS `ab28274`, `590b4a6`); an early return writes the shmem THP mode back too, which the switch now writes only under its stop lock (part of their `403d8b4`); the Galaxy S26 Ultra warned with what is known, not refused (their refusal not taken: `docs/s26.md`); Gradle tests on the build laptop (:core:model:test :core:safety:test :core:root:testDebugUnitTest): 706, 0 failures) on `5568231` (2026-11-23: fork branch `s928w-support` on `726b66a`, for `oneios`: every S24 Ultra model number, the Canadian SM-S928W with its US bootloader and vendor model too, gets the SM-S928B's iOS 27 card, gate and switch, host-tested in `OneiosTest`, `ProfilesTest` and `OneiosScriptTest`; Gradle tests on the build laptop (:core:model:test :core:safety:test :core:root:testDebugUnitTest): 703, 0 failures) on `726b66a` (2026-11-23: fork `oneios` with `0cd45ad`, the boot screen's bar, and `2ef79b6`, CI signs with the shared key, merged into the upstream merge; the merged tree's Gradle tests on the build laptop: 701, 0 failures) on `6abbf5b`, 2026-11-22: upstream OneOS 0.5.32 to 0.5.35 merged (no change to session ABI 1 or the stage layout); before it `43fc1b3`:
upstream OneOS 0.5.31 merged, the on-phone kernel update with Apple's kernelcache fetched by the phone, Make iOS image
with `make-image` on a fresh phone, the pairing files of kb format 2 (no Python; `hello`'s `kb`), the shared debug key, a quick status (by the files' ids; the switch still hashes) and the setup steps on iOS 27's page, no change to session ABI 1).
Its side of this is `docs/oneios.md`, `switcher/assets/oneios_switch.sh`, `switcher/assets/oneios_return.sh`
and `app-android/app/src/full/assets/root/oneios_root.sh` there.

Anything below that the booter, release-kernel or image-build cannot meet: change it on the board
(`docs/agents.md`, Interfaces) and the fork follows. The fork reads only what is written here.

## 1. Runtime package (release-kernel packs it, booter's xnuhost is in it)

- Release asset of `akshaynexus/OneiOS`: `oneios-runtime-<version>-arm64.tar.zst`, and next to it
  `oneios-runtime-<version>-arm64.tar.zst.sha256` holding one `sha256sum` line (`<64 hex>  <file name>`).
  `<version>` is `[0-9A-Za-z][0-9A-Za-z._-]*`. The app takes the latest release, or a pinned tag.
  The app can also import the same `.tar.zst` from a file ("I have the file"), for builds before a release.
- The same release also carries the fork's APK, `OneOS-oneios-<versionName>-debug.apk` and its `.sha256`, built from
  the head of `oneios` by the same run (from 2026-11-15; `docs/releases.md`). Their names match no runtime pattern,
  so the app's runtime download ignores them. A release built "apk only" has no runtime and is never marked latest:
  the latest release always has the runtime asset. The notes name the fork commit and the APK's versionName and
  versionCode.
- zstd frame, window at most 2^27 (`zstd -19 --long=27` is fine), at most 512 MiB packed, 2 GiB unpacked.
- Plain ustar/pax/GNU tar, regular files and directories only (no links, no devices), relative paths without
  `..`, either at the top level or under one top folder. Paths match `[A-Za-z0-9_][A-Za-z0-9._+-]*` per segment.
- `runtime.json` at the top (first member if possible: the app then needs one pass):

```json
{
  "format": 1,
  "name": "oneios-runtime",
  "version": "0.1.0",
  "arch": "arm64",
  "session_abi": 1,
  "image_formats": [1],
  "xnuhost": "bin/xnuhost",
  "files": [
    { "path": "bin/xnuhost", "size": 1234567, "sha256": "<64 hex>", "mode": "0755" },
    { "path": "bin/stub", "size": 4096, "sha256": "<64 hex>", "mode": "0755" }
  ]
}
```

  `files` lists every file of the package except `runtime.json` itself. `mode` is `0755` or `0644`
  (default `0644`). A file not in the list, a listed file missing, a wrong size or SHA-256: the app refuses
  the whole package. `xnuhost` must be one of `files` with mode `0755`. `image_formats` are the image-set
  `format` values this runtime boots; the switch refuses an image set whose format is not listed.
- Only OneiOS's own code. Nothing of Apple's: the kernel collection with Apple's kexts is part of the image set.
- Optional, since 2026-11-24: `lib/guest/` holds our iOS plug-ins (the Metal plug-in `NativeAdrenoMetal.bundle` with
  its build record, the capture plug-in `camera/H9ISP.mediacapture`, their `NOTICE`), and `runtime.json` names them
  as `"metal": {"bundle", "record", "target", "cdhashes"}` and `"camera": {"path", "cdhash"}` (null without them).
  The app reads neither: `oneios-tool serve make-image` takes them from the staged runtime (OneiOS's
  `docs/image-format.md`, "The Metal plug-in of an image made on the phone"). They are ordinary `files` entries, so
  the app's unpacker and the switch's `runtime.sha256` check cover them; the switch hashes about 36 MB more.
- Optional, since 2026-11-25 (iOS 27.2.1 beside 27.0.1): another iOS build's kernel at `kernel/<build>/xnu.macho`
  (24B156: `kernel/24B156/xnu.macho` with its record), and `runtime.json` `"kernels"`: every kernel, the default's first,
  each `{"path", "build_id", "sha256", "xnu", "profile", "record", "build"}` (the `kernel` object plus the Apple build it
  pairs; an empty list without a kernel). `"kernel"` stays the default's (24A446), so an app before it reads the same.
  Another build's plug-ins at `lib/guest/<build>/` (the same three files), and `"metals"` and `"cameras"` list every
  target's, the default's first (`"metals"`: the `metal` objects; `"cameras"`: the `camera` objects plus the `target` of
  the Metal bundle beside them). `make-image` takes the kernel, the pairing files (`<stage>/kb-<build>/`) and the
  plug-ins of the image's build when the request names none; the app names `xnu` and `kb` for 24B156 itself.

### Phone checks in the package

`bin/gpuctl`, `bin/bridgectl`, `bin/brightctl`, `bin/displayctl` and `bin/camctl` are tools the fork's Hardware
checks screen runs as root beside One UI, never in a session (`oneios_root.sh check <id>`; the fork's
`docs/oneios.md`, "Hardware checks", has the command and the time limit of each). What the fork relies on, so
change these only together with the fork's `OneiosChecks.kt`:

- the file names above, and `bin/oneios-audio` as `bridgectl audio`'s argument, `bin/oneios-display` beside
  `displayctl`;
- exit code 0 for a pass; and the last line `ok` (bridgectl, gpuctl), `displayctl: ok`, `brightctl: ok`;
  `FAILED at: ...` (gpuctl; run with no argument it now also does `routes` and `large`, which add lines before the
  last one, `PASS`/`FAIL` per memory route among them, and pin about 100 MiB for a few seconds: same exit code and
  last line); `brightctl info`'s `panel: ...` line and `levels`' `restored N`; camctl's
  `back end: NAME, N cameras`, `frames: N read, M missed`, `picture: ...`, `wrote FILE.png`, and the failure
  lines of its README's table;
- `displayctl` makes its folder under `$TMPDIR`; `camctl --out FILE.png`;
- SIGTERM ends a tool (brightctl and displayctl put back what they changed on it). At its time limit the fork
  sends SIGTERM, 2 s later SIGKILL, and then writes the backlight level and the light sensor's `enable` back itself.

A tool the package lacks is shown as "Not in this runtime", not as a failure.

## 2. Image set (image-build)

- One `.tar.zst` the owner builds locally and imports in the app. Never downloaded. Same tar rules as above,
  window at most 2^27 (`zstd -T0 -19 --long=27`: the app decompresses on the phone and keeps the window in
  memory), any size that fits the phone; one file at most 16 GiB.
- `manifest.json` at the top (first member if possible):

```json
{
  "format": 1,
  "name": "oneios-image",
  "os": "iOS",
  "version": "27.0.1",
  "build": "24A...",
  "device": "iPhone18,2",
  "files": [
    { "path": "os.img", "size": 9876543210, "sha256": "<64 hex>" }
  ]
}
```

  `files` lists every verified file except `manifest.json` and mutable session config (`xnuhost.conf`,
  `overlay/userland/xnuhost.conf`; separated 2026-11-29 so editing session config never breaks image verification).
  The app checks `format`, every size and SHA-256 while it unpacks; root checks each file again as it writes it.
  Sub-folders are allowed (`overlay/...`). Keys the app does not know are ignored, so image-build may add its own.
- If `docs/image-format.md` says otherwise for any of these keys, tell oneos: the verifier follows that file.

## 3. Stage on the phone

`/data/local/tmp/oneios`, root:root, mode 0700. Separate from OneOS's Android stage (`/data/local/tmp/oneos`).

| Path | What | Written by |
|---|---|---|
| `bin/oneios_root.sh` | the app's root script (pinned by SHA-256) | app |
| `oneios_switch.sh`, `oneios_return.sh` | session scripts (pinned) | app |
| `runtime/` | the unpacked runtime package, `runtime.json` included; read-only in a session | app, as root |
| `runtime.sha256` | `sha256sum` list of `runtime/` | root at staging |
| `image/` | the unpacked image set, `manifest.json` included; read-only in a session | app, as root |
| `image.sha256`, `image.ids` | `sha256sum` list of `image/`; `dev:inode:size:mtime` of each file | root at staging |
| `config/xnuhost.conf` | optional mutable user/session config, outside `image/` and `manifest.json` (2026-11-29); overrides `image/xnuhost.conf` and `image/overlay/userland/xnuhost.conf`, survives image/runtime restaging. Visible to xnuhost as `/data/config/xnuhost.conf` | `oneios-tool phone conf` (and follow-up app `do_conf`) |
| `data/` | the guest's writable state (Data store, anything xnuhost keeps). Survives a new runtime or image | xnuhost |
| `session/` | this session: `xnuhost.pid`, `xnuhost.log`, `xnuhost.exit` (how xnuhost ended, the inner shell's record, section 4), `ready`, `return.request`, `tmp/`, the baseline | switch, xnuhost |
| `logs/` | earlier sessions' `xnuhost-<epoch>.log` (the last 5; the next switch moves `session/xnuhost.log` there, so the epoch is that switch's time and the file's own time is its session's last line) | switch |
| `switch.log`, `return.log`, `return.outcome`, `control/display.log`, `control/watchdog_feeder.log`, `control/usb.log` | the fork's own logs: the switch, the return with the watcher and the key readers, how the last return ended, the display helper's output, the watchdog feeder, the session's USB watcher (section 6a) | switch, return |
| `tool/` | `TMPDIR` of `runtime/bin/oneios-tool serve` (section 9) | root's `tool` |
| `kb/` | the kernel update's pairing files and Apple's decoded `kernelcache.macho` with `kernelcache.sha256` (fetched from Apple by the phone itself, kept for later updates; not under `runtime/` or `image/`) | root's `kbinput`, `kbcache` |
| `make-kernel/` | Update the kernel's work folder: `inputs/` (the fetched IM4P, removed after the decode), `kernelcache.macho` (the decode), `out/` (the built kernel.kc until `finish kernel`); removed by root's `kbclean` after a stop that cannot resume | oneios-tool, root |
| `make/` | Make iOS image's work folder (the tool's `make-image` `work`): `make/inputs/` the fetched IPSW members and `inputs.json` (kept: a later run resumes or reuses them; the set's images are hard links to them, so they cost no room twice), `make/build/` the build's own files (the copied `/private/var`, the seed, the decoded kernelcache, the prelink's work), removed by the tool at the end, on a cancel and on a failure (since 2026-11-21; before, this row said the whole `make/` went) | oneios-tool |

**What OneiOS's CLI writes there during a session** (`oneios-tool phone display-restart`, from the PC over adb;
`tools/oneios-tool/README.md`, "The session's own commands"; stand-in tested, not run on the phone): it ends the
display helper that `control/display.pid` names and starts another with the switch's own command line, in init's
mount namespace, so `control/display.pid` then names the new one and `control/display.log` goes on with its
lines; the return needs nothing new (it ends the helper by that pid file, and the helper is in the cgroup
`oneios_session`). With `--lib` or `--dex` it replaces `runtime/bin/liboneios-display.so` or
`runtime/lib/oneios-display.dex` and writes their lines in `runtime.sha256` and `runtime.ids` again, so the next
preflight's `check_list runtime full` passes with the new files. The fork has no mode for the restart
(`oneios_switch.sh`, `oneios_root.sh` at `3876dd5`); if it gets one (`oneios_switch.sh --display-restart`), the
tool should call it instead of keeping its copy of the start line.

## 4. How the switch starts xnuhost

After its preflight and the stop of One UI's zygote, `oneios_switch.sh` runs, as root (KernelSU's domain,
SELinux stays as One UI had it, usually Enforcing), detached, in a **new mount namespace**:

- The stage is bound over `/data`, so inside the namespace `/data` **is** the stage and nothing else of
  One UI's `/data` can be seen (no app data, no lock-screen or key files). `/data/runtime` and `/data/image`
  are read-only binds. `/system`, `/vendor`, `/apex`, `/dev`, `/proc`, `/sys` are the phone's own.
- Working directory `/data`. stdin `/dev/null`. stdout and stderr appended to `/data/session/xnuhost.log`
  (on the phone: `/data/local/tmp/oneios/session/xnuhost.log`).
- Command line (fixed for ABI 1):

```sh
/data/runtime/bin/xnuhost --session-abi 1 --mode takeover \
    --runtime /data/runtime --image /data/image --data /data/data --session /data/session
```

  The switch adds the session mode at the end: `--set session-mode=takeover` in the Android takeover (section 4a),
  `--set session-mode=hosted` otherwise (since 2026-12-08: a host row whose default is `takeover` made a hosted
  switch's xnuhost take the display SurfaceFlinger still held, issue #134).
  The same values are in the environment: `ONEIOS_SESSION_ABI`, `ONEIOS_MODE`, `ONEIOS_RUNTIME`,
  `ONEIOS_IMAGE`, `ONEIOS_DATA`, `ONEIOS_SESSION`, and `TMPDIR=/data/session/tmp`.
  The binary named by `runtime.json`'s `xnuhost` is what runs (the path above is the usual one).
- Must be runnable there: static, or linked only against `/system` and `/apex` libraries.
- **Who waits for it (the OneOS app after 0.5.80, fork branch `fix/xnuhost-end-record`, 2026-11-23).** The switch's inner
  shell (`oneios_switch.sh --inner`) starts xnuhost in the foreground and waits for it: a shell of its own writes its
  pid to `/data/session/xnuhost.pid` and `exec`s xnuhost, so that file holds xnuhost's own pid as before (xnuhost
  writes it again itself). xnuhost's parent is the inner shell, not init. Started in the foreground, xnuhost gets
  SIGINT and SIGQUIT at their default (a shell without job control starts a `&` command with both ignored). When
  xnuhost ends, the shell writes `oneios inner: DATE TIME xnuhost PID ended: exit N` or `... ended: killed by signal S
  (NAME)` (a wait status of 128 + S) to the log, and `pid PID exit N` or `pid PID signal S` to
  `/data/session/xnuhost.exit`, then exits with the same status. Up to the app 0.5.80 the shell `exec`'d xnuhost and nothing
  recorded how it ended (the phone, 2026-11-23 19:06: the log just stops). The watcher reads the record into
  `return.log` (section 5), and so does the return (`xnuhost's end, as its inner shell recorded it: ...`), which
  ends the inner shell only after xnuhost's stop. Nothing for xnuhost to do: an exit code below 128 is still how it
  says why (the codes of `docs/booter.md`).

What is running around it: One UI's kernel, init, vendor HALs, **surfaceflinger and the vendor composer**
(left running for a root SurfaceControl layer, plan section 5.5), audioserver, netd, vold, keystore2, the
radio. The switch holds the kernel wakelock `oneios_session` for the whole session (One UI's power manager is
gone), and feeds Samsung's software watchdog. It saves One UI's clock caps (each cpufreq policy's
`scaling_min_freq`/`scaling_max_freq`, `/sys/kernel/gpu/gpu_max_clock`, KGSL's `max_gpuclk`) and, once system_server
is gone, writes the hardware's range (with `clocks-top=oneui` from `xnuhost --host-info`, the S25 Ultra's row since
2026-12-08: the CPU ceilings `scaling_max_freq` and `cpufreq_max_limit` stay at One UI's values, never under 60 % of
the top; the floors and the GPU are lifted as before); the return writes One UI's values back before zygote
(`docs/hardware.md` 7d).
**Asked of the fork, not done yet (fix-ram-hugepages, 2026-11-15):** the same for
`/sys/kernel/mm/transparent_hugepage/shmem_enabled`: save it, write `advise` (Linux's default is `never`; GKI 6.1 has
`CONFIG_TRANSPARENT_HUGEPAGE=y` and `..._MADVISE=y`), and write the saved value back at the return before zygote.
With `advise` only mappings that ask (`MADV_HUGEPAGE`: xnuhost's window of the RAM memfd) get 2 MiB shmem pages, so
One UI's own shmem is not changed. xnuhost writes nothing there: it reads the file at start and logs `memory: 2 MiB
host pages: yes, ...` or `no (shmem_enabled never: ...)` (`docs/booter.md` 2.2, "2 MiB pages"). Gone: zygote, zygote_secondary, system_server and every app. So no InputDispatcher: read
`/dev/input/event*` yourself. Do not `EVIOCGRAB` the volume-key device (see 6), or handle the chord yourself.

**The display helper and the boot screen (rule, 2026-11-14).** The switch starts `bin/oneios-display` with a fresh
`control/display.log` (the last session's moved to `display.log.1`, OneOS `fix-bootui-handoff`) and its pid in
`control/display.pid`. Every helper of the session, also one started again by hand, has its pid appended to
`control/display.pid` and its output appended to `control/display.log` (`runtime/display/README.md` has the command).
The fork's boot screen (z 2,000,000,000) ends when a helper in `control/display.pid` logs `oneios-display: first frame
posted` (or `layer up` after `session/ready`); the helper's layer (z 2,147,483,646, opaque) is above it. The
helper does not re-create its layer at a display off or on: iOS's display off is a black frame on the same layer, so
once the helper has posted, the boot screen shows through only when no helper runs.
**Since 2026-11-15 both markers mean "iOS shows something"** (the fix of the black screen between the boot screen
and the Apple logo, phone, main 3233fed): `session/ready` comes at the guest's first frame of its own that is not
all black (below, "Ready signal"), and a helper started with `--session` posts nothing, so logs no `first frame
posted` and leaves the boot screen visible under its empty layer, until `session/ready` exists. Its line then reads
`oneios-display: first frame posted (...; held T s for session/ready, N wakes for flushes not shown)`; the prefix the fork
matches is unchanged. A helper started again in a session that is already ready posts at once. The fork's rule
(`display_up`), its 30 s rule for a renderer that never drew and the dead-man timer need no change.

**The boot screen's files (`control/bootui/`, the fork's `oneios_switch.sh`; a bar since 2026-11-22).** Root's,
written only by the switch, its feeder (`--bootui`) and the return; the guest cannot write there. `title`,
`system_name`, `status` (one line: the step running now, a panic, or why xnuhost ended), `hint` (the way back),
`verbose` (1), `native` (1 once the helper set the display's projection to the panel's mode), `icon.png`,
`generation`, `ready`, `stop`, `supervisor`, `worker`, `feeder.pid`, `events.log`, `renderer.log`, and for the bar:
`progress`, one line `<step> <steps> <fraction>` (e.g. `7 12 0.235`: step 7 of 12 runs, the bar is 23.5% full; the
fraction never goes back within a boot, is 1.000 at step 12, and starts again with a restart in place), and
`next`, the next step's name (empty at step 12 and after a panic; "Going back to One UI" once xnuhost ended).
Both are written whole (a temporary file, then `mv`) and only when they change, at most once a second; the return
removes them. The twelve steps, the log line that begins each and their measured lengths are in the fork's
`docs/oneios.md`, "Boot screen"; the lines are listed in section 8 here. `oneios-tool phone status` prints both
(`boot screen: step N of 12, P%, next: ...`).

## 4a. The session mode: hosted, or the opt-in Android takeover (2026-11-23)

The owner (2026-11-23): YMGPwcca/OneOS's Framework-takeover experiment as an option, the "Android takeover" that the
iOS-first plan grows ([docs/plan-ios-first-session.md](../docs/plan-ios-first-session.md) section 5a). Off by default.
The fork's side: its `docs/oneios.md`, "Android takeover" (fork branch `takeover-session`). **Not run on a phone yet.**

**The setting the switch reads.** `session-mode=hosted|takeover`:

1. root's `switch <versionCode> <ack> takeover` (the iOS 27 card's Switch sheet, its "Android takeover (faster,
   experimental)" box, offered on the S24 Ultra and S26 Ultra profiles only) passes `ONEIOS_SESSION_MODE=takeover`;
   without the third word nothing is passed;
2. else the last `session-mode=` line of `image/xnuhost.conf`, then `image/overlay/userland/xnuhost.conf`, then (once
   the fork follows `config/xnuhost.conf`) `config/xnuhost.conf`;
3. else `hosted`.

**Follow-up asked of the fork (2026-11-29, updated 2026-11-30 for issue #109):** xnuhost and `oneios-tool` support
mutable session config at `$STAGE/config/xnuhost.conf` (outside `image/` and `manifest.json`), and `image verify`,
archive verify, and `phone image-check` all skip session config (`xnuhost.conf`, `overlay/userland/xnuhost.conf`) so
edits never break verification. For backward compatibility with OneOS app `<= 0.5.104`, `oneios-tool image manifest`
(since 2026-11-30, issue #109) keeps listing `overlay/userland/xnuhost.conf` in `manifest.json` when present on disk so
`oneios_root.sh`'s `conf_lists` / `manifest_refile` does not block the Switches UI or Edit file; `phone manifest DIR`
also inserts a missing `overlay/userland/xnuhost.conf` entry when repairing a `v0.1.54` manifest. Still needed in the
`app/` (`akshaynexus/OneOS`) submodule:
(a) `oneios_switch.sh`'s preflight (`session_mode_pick`, `display_back_pick`, `takeover_stops_pick`, `takeover_conf`,
`takeover_checks`, `--stop-loop`) still reads only `$STAGE/image/xnuhost.conf` and `$STAGE/image/overlay/userland/xnuhost.conf`
(it should append `$STAGE/config/xnuhost.conf` last, and bind-mount `/data/config` read-only in `--inner`);
(b) `oneios_root.sh` `do_conf` (`CONF_REL=overlay/userland/xnuhost.conf`, `conf_lists`, `manifest_refile`) still edits
`$STAGE/image/overlay/userland/xnuhost.conf` and requires it in `manifest.json` (it should switch to
`$STAGE/config/xnuhost.conf` and drop the manifest/list rewrites, and `OneiosSwitchesActivity.kt` /
`OneiosConfEditActivity.kt` should show the specific error rather than the generic `"oneios-tool did not start"` header).
All other xnuhost settings in `$STAGE/config/xnuhost.conf` already work immediately without a fork update because
`--inner` binds `$STAGE` to `/data`.

`hosted` is the session of sections 4 to 6 exactly as it was: no file, no line, no step, the same xnuhost command line.
Another word is refused by the preflight (`session-mode 'X' ... is not hosted or takeover`).

**`takeover`, before anything changes** (the switch's preflight; each a `PREFLIGHT REFUSED` line, One UI untouched):
the stop list `takeover-stops=` of the image's `xnuhost.conf` (below) must be `default`, `none` or names of the list,
each once; xnuhost of the staged runtime is asked, `runtime/bin/xnuhost --host-info [--config <each image xnuhost.conf>]`
([docs/booter.md](../docs/booter.md) 2.9d); its line must say `takeover=yes` (the host table's S24 Ultra and S26 Ultra
rows); a runtime without `--host-info` (from before 2026-11-23) is refused, and so is one from before `takeover-stops=`
when the image names it (xnuhost then refuses the conf); at least one cpufreq policy and the cell's temperature must be
readable. The preflight then prints `Session mode: Android takeover (session-mode=takeover, from the app|the image's
xnuhost.conf; host-info's line): iOS gets the touchscreen alone; Android's services stopped for the session: NAMES
(from the default list|the image's xnuhost.conf (takeover-stops=...)); a CPU cap from the cell's temperature (50 C
up); ...`.

**The stop list** (`takeover-stops=`, takeover-stages 2026-11-23; the plan's stage 2b): services of One UI's zygote's
restart list that no bridge of a session uses. Every return restarts that list already (section 6), so a stop adds no
new step to the way back. `default` (or no line): `cameraserver` (the camera bridge uses the provider HAL, not it),
`mediaextractor`, `media.tuner`, `perfmond`, `wificond` (the Wi-Fi bridge scans by nl80211 itself).
`mediametrics`, `netd`, and `media` only when named (`takeover-stops=cameraserver,...,mediametrics,netd,media`):
`mediametrics` was removed from `default` on 2026-11-28 because `oneios-encoder`'s `AMediaCodec` blocks in
`libmediametrics` when `mediametrics` is held stopped; a Wi-Fi join and an encode without `netd`/`media` are not yet
checked on the phone. `none`: no stop. A service is stopped only when `init.svc.NAME` says `running`
and an `.rc` file of `/system`, `/system_ext`, `/product`, `/vendor`, `/odm` or `/apex/*/etc` defines it without the
`critical` option; otherwise it is named in the line as not stopped (`no such service`, `critical in its .rc`, `no .rc
names it`). xnuhost checks the same word (`config.rs` `TAKEOVER_STOPPABLE`) and names it in its takeover line.

**What the mode changes, and how each is put back:**

| What | Who | Put back |
|---|---|---|
| xnuhost's command line: section 4's, plus `--set session-mode=takeover` (`--inner`, from `control/base/mode`) | the switch | - |
| `EVIOCGRAB` of the native touchscreen `sec_touchscreen` (never a key device: the chord's devices are read as always) | xnuhost | the kernel, when xnuhost's file closes: every exit, a SIGKILL, the return's kill of the namespace |
| `setprop ctl.stop NAME` of each service of the stop list (`takeover_stops`, after zygote's stop, system_server's end and the cap's start, before the stop loop and xnuhost): each name written to `control/base/stopped` before its stop; then up to 5 s for init to say each is no longer running, so `ram=auto` sees the RAM they held. Line: `Android takeover: stopped NAMES (from ...; control/base/stopped)[; not stopped: NAME(why) ...][; still running after 5 s: ...]; host MemAvailable A -> B MiB`. Nothing persistent: a reboot brings each back | the switch | the stop loop keeps them stopped (another service's `onrestart` can start them); the return starts them with zygote's restart list in Gate B (`ctl.restart cameraserver`, `ctl.start media mediaextractor mediametrics`, `ctl.restart wificond`, `ctl.restart perfmond media.tuner` when they ran at the switch), then for each name of `control/base/stopped` (only names of the list) one more `ctl.start` if it does not run and up to 10 s for `init.svc.NAME=running`, before One UI's zygote; a stopped `netd` gets `ctl.start` instead of `ctl.restart` (init runs `onrestart` only for a running service) and zygote is started at once. `return.log`: `Android takeover: its stops run again: NAMES (control/base/stopped)` |
| The memory steps (`takeover_memory`, takeover-ram 2026-11-23, right after the stops, before the stop loop and xnuhost; [docs/booter.md](../docs/booter.md) 2.9d "More RAM in the takeover"), from the last line of the image's `xnuhost.conf` files: `takeover-reclaim=1` (the default; `0` off): `sync`, `echo 3 > /proc/sys/vm/drop_caches`, `echo 1` to each `/sys/block/zram*/compact`; line `Android takeover: caches dropped, zram compacted on N device(s) (takeover-reclaim=1; nothing to put back); host MemAvailable A -> B MiB, MemFree .. -> .. MiB, zram's RAM .. -> .. MiB, dma-buf heap pools .. -> .. MiB`. `takeover-swappiness=N` (0-200; `keep`, the default: nothing): One UI's `/proc/sys/vm/swappiness` written to `control/base/swappiness` first, then N; line `Android takeover: vm.swappiness OLD -> N for the session (takeover-swappiness=N; control/base/swappiness: the return writes OLD back)`. A word it does not take is logged and changes nothing (xnuhost's `--host-info --config` in the preflight refuses it first) | the switch | the caches: nothing (they fill again as One UI reads). `vm.swappiness`: every return (both of its ways: One UI stopped, and a switch that ended before) writes `control/base/swappiness` back and reads it back (`return.log`: `vm.swappiness back: OLD`; a failed write is logged, never the failsafe: a restart sets One UI's own) |
| `scaling_max_freq` of each cpufreq policy that `clocks_save` saved, lowered by the CPU cap (`oneios_switch.sh --cpu-cap`, in init's namespace, root cgroup, no OOM score or nice of its own) from the cell (`power_supply/battery/temp`) only: level 1 (80 % of the policy's top) at 50 C, level 2 (60 %) at 52 C, level 3 (60 %, and `session/return.request` `thermal: the Android takeover's limit: cell ...`) at 55 C; down one level when the cell is 2 C under it for 3 readings (2 s each). The case (`lrp`, else `sec-ap-thermistor`) is read and logged (`?` when it cannot be read), never a level. Never `scaling_min_freq`, a thermal node, a GPU node, `/sys/power` | the switch's cap | the return: `control/cpu-cap.off`, the cap killed and waited for (2 s), then section 4's clock restore writes One UI's saved values (on every path that stopped One UI, a killed xnuhost's too) |
| `control/base/mode` (`takeover`), `control/base/stopped`, `control/base/swappiness`, `control/cpu-cap.{pid,level,log,off,ended}` | the switch, the cap | the next switch removes `control/` |

**Why the cap acts on the cell only, from 50 C** (re-judged 2026-11-23). The first cap (the case at 46/48/50 C, the cell
at 46/47/48 C) was a guess from YMGPwcca's limits. The hosted sessions of 2026-11-23 (`out/session-logs/2026-11-23-mac-*`)
run with no cap of ours either (One UI's SSRM goes with system_server in both modes), on the kernel's own trips (the SoC
at 92-95 C), with the case at 44-50.1 C and the cell up to 43.6 C: that cap would have cut the clocks at once and ended
the session at the case's 50 C. The case is the skin, not the hardware, and the kernel's junction trips already protect
the SoC. What nothing in a session guards is the cell while the SoC heats it (the kernel's battery driver stops charging
and, far higher, shuts the phone down, but caps no CPU), so the cap keeps only that, above anything a hosted session
reached and under the usual 60 C discharge limit of a Li-ion cell [a guess: Samsung's own battery limits were not read
on the phone].

**The stop loop, both modes** (stage 2a, takeover-stages 2026-11-23). `oneios_switch.sh --stop-loop XNUHOST` keeps
zygote, zygote_secondary, `bootanim` and every name of `control/base/stopped` stopped. It runs `XNUHOST --prop-wait 60
init.svc.NAME=running ...` ([docs/booter.md](../docs/booter.md) 2.9d), which sleeps on init's property area until one
of them says running: no process while nothing starts (it was three `getprop` every 0.2 s, 15 processes a second). On
a wake it stops what runs (`ctl.stop`) and looks again after 0.2 s. A runtime without `--prop-wait` (it answers 2),
or `stop-loop=poll` in the image's `xnuhost.conf` (docs/switches.md; the last such line, as for `takeover-stops=`): one
look a second. `control/stop-loop.log`: how it waits, a line for each stop, `ends: N stops in the session`; the
wait's pid in `control/stop-loop.wait.pid`. The return writes `control/stop-loop.off`, kills the wait by that pid (only
a process whose command line is that wait), so the loop ends at once, and logs `stop loop: N stops of a service that
ran again; keeps ... stopped: waits on ...`.

Nothing else: the same zygote stop, watchdog feeder, wakelock, USB watcher, display helper and boot screen as `hosted`.
What the experiment had and this mode does not ([docs/s26.md](../docs/s26.md)): a restart as the only way back, a fixed
60-600 s deadline, `oom_score_adj -1000` on its workers, a 40 % cap from the first second, KEYCODE_WAKEUP pulses, the
S26-only watchdog path, the one-shot APFS clone.

**The way back** is section 6's, unchanged: the chord and the in-place return first. In this mode the return adds three
reasons for its failsafe restart, each where the in-place return cannot put One UI back: a stopped service that does
not run again (`FAILSAFE: the Android takeover stopped NAME for the session, and it does not run again
(init.svc.NAME 'STATE')`, before One UI's framework starts), the cap still running 2 s after it was killed (`FAILSAFE:
the Android takeover's CPU cap (PID) could not be ended`), and a policy's `scaling_max_freq` that cannot be written
back while the cap was at level 1 or more (`FAILSAFE: the Android takeover's CPU cap is still in force: NODE could not
be written back`). At level 0 a node that cannot be written back is logged only, as in `hosted`. `return.log` says
`Android takeover: its CPU cap ended at level N (...)`.

## 5. What xnuhost must do for the switch

- **Stay in its mount namespace**, with every process it starts (iOS task processes included). The return
  kills by namespace; a process that leaves it is a failed return and the phone reboots.
- **Write only under `/data/data` and `/data/session`.** Never to anything of One UI's.
- **Ready signal:** create the file `/data/session/ready` when the guest's first frame is on screen
  (or when it would be, while there is no display yet). With the guest's framebuffer driver
  (`kernel/patches/oneios-hosted/display/`) that is the first frame of backboardd's **that is not all black**
  (since 2026-11-15: its first frames are black, and iOS's Apple logo comes after them), or, when every frame is
  black, `ready-content-wait` seconds (120) after its first one; the kernel console, which the driver also shows,
  does not count, lit or not (`docs/booter.md` 2.8, "the ready rule"). The line with it still begins `xnuhost I
  guest ready: first frame` (`... with content, T s and N frames after the guest's first (black) frame`, or `...,
  all black: no frame with content in 120 s ...`); `display: the guest's first frame of its own: all black ...`
  marks where the rule before 2026-11-15 was ready. Until then the switch's dead-man timer runs: no
  `ready` after `ONEIOS_RETURN_MAX` seconds (600) means an automatic return to One UI.
- **Exit means return.** When the xnuhost process ends for any reason, the watcher returns to One UI.
  Exit code 0 = the guest shut down; anything else is logged as a failure. Since the OneOS app after 0.5.80 the watcher's
  line says how it ended, from the inner shell's record (section 4): `watcher: xnuhost PID ended: exit N (last log
  lines: ...)`, `... ended: killed by signal 9 (SIGKILL) (...)`, or `... ended: how is not recorded (...)` (an older
  switch, or a record of another pid). Before that line it writes, at once (the kernel's ring and logcat's are
  overwritten within minutes), `watcher: after xnuhost's end: kernel: ...` (dmesg lines of the OOM killer, `Killed
  process`, `lowmemorykiller`, or naming xnuhost or its pid; at most 6), `lmkd: ...` (logcat's `lowmemorykiller` and
  `killinfo` lines naming xnuhost or its pid; at most 3), `logcat of pid PID: ...` (xnuhost's own logcat lines, where
  bionic's and the allocator's fatal messages go; at most 4), `host memory now: MemAvailable ..., SwapTotal ...,
  SwapFree ...; pressure: <the lines of /proc/pressure/memory>` and the session cgroup's `memory.events` (or that it
  has none: no memory controller there). The boot screen then says `xnuhost ended: killed by signal 9 (SIGKILL)`
  where xnuhost's own log says nothing.
- **A guest restart is not an exit.** When the guest restarts itself (iOS's own restart, or the kernel starting the
  Data volume over for a new image set's seed), xnuhost starts again in place: same pid, cgroup and namespace
  (`exec` of itself), so the watcher sees nothing and `ready` stays as it was. Only a guest that restarts 8 times in
  a row without getting ready ends xnuhost, with exit code 3, which is a return like any other exit. Nothing for
  the fork to do.
- **Return asked from inside** (a guest app, a shutdown): create `/data/session/return.request`
  (content free, one line is logged). The watcher sees it within a second.

## 6. Stop and return

`oneios_return.sh` (run by the watcher, by Volume Up + Volume Down held 3 s, or by hand):

1. `SIGTERM` to the xnuhost pid. xnuhost should flush `/data/data` and end its tasks; it has **20 s**.
   **Default behaviour is unchanged** (immediate stop). A new setting `return-graceful-ms` (default 0; `docs/booter.md`
   "The return") can, when turned on, make the first `SIGTERM` take up to that long before xnuhost stops: it asks iOS
   to shut itself down first (so iOS saves what a clean power-off saves) and waits up to the limit, then stops as
   before. When it is on, the fork still needs no change: the 20 s budget covers the default 10000, and a second
   return — the Volume Up + Volume Down chord pressed again during the wait, which the fork turns into a second
   `SIGTERM` — makes xnuhost stop at once. Keep the fork's SIGTERM-to-SIGKILL budget at or above the image's
   `return-graceful-ms`; a shorter one has `SIGKILL` cut the shutdown short (still a correct, if abrupt, way back).
2. `SIGKILL` to every process still in the namespace.
   **Asked of the fork, not in it yet (radio2, 2026-11-12):** after this step and before zygote, when
   `session/wifi.state` exists (xnuhost was killed before its own stop), run `runtime/bin/wifictl restore
   /data/local/tmp/oneios/session/wifi.state`: it puts wlan0's GRO and `disable_ipv6` back and removes the file.
   Without it nothing breaks (`docs/hardware.md` section 3, "Return": IPv6 off is how One UI's framework itself
   leaves wlan0 between networks, GRO off only costs receive speed); a clean stop of xnuhost does it itself.
3. Checks that nothing of the session is left and One UI's vold, keystore2, surfaceflinger and SELinux mode
   are as they were at the switch, on the same boot. Then starts One UI's zygote in place.
4. Any failed check: reboot (the failsafe). A reboot is always a correct way back.

The Volume Up + Volume Down chord is read on the host side with `getevent` (which does not grab), so it
works whatever xnuhost is doing, as long as xnuhost does not grab that device.

## 6a. USB and adb during a session

**The rule: adb over USB works for the whole session, across unplug and replug (including switching unplugged and
plugging into a PC later during iOS), and the return leaves the USB gadget and a fresh `adbd` ready in One UI (both
plugged and unplugged).** It is the session scripts' to keep (`runtime/scripts/oneios_switch.sh`,
`runtime/scripts/oneios_return.sh`); xnuhost only reads and logs it (`docs/booter.md` 2.9a).

**USB repairs are on by default** (recorded as `repair=1` in `control/base/usb`). To opt out for diagnostics or
rollback (log-only dry-run mode, writing nothing), create `/data/local/tmp/oneios/usb-repair.off` or set
`ONEIOS_USB_REPAIR=0`.

Why the scripts have to: the USB gadget's functions are set by One UI's framework (UsbDeviceManager in system_server,
through the USB gadget HAL or init's `sys.usb.config` triggers of `init.usb.configfs.rc`), on every plug-in and
unplug. The switch stops system_server, so from then on nobody re-arms the gadget: whatever unbinds it or drops
adb from it during the session stays.

What the scripts do (`runtime/scripts/oneios_switch.sh`, `runtime/scripts/oneios_return.sh`):

1. **At the switch's baseline** (One UI whole) it records `control/base/usb`: `sys.usb.config`, `sys.usb.state`,
   `persist.sys.usb.config`, `sys.usb.controller`, `sys.usb.configfs`, `init.svc.adbd`, the gadget's UDC file
   (`/config/usb_gadget/g1/UDC`), whether USB debugging is on (`settings get global adb_enabled` with a 3 s limit,
   falling back to adb in `sys.usb.config` or `persist.sys.usb.config` if the setting cannot be read), and `repair=1` (or `0` when opted out via
   `usb-repair.off` / `ONEIOS_USB_REPAIR=0`). `switch.log`: `USB of One UI: ...`.
2. **After the framework's stop**, with USB debugging on, a USB watcher (`oneios_switch.sh --usb-watch`, a shell loop
   in init's namespace and the root cgroup, never in xnuhost's; not a realtime thread; `control/usb.log`) reads the
   cable every 3 s (`/sys/class/power_supply/usb/online > 0`, or `/sys/class/power_supply/ac/online > 0` for USB-C PD
   host ports on Samsung `sec-battery`) and logs the full gadget state when the cable changes or every 30 s when
   different. Unplugged puts it offline immediately (zero writes while unplugged); two consecutive online samples are
   required to come online (so a single-sample VBUS bounce never triggers writes or resets the re-arm budget). Online,
   at most one repair every 21 s, each only back to One UI's own values: adb gone from `sys.usb.config` (One UI's
   config again); `adbd` not running (`ctl.start adbd`); the UDC file empty (One UI's `sys.usb.controller` written into
   it even when the switch happened unplugged with an empty UDC, once FunctionFS is ready on configfs phones,
   falling through immediately to a `none` -> config re-arm if the kernel rejects the write); online for 15 s with `sys.usb.state` missing `adb`,
   `/sys/class/udc/<sys.usb.controller>/state` still `not attached`, `attached` or `powered`, or `sys.usb.configfs=1`
   with `sys.usb.ffs.ready != 1` (`sys.usb.config none`, then One UI's config, then writing the UDC if still empty;
   twice per debounced plug-in at most, so a wall charger that never enumerates is left alone). With USB debugging off
   it does nothing.
3. **At the return** the watcher ends in step 1 (`control/usb-watch.off`, then its pid; it also ends on the state
   `returning`), and in step 4, before One UI's zygote starts, `usb_restore` puts `sys.usb.config` (with its triggers),
   `adbd` and the UDC file back where they differ from the record if debugging was enabled at the switch. It checks
   FunctionFS readiness before a manual configfs bind (`return.log`: `usb: before the restore: ...`,
   `usb: after the restore: ...`). Logged only; never a reason for the failsafe. **adb over USB is not back with
   `usb_restore` alone**: One UI's own framework sets the gadget up again when it starts (at UsbDeviceManager's start
   without adb, at boot completed with it), around the session's old `adbd`, which from then on serves nothing while
   every property looks right (S24 Ultra, 2026-12-04: no USB transport in `adb devices` until USB debugging was
   toggled). So last in the return (Gate C, after user 0 is unlocked and its 20 s), `usb_rearm` waits briefly for
   `service check usb` and for `sys.usb.config` to settle. A bounded settings query honors an explicit USB debugging
   off even when the gadget still lists adb. If the gadget lacks adb, the return requires a confirmed on setting
   before it can fall back to One UI's saved config from `control/base/usb`. It re-arms `adbd` and the
   gadget **both plugged and unplugged** via `sys.usb.config none` (waiting for `sys.usb.state=none` and `adbd`
   stopped, with a `ctl.stop adbd` fallback for HAL-managed devices), then One UI's config again (waiting for
   `sys.usb.state`, `sys.usb.ffs.ready=1`, and `adbd` running, with `ctl.start adbd` and UDC write fallbacks).
   Re-arming even while unplugged replaces the stale `adbd` PID before the user plugs in later. `return.log`:
   `usb: before the re-arm: ...; links ...`, `usb: re-arm (cable in|out, adbd pid ...): sys.usb.config none, then ...`,
   `usb: after the re-arm: ...; links ...`. Logged only; never a reason for the failsafe.

Only properties and named files: the UDC by the name in `sys.usb.controller`, never a listing of `/sys/class/udc`,
the gadget or `/sys/class/power_supply`. Nothing persist is written, nothing under `/sys/power`, no reboot, no input
device. The stand-in phone checks all three (`tools/oneios-tool/tests/phone/usb.sh`, from `run.sh`, against
`runtime/scripts/oneios_switch.sh` and `runtime/scripts/oneios_return.sh`).

What was found about the fault of 2026-11-13 (the Mac saw no USB device during the session at c2d281a): see the fork's
PR and `docs/oneios.md` there. In short: nothing of xnuhost or the bridges opens anything of USB, the gadget,
configfs, Type-C or a power supply but read-only `power_supply` files, and sets no property (the sources at c2d281a;
the diff c1223f8..c2d281a has no such change: 0062 is the guest's own IOKit trace); the fork's scripts touched no USB
property or file before this change; and the Mac did not see the phone on USB **before** the switch either (that
session was staged over wireless adb for that reason), with One UI's framework still running. So that session's
missing USB was not caused by the switch; the cable, the Mac's port, or a gadget state One UI already had are left
(a guess until the lines asked for in the PR come back).

## 6b. The hardware backend (for the fork's later device profiles)

xnuhost has two forms of the phone's hardware (`docs/hardware.md` 7e, `docs/booter.md` 1): `samsung` (today's
Galaxy S24 Ultra paths, the default) and `treble` (vendor-neutral: the AIDL HALs through servicemanager, evdev by
capabilities, standard sysfs classes by named paths). Nothing changes for the fork while it passes nothing: every
bridge is `samsung`, exactly as before.

A device profile of the fork chooses with settings, in the staged image set's `xnuhost.conf` or on the command line
it builds (the command line wins per setting):

| Setting | Values | Default |
|---|---|---|
| `hw-backend` | `samsung`, `treble` | `samsung` |
| `hw-backend-<bridge>` | `samsung`, `treble`; bridge: `backlight`, `battery`, `thermal`, `haptics`, `touch`, `keys`, `audio`, `camera`, `wifi`, `bluetooth`, `display` | `hw-backend`'s |
| `hw-backend-fallback` | `0` (a missing treble interface leaves the bridge off), `1` (it uses its samsung form) | `0` |

On the command line: `--hw-backend treble`, `--hw-backend-battery samsung`, `--hw-backend-fallback 1` (or `--set
KEY=VALUE`). A bad value or an unknown bridge ends xnuhost at start (exit 2, before the session) with
`xnuhost: bad value for --hw-backend...` or `xnuhost: <file>:<line>: bad setting hw-backend...`. The log has one line per bridge, `hw: <bridge>: backend <name> (<why>)`, and for a
treble interface that is missing `hw: <bridge>: treble: missing: <what>; ...`; the fork may show them in the
session's log view. The fork's own scripts keep their Samsung paths (the backlight glob, `gpu_max_clock`,
`cpufreq_limit`): the table in `docs/hardware.md` 7e lists their treble forms for the profiles.

Since 2026-11-21 xnuhost also finds the host phone itself (`docs/hardware.md` 7h): it reads `ro.product.model`,
`ro.product.device`, `ro.board.platform`, `ro.soc.model`, `ro.soc.manufacturer` and takes that phone's defaults from one
table (`runtime/bridges/hw/host_device.rs`), under every setting the fork passes. Nothing changes for the fork: on the
S24 Ultra the entry holds no defaults, and the session's command line is unchanged. A device profile may pass
`--host-device NAME` (force a row) or `--host-device none` (today's defaults on any phone); a name that is not in the
table ends xnuhost at start (exit 2) with `xnuhost: host-device=NAME is not a known phone (...)`. xnuhost's log says
the result in one line after its first, `host: NAME (...), matched by ro.product.model=...; read: ...; defaults: ...`.

## 7. Overlay mode

Not part of this interface. The fork only does the takeover session.

## 8. Log lines the fork reads (Session logs, fork 0.4.76)

The fork's **Session logs** screen (its `docs/oneios.md`, "Session logs"; `OneiosLogs.kt`, `oneios_root.sh logs` and
`logfile`, both read only) shows `session/xnuhost.log` and `logs/xnuhost-*.log` and puts a summary above each: how
far the boot got, the kernel panic, the processes that died, how the session ended. Its *Collect logs* takes the
same files, redacted. It reads these lines and nothing else, so change one only together with the fork's
`OneiosLogs.kt` and `OneiosLogsTest`. A line it does not find is simply not in the summary.

- **The framing** of xnuhost's log (`runtime/core/src/log.rs`, xh-core): `[seconds.millis] xnuhost I|E|D text`, `[seconds.millis] guest
  text` (the tag is `guest` padded to nine characters), and `xnuhost !! text 0x<16 hex> 0x<16 hex>` with no time.
  Its chips are E (`xnuhost E`), !! (`xnuhost !!`), guest, and the word `panic`.
- **Stages**, in this order, the furthest one seen being "how far the boot got":
  `xnuhost I xnuhost: session ABI` (also the start of a new boot after a restart in place);
  `xnuhost I cpu0: entering the kernel at`; console `Darwin Kernel Version`; console `BSD root: `;
  console `load_init_program: attempting to load`; console `com.apple.xpc.launchd|`; the first console line with
  `backboardd[`; the first with `SpringBoard[` or `crashed: SpringBoard.`; `xnuhost I guest ready: first frame`.
- **The boot screen's twelve steps** (the switch's feeder, `oneios_switch.sh` `log_scan`, 2026-11-22; change one of
  these only together with it and its `OneiosScriptTest`): 1 the switch itself (One UI stops); 2 the first
  `oneios inner: ` line or `xnuhost I xnuhost: session ABI`; 3 `xnuhost I memory: the guest's RAM is held for the
  session`; 4 `xnuhost I memory: the guest's RAM is held: `, `xnuhost I cpu0: entering the kernel at`, console
  `Darwin Kernel Version` or `BSD root: `; 5 console `OneiOS Data: first start`; 6 console `OneiOS Data: unpacking
  the seed` (5 and 6 on a first start only); 7 console `load_init_program: attempting to load`; 8 console
  `com.apple.xpc.launchd|`; 9 the first console line with `SpringBoard[` or `crashed: SpringBoard.`; 10 the first
  with `backboardd[`; 11 `xnuhost I display: the guest's first frame of its own`; 12 `xnuhost I guest ready: first
  frame`.
- **Panic:** console `panic(cpu N caller 0x...): TEXT`.
- **Processes that died:** console `sheng-exit: NAME[PID] status 0xS reason ns N code 0xC` (the signal is S's low
  7 bits), `Process[PID] crashed: NAME.`, `[NAME: killed] exiting with signal N`.
- **The end:** `xnuhost I stopping: WHY (reason R, code C)` with WHY one of `signal N`, `the guest halted on cpuN`,
  `PSCI SYSTEM_OFF`, `PSCI SYSTEM_RESET`, `kernel fault` (any other WHY is shown as it is) and R one of
  `XH_HALT_*`; `xnuhost I exit N` with the exit codes of `docs/booter.md`; `xnuhost I the guest asked for a
  restart: starting again`; `xnuhost E the guest restarted N times without getting ready`;
  `xnuhost !! fault inside a host call: signal, address` and `fault on a host thread: signal, address` (the first
  value is the signal); `xnuhost !! kernel fault with no exception upcall`; `xnuhost !! fatal signal N (NAME) on
  thread 'T' (tid N): code C, sent by pid P uid U` or `..., address 0x...` (the runtime after v0.1.19: an abort, a bad
  system call, a timer or another process's signal, and after the two fault lines above; `docs/booter.md`, "Log");
  the inner shell's `oneios inner: DATE TIME xnuhost PID ended: exit N | killed by signal S (NAME)` (section 4),
  the last line of every log from the OneOS app after 0.5.80.

An exit with code 2 (setup) has no line of its own: the fork shows the last `xnuhost E` line of a log that never
entered the kernel. A line that said so (`exit 2`) would be better, and the fork would read it as it is.

## 9. oneios-tool in the app (fork branch `app-oneios-tool`, 2026-11-15; not run on the phone yet)

The runtime package carries the Rust tools for the phone as `bin/oneios-tool` (`docs/releases.md`, "oneios-tool for
the phone": why there and not in the APK). The fork runs it for one flow at a time, as root, with One UI up:

- `oneios_root.sh tool work|read`: refuses without a stage or a staged runtime, when the runtime has no
  `bin/oneios-tool` ("get a newer runtime"), when that file is not the one whose SHA-256 root recorded in
  `runtime.sha256` at staging, and (`work` only) during a session. Then it prints `@@OK tool <mode>` and
  `exec`s `nice -n 10 runtime/bin/oneios-tool serve --stage /data/local/tmp/oneios` with `TMPDIR=<stage>/tool`, on
  the app's pipe. From there the lines are the tool's protocol (`tools/oneios-tool/README.md`, "serve": protocol 1,
  one JSON object a line; the fork's `OneiosTool.kt` reads them). The fork reads `hello`'s `proto` and refuses
  another one. `hello`'s `tool` is the release's version (runtime/package.sh builds with `ONEIOS_VERSION`; up to
  v0.1.16 every release said the crate's `0.1.0`, which the app shows as "0.1.0 · 8 threads": issue 75); the fork
  only shows it. `hello`'s `kb` (2 since 2026-11-22; absent in runtimes up to 0.1.13, which read 1) is the format of
  the pairing files the tool's prelink reads, the fork's `kb.json` `kb`: format 2 is `match/` with the reviewed
  fixtures alone, format 1 also had XnuPrelink's three Python sources. With a tool below the app's format, Update
  the kernel stops before any request ("get the latest OneiOS runtime") and Make iOS image counts the tool as one
  without `make-image` (the newest runtime is staged once).
- The app writes requests and `{"cmd":"cancel","id":...}`, and ends the flow by closing the pipe; the tool cancels
  what runs, removes what it wrote, says `bye` and exits. When it has not ended 10 s after the pipe closed, the app
  runs `oneios_root.sh untool`: every process whose command line holds `<stage>/runtime/bin/oneios-tool serve`, and
  their children four levels down, get SIGTERM, then SIGKILL after 2 s; then it ends its `su`.
- What the fork sends (`OneiosToolJob.kt`): `sums` of `runtime/` and `image/` against `runtime.sha256` and
  `image.sha256` (`strict`), `cpu`, `log-list` and `log` (`file` `xnuhost`), `ioslog-boots` and `ioslog-show`
  (`source` `<stage>/data/data.img`, `boot` `last`), and for Make iOS image root's `begin image`, then
  `make-image` with `profile` `<stage>/runtime/lib/profiles/ios-27.0.1-iPhone18-2.toml`, `out` `<stage>/image.new`,
  `sums_list` `<stage>/image.new.sha256`, `ids_list` `<stage>/image.new.ids` and `work` `<stage>/make`, then root's `finish image <files> <format> <version> <build>`
  with those four fields of `make-image`'s `ok`.
  **`make-image` is in the tool since 2026-11-21** (`tools/oneios-tool/README.md`, "serve" (the commands) and
  "image build"): the request the app sends is taken as it is, no key of it changed. It fetches the profile's
  members itself (resumable, `resume` defaults to true; the app's `fetch` before it is then only a quicker first
  pass and may stay), decrypts, copies `/private/var` with the tool's own APFS reader, packs the seed, prelinks the
  staged runtime's `kernel/xnu.macho` (`runtime.json` `kernel.path`) with Apple's kernelcache and the pairing files
  in `<stage>/kb/` (the audit and `stubs-check` decide), writes `manifest.json`, checks the set (`verify`) and writes
  `image.new.sha256` and `image.new.ids` whole (sorted, `manifest.json` included, the lines root's `receive` writes).
  Events: the steps of `start` (`check`, `directory`, `download`, `decrypt`, `place`, `data`, `tweaks`, `seed`,
  `kernelcache`, `kernel-check` ... `kernel-place`, `manifest`, `verify`, `lists`), **one `space` event** at `check`
  (`refused` `space` before anything is fetched or written), `progress` with bytes, `paused`/`resumed` (it is
  pausable). `ok`: `files`, `format`, `version`, `build` (root's four), and `out`, `bytes`, `manifest_sha256`,
  `seed_sha256`, `kernel_sha256`. A cancel or a failure leaves `image.new` empty and both lists empty, removes
  `make/build/`, keeps `make/inputs/`.
  **What the app has to do for it:** (1) write the pairing files into `kb/` (root's `kbinput` ×9, as Update the
  kernel does) before `make-image`, or it is refused `not-found` naming them; (2) stage a runtime with a kernel
  (v0.1.12 or newer), or it is refused `not-found` ("the staged runtime has no kernel"). The root tweaks run in its
  `tweaks` step (oneios-tweaks, the OS volume read from its image; the manifest's `tweaks` record is
  `{"hook": "oneios-tool image tweaks", "hook_sha256": <the tool's binary>, "info": ...}`, no `commit`). The AEA decryption
  is in it since 2026-11-21 (`decrypt`: the key from Apple's key service, kept in `<indir>/.aea-keys/`, every byte
  authenticated, the plain image checked against the profile's `plain_sha256`, resumable; a wrong key or a changed
  byte: `refused` `auth`). The same decryption alone is the request `aea` (`in`, `out`, `sha256`, `key_cache`,
  `key_file`, `resume`; steps `key`, `check`, `decrypt`, `place`; `ok` with `out`, `bytes`, `sha256`, `key`): the fork
  need not send it, `make-image` runs it.
  `"tweaks": false` makes a set without the root tweaks (as `build.sh --no-hook`; whether such a set boots was not
  tried, the tweaks turn off launchd jobs the guest is known to need off): for tests only, the app should not send
  it. `profile`: the app sends `<stage>/runtime/lib/profiles/ios-27.0.1-iPhone18-2.toml` (fork `62a2383`, 2026-11-23:
  issue 75). Without it, a tool up to v0.1.16 takes a default only from a `lib/profiles/` of one file, and every
  released runtime packs four or more (v0.1.16: five), so it refused `usage` ("holds 5 profiles: give \"profile\"") and the app said
  "OneOS and the runtime don't agree"; the tool after v0.1.16 takes, of the IPSW profiles there (host profiles are
  not), the staged kernel's iOS build (`runtime.json` `kernel.profile`) for iPhone18,2. Optional keys the app need
  not send:
  `xnu`, `kb`, `kernelcache`, `kc`, `no_kernel`, `fetch`, `source`, `keep_work`, and the tweaks' `helpers`,
  `metal_plugin`, `camera_plugin`, `scale`, `tweaks_config`, `tweak_args`.
- Make iOS image (fork `7e34fa4`, not run on a phone; no PC needed): root's `status`; when the staged runtime has no
  kernel (or is a placeholder), the latest release's runtime is staged first (as Get the runtime; nothing is
  downloaded when the latest is the staged version); root's `kbinput` ×9; `begin image`; `tool work`. When `hello`'s
  `cmds` lack `make-image`, the tool is closed, the latest runtime staged once and the tool opened again. Then one
  `make-image` with `indir` `<stage>/make/inputs`, `out` `<stage>/image.new`, `sums_list` `<stage>/image.new.sha256`,
  `ids_list` `<stage>/image.new.ids`, `work` `<stage>/make`, `resume` true, `profile`
  `<stage>/runtime/lib/profiles/ios-27.0.1-iPhone18-2.toml` (since fork `62a2383`; before, none: issue 75), and nothing
  else (`xnu`, `kb` and `tweaks` are the tool's defaults), then root's `finish image <files> <format> <version> <build>` with those four
  fields of its `ok`. No `fetch` before it (it would download about 11 GB before `make-image`'s room check) and no
  `tweaks` after it. The fork relies on: those keys; the `start` step list; one `space` event with `need` and `free`;
  the refusal codes `space`, `auth`, `mismatch`, `audit`, `not-ported`, `not-found`, `usage`, `exists`; `ok`'s
  `files`, `format`, `version`, `build`, `bytes`, `manifest_sha256`; and `make/inputs` being kept after a stop. Change
  these only together with the fork's `OneiosTool.makeImageRequest` and `OneiosMakeImage`.
- `tweaks` (in the tool since 2026-11-21; `tools/oneios-tool/README.md` "serve" (the commands) and "image
  tweaks"): the root tweaks and the image build's userland hook in the tool, no Python, the OS volume read from its
  image (`os_image`) without a mount. Keys: `data` (the copied Data tree), `overlay`, `os_root` or `os_image`
  (`os_volume`), and optionally `build`, `helpers`, `metal_plugin`, `camera_plugin`, `scale` (2 or 3), `config`,
  `args` (a list of more `apply` options), `owners`, `info`. Steps `tweaks`, `place`; one `space` event. `ok`:
  `out`, `build`, `disabled_jobs`, `owner_cdhashes`, `first_start_unpacker`, `off`, `not_found`. A wrong input:
  `refused` `input`. It no longer answers `not-ported`. In the Make iOS image flow `make-image` runs the tweaks
  itself (its `tweaks` step), so the app does not need to send `tweaks` on its own: the keyless `tweaks` that
  Make iOS image sends after `make-image` (fork `OneiosToolJob.kt`, "Drop it when make-image comes") is now
  refused `usage` (`tweaks: "data" is missing`) instead of `not-ported`; the fork no longer sends it (`7e34fa4`).
- Update the kernel (fork `53abb04`, not run on a phone; no PC needed): root's `status` and `kbinput` ×9, then in one
  `tool work` session, unless `kb/kernelcache.macho` is the pin of the fork's `kb/kb.json`: `fetch` with `profile`
  `<stage>/runtime/lib/profiles/ios-27.0.1-iPhone18-2.toml`, `indir` `<stage>/make-kernel/inputs`, `only`
  `["kernelcache"]`, `resume`; `im4p` with `in` `<stage>/make-kernel/inputs/kernelcache.release.v54`, `out`
  `<stage>/make-kernel/kernelcache.macho`; root's `kbcache <bytes> <sha256>`. Then `prelink` (`out`
  `<stage>/make-kernel/out`) and, on the user's Activate, root's `finish kernel` (the old set kept as `kernel.prev`,
  every hash and list rewritten). The fork relies on: `fetch` taking `only` as a list of roles, the profile's role
  `kernelcache` and member `kernelcache.release.v54`, `im4p`'s `ok` carrying `bytes` and `sha256`, and the runtime
  package's `kernel/xnu.macho` (`runtime.json` `kernel`). Change these only together with the fork's
  `OneiosTool.kernelcacheFetchRequest` and `kernelcacheDecodeRequest`. Measured on the Linux PC: fetch 12.4 s, im4p
  0.1 s, 78,135,296 bytes, sha256 `349c4692...` (the pin).
- Pause and Resume: the fork sends `{"cmd":"pause","id":...}` and `{"cmd":"resume","id":...}` (the user's buttons;
  and Android's default network lost and back) and shows `paused`, `resumed` and `net` (`state` `waiting`|`resumed`,
  `next`, `text`; an `error` with the id and a code), only when `hello`'s `cmds` lists `pause` and `resume`. These follow
  the tool's README of branch `tool-download-resume` ("Downloads on a mobile network"). A flow the
  app was ended in is started again with the same requests; the tool goes on from what `resume` kept.
