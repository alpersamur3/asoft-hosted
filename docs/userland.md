# iOS 27 userland for OneiOS

Owner: userland. Code: `userland/`. Date: 2026-11-11.

**State: run on the real root and booted on the PC; nothing has run on the phone.** `oneios-tool build image` with
the hook builds the image set of 24A446 from the real images, and the hosted kernel boots that set under
qemu-aarch64 to launchd and about 120 processes. In that boot launchd applies the daemon policy (section 10 has
the numbers and how to check a run). The guest helpers are not built (the iOS toolchain of
`docs/building.md` section 9 exists since 2026-11-11; `helpers/build.sh` does not use it yet), so nothing of
`/private/var/oneios/bin` runs. The Metal plug-in is built with that toolchain and placed (section 7.1); not run. The tests use a generated fake root. Marks:
[F] taken from a source that is named, [I] inferred, [U] unknown until a boot.

What this part does: it takes Apple's iOS 27.0.1 system for iPhone18,2 (24A446) as it is and prepares
everything around it so that launchd, backboardd and SpringBoard come up under OneiOS's kernel on the
Galaxy S24 Ultra: which daemons run, the preferences of the first boot, the iPhone identity and display the
booter must present, where our own programs and the Metal plugin go, and how they are trusted.

## 1. How to run it

The image build runs it (`oneios-tool build image` calls the userland hook, hook API 1 of
`docs/image-format.md` section 6). Since 2026-11-21 the tweaks are Rust, `oneios-tool image tweaks` (crate
`tools/oneios-tool/crates/oneios-tweaks`, the port of `userland/roottweak` and `userland/image-hook`; the same seed
and overlay byte for byte: `tools/oneios-tool/README.md` "image tweaks"), and the builder runs that hook by default;
on the phone the OneOS app runs the same code (`oneios-tool serve`, request `tweaks`). By hand:

```sh
oneios-tool image tweaks apply --root OS_TREE --data DATA_TREE --out OUT   # --layout sealed; --scale 2 for the 2x UI
oneios-tool image tweaks apply --root-image out/image/24A446/os.img --data DATA_TREE --out OUT   # the OS volume without a mount
oneios-tool image tweaks daemons                                           # the daemon policy as text
oneios-tool image tweaks cdhash FILE...                                    # CDHash of signed Mach-O files
oneios-tool image tweaks boot-check --data DATA_VOLUME [--root OS_TREE]    # after a boot: section 10
cargo test --release --manifest-path tools/oneios-tool/Cargo.toml -p oneios-tweaks   # the root tweaks' 38 cases
userland/tests/host.sh                                                     # the guest helpers' C, built for this machine
```

For a new iOS 27 camera image on which HEIC/HEVC capture is not usable, pass
`oneios-tool build image` the separate arguments
`--tweak-arg --camera-most-compatible`, or pass `--camera-most-compatible` directly to
`oneios-tool image tweaks apply` with `--camera-plugin DIR`. This seeds Camera's Most Compatible
(JPEG/H.264) preference only if the guest has no saved format, and prevents CameraUI's first-launch
migration from undoing the seed. It is available for 24A446 and 24B156 only. It does not change
encoder capabilities, fix a preview or capture-graph failure, or modify a live Data store.
The interoperability idea is from [iDroid #231](https://github.com/tiann/iDroid/pull/231).

The Python original (`userland/roottweak`, `userland/tweak`, `userland/image-hook` and its tests
`test_roottweak.py`, `fakeroot.py`) was deleted on 2026-11-21 (the owner's decision: no Python of ours in the
repository), after the port gave the same seed and overlay byte for byte; `roottweak` in this document now means
`oneios-tool image tweaks` (its commands and options are roottweak's). The guest helpers' host tests
(`test_helpers.py`, 11 cases) are `userland/tests/host.sh` since the same day: POSIX shell, the same cases (89
checks), CI runs it with the other `*/tests/host.sh`; the seed archives it unpacks are written by `oneios-tool debug
mktar`, the bytes Python's tarfile wrote for the old test. The config
(`userland/config/*.toml`) is read from the checkout by build.sh (`--repo`), and built into the binary for the
phone: rebuild the tool after an edit there.

Output in `OUT` (the hook puts it in the image set's `overlay/userland/`):

| File | For | Content |
|---|---|---|
| `boot-contract.json` | booter, kernel | device tree identity, display, launch policy, mounts, kernel features (section 6) |
| `xnuhost.conf` | xnuhost | `scale=3` or `scale=2`: the UI scale this image was made for (section 5.1) |
| `owner-trust.json` | kernel build | CDHashes of our own binaries for the owner trust cache; `oneios-tool phone addon` adds a boot addon's CDHashes to the staged one (hosted 0090) |
| `tweaks.manifest.json` | image build | every path changed, with the owner and mode the guest needs |
| `report.txt`, `report.json` | people | one line per item: `applied`, `kept`, `not-found`, `off`, `contract` |

The build is not root, so owners are recorded, not set; the hook writes them to `$ONEIOS_OWNERS`.
A second run over the same trees changes nothing. A preference file that is not a property list stops the
run instead of being written over. A root of a build the device profile lists in `[builds]` (`userland/config/device-iphone18,2.toml`:
`"24A446" = "27.0.1"`, `"24B156" = "27.2.1"`, 2026-11-25) with that ProductVersion is taken as the profile's ("kept",
a line that says which); [device] version stays the first one's. Its IPSW device tree for v54ap differs from 24A446's
in four values none of which this profile states [F: `xnuloader-inspect adt` of both]; no 24B156 root has been read
here (its OS volume was not fetched) [U]. Any other root that is not iOS 27.0.1 is refused (`--any-version`), except iOS 16.5
(20F66), the Galaxy A56's userland (docs/a56.md, 2026-11-23): its tweaks apply with a line that says so, and its
`xnuhost.conf` carries the 16.5 boot arguments (the 16.5 shims, `oneios-gpu-metal=0`, and since 2026-11-23
`oneios-mac-exec-skip=mediaserverd,TVRemoteConnectionService`, kernel 0073), the keybagd fixup (only for 20F66's own
`keybagd`, by its SHA-256) and the QuartzCore vsync fixup. Since 2026-11-24 its boot arguments also carry hosted 0103-0105's switches
(`oneios-hid16=1`, configd's `oneios-grant`, `oneios-ls-keep=3`) and `oneios-disable-jobs` with the other A56 fork's idle
jobs (suggestd, spotlightknowledged, corespotlightservice, siriknowledged, tipsd, gamed, followupd, tailspind) beside
0053's three; xnuhost adds the same words to an older 20F66 image ([booter.md](booter.md), "iOS 16.5's kernel switches"). On the 20F66 root of 2026-11-23 the report says 6 launchd jobs
disabled (most of the policy's labels are not in 16.5) and no jetsam properties for V54 (the root has D22's).

## 2. Layouts

| | `sealed` (default, what image-build ships) | `rw` |
|---|---|---|
| OS volume | Apple's image, unchanged, hash-checked. Nothing is written to it | a root we write ourselves |
| Model | UniXNU: verified root, original trust caches | iOSPlus10 and vphone: edited launchd cache |
| Tweaks land in | the Data seed (`/private/var`), `overlay/`, the boot contract | the root as well |
| Needs from the kernel | the launch policy and mounts of section 6 | `launchd_unsecure_cache=1` |

`rw` exists because it is the only way to change what a sealed root cannot (section 4, last column). It is
tested on the fake root and not used by the image build.

## 3. The tweaks

The staged-app tweak exposes stock bundles under `/Applications`. During an iOS upgrade, Apple's System
App Migrator also needs its writable staging directory on Data. Hosted patch 0123 provides that directory
when an upgrade is requested. The desktop GUI and CLI can also request a LaunchServices cache rebuild using
the visible stock bundles. See the [system app upgrade and recovery steps](building.md#system-apps-after-an-ios-upgrade).

Sources: **UniXNU** = https://github.com/UniXNU/UniXNU, **droidvm** = https://github.com/Droid-VM/UniXNU-droidvm,
**ownervisor** = https://github.com/Droid-VM/ownervisor, **iOSPlus10** = https://github.com/akshaynexus/iOSPlus10
(with ios-sweet's tools it vendors), **vphone** = vphone-android (`android/vphone-native`, `android/create/installer`)
and vphone-cli 2.14.2's `Research/Guest` notes, which were measured on iOS 27.0/27.0.1 guests.

| Tweak | What it does | From |
|---|---|---|
| `version` | Reads the build from `SystemVersion.plist`; refuses another iOS version | - |
| `launchd-jobs` | Disables the jobs of the daemon policy (section 4): `db/com.apple.xpc.launchd/disabled.plist` = `{label: true}`, root:wheel 0644, with the empty `disabled.migrated` beside it. Labels the root does not have are reported, not written (the real root has all 142). launchd reads the file once per boot, after the boot task `finish-demo-restore`, and only when uid 0 owns it and neither group nor others can write it (read in `/sbin/launchd` of 24A446; section 10). `rw`: also takes them out of `System/Library/xpc/launchd.plist` | vphone-cli `GuestServiceProfile.swift`, `service_trimming.md`; droidvm `package/DroidVMLaunchPolicy.c`, `scripts/seed-data-disable-jobs.py`; UniXNU `scripts/check-launchd-watchdog-policy.py` (launchd honours the file only when root owns it) |
| DisableAllowed | iOS 27 marks some jobs `DisableAllowed = false` in `com.apple.jetsamproperties.V54.plist`; launchd runs them although disabled. `sealed`: the affected labels are named in the report and the contract, and the hosted kernel answers it (0098, `oneios-disable-allowed`, 2026-11-24): before launchd it renames the mark in a copy of the plist that 0031 shows over `/System/Library/LaunchDaemons`; 24A446 marks 19 jobs, osanalyticshelper among them, which ran at 31-85 % of a CPU although disabled (session of 2026-11-24 01:17). `rw`: the mark is removed | vphone-cli `service_trimming.md` "iOS 27 and DisableAllowed" (`patch-jetsam-disable-allowed`) |
| Jetsam limits | Metal-using daemons (`com.apple.iconservices.iconservicesagent`, `com.apple.MapKit.SnapshotService`) exceed iOS's stock 15 MB per-process daemon limit once `NativeAdrenoMetal` + Turnip load (`JETSAM_REASON_MEMORY_PERPROCESSLIMIT` kills at 16–29 MB in v0.1.44/v0.1.46 phone logs). `daemons.toml` `[[jetsam]]` raises their `ActiveSoftMemoryLimit` and `InactiveHardMemoryLimit` floors to 128 MB: on `sealed` roots via the iOS 27 Supplemental cryptex jetsam overlay at `oneios/preboot/Cryptexes/Supplemental/System/Library/JetsamProperties/com.apple.jetsamproperties.cryptex.plist` (root:wheel 0644; exposed at `/private/preboot/Cryptexes/Supplemental/...` by hosted 0004's union mount and recorded under `launch_policy.jetsam_overrides`); on `rw` roots in-place in `com.apple.jetsamproperties.*.plist` without lowering higher stock values | phone v0.1.44/v0.1.46 `ioslog.txt`; iOS 27 `SupplementalJetsamProperties` |
| `launchd-crash-policy` | `rw` only: `_PanicOnCrash` renamed, `RecoverOnCrash` removed for backboardd, SpringBoard, configd, runningboardd, so a crash loop does not restart the guest during bring-up | iOSPlus10 `scripts/laurel/ios26-root-spec.py`, `docs/laurel_sprout/ios26-backboardd.md` |
| `host-services` | Places `/private/var/oneios`: `bin/` (helpers), `services.d/*.conf`, `enabled/`, `identity.expect`. `sealed`: the kernel starts `bin/oneios-init`. `rw`: a launchd job `com.oneios.init` | ownervisor (the manager outside launchd), droidvm `add-ownervisor-data.py`; job keys from iOSPlus10 `scripts/net/root-add-ssh.py` |
| `metal-plugin` | Places a built plugin bundle with `<Name>.clients` (who gets the device) and `<Name>.publish`. `sealed`: `/private/var/oneios/addons/Extensions`, shown over `/System/Library/Extensions` by a kernel bind mount. `rw`: in `/System/Library/Extensions` | UniXNU `scripts/add-gpu-plugin-data.py`, `patches/xnu-12377/zzy-native-gpu-addon-mount.patch`; droidvm `build-droidvm-data-seed.py` (client list); iOSPlus10 `scripts/laurel/root-add-metal-ios26.sh` |
| `camera-plugin` | Places the capture plug-in (`userland/camera/build.sh`, `--camera-plugin DIR`) where CMCapture 27 loads it for the kernel's `AppleH9CamIn`. `sealed`: `/private/var/oneios/addons/MediaCapture/H9ISP.mediacapture`, shown over `/System/Library/MediaCapture` by hosted 0056 (`addon_mounts`). `rw`: in `/System/Library/MediaCapture`. Its CDHash goes to the owner trust list; the contract's `camera` says what the kernel must publish | read in CMCapture of the 24A446 cache (`fcc_probeCameraDriverService`, `FigCaptureGetCaptureDeviceCreateFunction`); HakiOS/iOSPlus10 for the device object |
| `app-cryptex` | `sealed`: nothing copied; the contract asks the kernel to mount the image set's `app.img` at `/private/preboot/Cryptexes/App`. The kernel answers `FSIOC_AUTH_FS` for that mount, so its programs pass AMFI's launch constraints (`0032-app-cryptex-authenticated.patch`). With `--appos DIR` the files are carried on Data as droidvm does | droidvm `scripts/add-app-cryptex-data.py`, UniXNU `zzyb-native-cryptex-os-view.patch` |
| `staged-apps` | The removable system apps stay in `/private/var/staged_system_apps`; the kernel shows them in `/Applications` (hosted `0035`: on unless `owner-staged-apps=0`; before it nothing did, and the phone's Home Screen was empty). `rw`: moved there | droidvm `ipados27-bringup.patch` (owner-staged-apps); iOSPlus10 `scripts/ios16/root-finish.sh` |
| `preferences` | Section 3.1 | see there |
| `data-layout` | `containers/{Bundle,Data/System,Shared/SystemGroup,Temp}`, `keybags` (0700, empty), `mobile/tmp`, `tmp` (1777), `run`, `vm` (root 0755: XNU's compressor swaps to `/private/var/vm/swapfileN` and never makes the folder; without it every swap file failed, 2026-11-12; an older store gets it from the kernel, hosted 0057); logd's stores `db/{diagnostics,uuidtext,diagnostics/timesync}` with `.migrated`, owner 272. Removes a MobileGestalt cache carried in the seed | UniXNU `scripts/make-data-seed.py`, `prepare-owner-data-fixture.py`; ios-sweet `mkiosroot.sh`, `sweet-root-tweaks.py`; iOSPlus10 notes (stale cache) |
| `keybag` | Off: `keybags/` stays empty, which is what the kernel's key store expects (`kernel/patches/oneios-hosted/keystore`: UniXNU's AppleKeyStoreState, system keybag handle 0 always loaded, no passcode; launchd's keybag task then ends with `DONE MKB_INIT`). `--plain-keybag` writes ios-sweet's plain `systembag.kb` for a kernel that reads one | UniXNU `scripts/probe-keybag-bypass.py`; ios-sweet `mkiosroot.sh` |
| `feature-flags` | Both layouts: `CoreLocation/CLAutoCohort` off in the Data volume's override `preferences/FeatureFlags/Domain/CoreLocation.plist` (XML, root 0644; `/Library/Preferences/FeatureFlags` on the guest, read after the root's defaults): with CoreLocation's automatic cohort queues locationd crash-looped, 17 times a session (pc 0 from `_dispatch_lane_serial_drain`; `kernel/patches/oneios-hosted/README.md`, 0048). Cost: locationd's silos keep their own queues. A Data store made from an older seed gets the entry from the kernel (hosted 0048). `rw` only: ExtensionKit `enforce_xpc_cache_code_signing` off, or installd and lsd refuse every app extension once the extension cache's signature no longer holds | vphone-cli `patch-locationd-cohorting` (iOS 27); droidvm `PROGRESS.md` 11-02 (Cohort:0 queue); iOSPlus10 `scripts/ios16/root-tweaks-extra.py` |
| `identity` | Writes the device tree identity and the display into the contract; checks the root has jetsam properties for the target type | UniXNU `docs/guide/mobilegestalt.md`; droidvm `ipados27/scripts/make-droidvm-adt.py` |
| `kernel-features` | `sealed`: lists what the kernel must do, by UniXNU's switch names | droidvm `package/DroidVMBootArgs27.c`, `ipados27/board.toml` |

### 3.1 Preferences (`userland/config/prefs.toml`)

Written as files before the first boot (mobile's 501:501 0600). `--no-GROUP` leaves a group out.

| Group | Domain: keys | Why | From |
|---|---|---|---|
| setup | `com.apple.purplebuddy`: SetupDone, SetupFinishedAllSteps, SetupVersion 11, daemonizeNeedsToRun false; `.notbackedup`: the seven mini-buddy flags false; `com.apple.managedconfiguration.notbackedup` | Lock screen instead of Setup Assistant | UniXNU `scripts/seed-data-skip-setup.py`; vphone-cli `setup_assistant_skip.md` (the three keys alone give the home screen on 27.0) |
| migration | `com.apple.migration`: LastSystemVersion = build, DMUserDataDisposition, DMLastMigrationResults | Initial seed records its build. Carrying an existing store to a new build still runs iOS data migration. | UniXNU; iOSPlus10 `ios26-root-spec.py` |
| watchdogs | `com.apple.springboard`, `com.apple.frontboard`, `com.apple.PosterBoard`: `BKNoWatchdogs = true`, `FBLaunchWatchdogScale = 4.0`, and `FBLaunchWatchdogExceptions` (`com.apple.purplebuddy` on SpringBoard, plus `com.apple.WallpaperKit.CollectionsPoster`, `com.apple.MercuryPoster`, `com.apple.NanoUniverse.AegirProxyApp.AegirPoster`, and `com.apple.Posters.WeatherPosterApp.WeatherPoster` = 100.0 on all three); since 2026-12-08 also `BKNoWatchdogs = true` in mobile's `.GlobalPreferences` (24B156's `-[FBProcess _shouldWatchdogWithDeclineReason:]` reads it with `CFPreferencesGetAppBooleanValue(..., kCFPreferencesCurrentApplication)`, whose search ends in the global domain; the PosterBoard file alone left 65-76 scene-create kills a first boot on two S25 Ultras, issue #121; a Data store made from an older seed does not get it) | Slow first launches and Lock Screen poster scene creation are not killed: SpringBoard ignored `scene-create` 10 s watchdogs because of `BKNoWatchdogs`, whereas `PosterBoard` had no preference file and killed `CollectionsPoster` 5x with `0x8BADF00D` (v0.1.44/v0.1.46 phone logs, 2026-11-28), and `AegirPoster` (Astronomy) / `WeatherPoster` hit 10 s `0x8BADF00D` `scene-create`/`scene-update` kills in S24 Ultra boot11 (2026-12-06) | UniXNU; vphone `prefs.rs` (scale 4); iOSPlus10 (scale 3, and why not 20); phone v0.1.44/v0.1.46 & boot11 `ioslog.txt` |
| awake | `com.apple.springboard`: SBDisableAutoDim, SBDontDimOrLockOnAC, SBDisableIdleSleep, SBMinimumLockscreenIdleTime | The screen stays on while input may not work yet. `--no-awake` once it does | UniXNU `--no-auto-dim`; vphone-cli `lock_screen_idle_timer.md` (27.0: the lock screen goes dark after 6 s) |
| coreanimation | CAEnableDeepFramebuffer, CAEnableFramebufferCompression, CAEnableIOSurfaceCompression false in `com.apple.backboardd` and `.GlobalPreferences` of mobile and root and in the any-user file; CAEnableMedina false in `com.apple.coreanimation` | The render server otherwise picks a 10-bit compressed framebuffer the host cannot show; with Medina on, SpringBoard aborted on the camera-indicator layer | UniXNU `add-gpu-plugin-data.py`; vphone `prefs.rs`; droidvm `build-droidvm-data-seed.py` |
| dictation | `com.apple.assistant.support`: `Offline Dictation Status` = `{}` | AssistantServices caches the installed offline dictation languages of this key and posts "availability changed" each time it fills the cache; with no value (assistantd, which writes it, is disabled) the cache stays nil and the keyboard dock asks again on each post: a main-thread loop in every app with a keyboard when there is no network (Spotlight 105% and no keyboard, Settings busy 389 s while typing, 2026-11-22). A store from an older seed gets it from the kernel (hosted 0083). `--no-dictation` leaves it out | read in AssistantServices and UIKitCore of 24A446 (`kernel/patches/oneios-hosted/README.md`, 0083) |
| visuals | `com.apple.Accessibility`: ReduceMotionEnabled, EnhancedBackgroundContrastEnabled | Only with `--lighter-visuals`, for CPU rendering | vphone `prefs.rs` |

The 24A446 → 24B156 upgrade on S24 Ultra stopped while AirTraffic loaded the AirFair media sync bundle.
Hosted 0122 adds an opt-in deadline for AirFair's synchronous Mach calls inside the migration wrapper.
With `oneios-airfair-deadline=1`, the real server can complete each request and a stalled call returns a normal
Mach timeout. iOS continues to own the migration and its results. See the
[baseline, timings and next-boot proof lines](migration-24b156-2026-12-04.md).

Not ported, with the reason: droidvm's `BKForceMirroredOrientation=portrait` (for an iPad display that does not
rotate its scanout); iOSPlus10's jetsam floors, Bold Text, InterfaceNamer timeout, status-bar provider,
CA_HEARTBEAT_RATE, MediaToolbox recorder and activation data ark (each works around its own kernel's missing
piece, or edits a file of the OS volume; the first boot's log decides which return); the Mi A3 shared-cache
lowering and PAC stripping (the S24 Ultra has PAC: board note of 2026-11-10).

## 4. Daemons: keep, idle, replace, disable (`userland/config/daemons.toml`)

The file holds every label with its reason; `roottweak daemons` prints it. Summary:

| Class | Count | What | Where it was measured |
|---|---|---|---|
| keep | 59 | Never disabled: the boot chain (SpringBoard, backboardd, runningboardd, lsd, containermanagerd, cfprefsd, notifyd, configd, powerd, securityd, AMFI, keybagd, mobileactivationd, logd, cryptexd, ...), installs and debugging, and the jobs that make things worse when off: sleepd, CommCenter and its helpers, cloudd, nanoregistryd, siriactionsd, passd, financed, generativeexperiencesd, bluetoothd, navd (2026-11-22: the Maps widget reconnects to it with no back-off), duetexpertd (2026-11-23: PosterBoard's Add New Wallpaper gallery waits on it), email.maild (2026-11-29, out of group base: without it MobileMail's EMRemoteConnection retried without end, about 300,000 log lines in one session on YumikoHayamato/OneiOS take18; a store from an older seed gets it enabled by the kernel, hosted 0092) | vphone-cli `neverDisable`, iPhone guest, iOS 27.0; vphone-android `services.rs`; droidvm (bluetoothd) |
| idle | 11 | Run without their hardware and must rest: CommCenter (no baseband node), bluetoothd (virtual transport), cameracaptured, locationd, keybagd (key-store stand-in), biometrickitd, thermalmonitord, wifid, audiomxd | reasons per label in the file |
| replace | 5 | Disabled; the host does the job: watchdogd (no watchdog device; the switch has its dead-man timer), the four OTA jobs (updates are a new image set) | UniXNU `docs/guide/skip-setup.md`; droidvm |
| group base (off by default since 2026-11-23) | 109 | Siri and intelligence, Find My, Wallet/NFC/SE, Watch, Home, Maps background, iCloud and iMessage sync, ads, accessory firmware (its 16 analytics and telemetry jobs went to the group telemetry): they run; `--group base` disables them again | vphone-cli `base27`: -29 % memory, -26 % idle CPU, -60 % idle writes, "no feature lost" (not so here: the wallpaper gallery, `kvsd`, Mail's and the widgets' services were missing on the phone, 2026-11-23) |
| groups extra and signin (off by default since 2026-11-23), disable: hardware | 4 + 2, 1 | momentsd, coreduetd, modelcatalogd, mstreamd and the sign-in prompts run; aned (no Neural Engine) stays disabled. fairplayd.H2 runs since 2026-11-23 (the owner: App Store apps need it; it left the hardware group's list in the same change and runs by its own job default - daemons.toml's hardware-group note) and exit(0)-loops without reaching the FairPlayIOKit bridge (2026-12-04, section 4a) | vphone-android; droidvm `DroidVMBootArgs27.c`; iOSPlus10 |
| disable: loops | 3 | aonsensed and prngseedd (respawn loops, 2026-11-22: section 11); axassetsd: it lists the speech synthesis audio units (SiriAUSP, MacinTalkAUSP, MauiAUSP, KonaSynthesizer), which were started four at a time and killed by SIGKILL 3-4 s later, still in dyld, every 8-10 s; their corpses filled the kernel's limit. Cost: Accessibility's downloadable assets. A Data store from an older seed gets it from the kernel (hosted 0053) | this phone, 2026-11-12 (`kernel/patches/oneios-hosted/README.md`, 0053) |
| disable: telemetry (on by default since 2026-11-23) | 18 | osanalyticshelper (out of keep) and its second job osanalyticshelper.agent (its "agent-init", started by a Trial notification after the network comes up: with only the first disabled it still ran at 15-49% of a CPU, 2026-11-23 20:23; hosted 0094) and the analytics, telemetry and diagnostics uploaders of vphone's base list (analyticsagent, audio, ecosystem, geo, input and wifi analytics, wirelessinsightsd, cloud, hang, USB and SQLite telemetry, diagnosticextensionsd, diagnosticspushd, symptomsd-diag, rtcreportingd, perfpowermetricd). In the session of 2026-11-23 18:24 osanalyticshelper used 55-103 % of a CPU for minutes after the Wi-Fi join (70895 page faults in 10.4 s of its 13.7 s), every guest CPU busy. ReportCrash stays: a crash still gets its `.ips` (OSALog with a writing block does not use the helper); nothing is submitted. A Data store from an older seed gets it from the kernel (hosted 0093, 0053's list; 0092's enable list no longer has them). Both osanalyticshelper jobs, diagnosticextensionsd and symptomsd-diag are `DisableAllowed = false` (row DisableAllowed above): on the sealed root launchd ran them although disabled until hosted 0098 (osanalyticshelper at 31-85 % in the session of 2026-11-24 01:17, with 0093 and 0094 in) | this phone, 2026-11-23 (`kernel/patches/oneios-hosted/README.md`, 0093) |
| off by default | store 2, fewest 8, bringup-26 9 | Each costs a feature or is unverified on 27; `--group NAME` | vphone; iOSPlus10 iOS 26 |

27 labels are disabled by default since the evening of 2026-11-23 (the replace 5, aned, the loops 3, the telemetry 18; 9 that morning, 143 before: the owner asked for every job but the crash loops, then for analytics and crash-report submission off. A Data store from an older seed gets the other 118 enabled by the kernel, hosted 0092 through 0044's list, and the loops and telemetry disabled, hosted 0053 and 0093. Before that: axassetsd added on 2026-11-12, aonsensed and prngseedd on 2026-11-22, group `loops`; navd moved to keep on 2026-11-22: without it GeneralMapsWidget reconnected ~28000 times in one session, 54-103% CPU with geod and launchd beside it, and a store from an older seed gets it enabled by the kernel, hosted 0083 through 0044). analyticsd moved from base to keep on 2026-11-12: without it CoreAnalytics'
clients retry each synchronous send with a new connection (backboardd at 217% after a brightness change, on the
phone); a Data store made from an older seed gets it enabled by the kernel (hosted 0044). One open disagreement: droidvm disables **CommCenter** on the (Wi-Fi) iPad,
vphone keeps it on the iPhone because SpringBoard reconnects to it every second without it. It is kept. If
it crash-loops without a baseband, `--disable com.apple.CommCenter` (with its two helpers) is the fallback.

On a sealed root, a disabled job marked `DisableAllowed = false` may still run (launchd has the line
`Ignoring disabled state because DisableAllowed=false`). The iPhone's `V54` file marks the same five as
vphone's iPad guest of 24A446: analyticsd, OTATaskingAgent, diagnosticextensionsd, mobile.softwareupdated and
symptomsd-diag [F, the report of the real root]. In the PC boot of 2026-11-11 none of the five was started in
the 7 minutes after launchd came up, launchd logged no such line, and backboardd's lookup of
`com.apple.analyticsd` found no service; whether one of them starts later is [U].

## 4a. App Store and FairPlay (the FairPlayIOKit bridge, `--patch-fairplay`)

What the App Store/FairPlay chain needs on this device, what is already there, and what the FairPlay
kit of 2026-12-03 does and does not change. Acceptance proxy (docs/plan.md): "one App Store app
installed from an IPA runs".

**Already there.** `fairplayd.H2` runs since 2026-11-23 (the owner: "App Store apps need it"; it left daemon
policy group hardware's list in the same change, 95889eee, and today has no group entry: its LaunchDaemon job
carries no `Disabled` key, so absent from disabled.plist it runs by its own state — daemons.toml, the
hardware-group note) [F, section 4]. It does NOT stay up: the pulled iOS log of 2026-12-04 shows launchd
spawning it 132 times, each `exited due to exit(0)` 0.2-1 s (one 10.8 s) after its containermanagerd lookup
(class 12, `container_system_path_for_identifier: success`), and it never opens the bridge — no
`oneios-fairplay: selector N from NAME` line in that boot. The KeepAlive respawn loop is the droidvm
no-kext shape with the bridge already running; chasing fairplayd.H2's exit guard is the next fairplay step
[kind note: the December session xnuhost.log files carry no guest syslog, which is how a check of them
(2026-12-04) wrongly concluded it never spawns — the pulled `phone pull-log` log is the evidence]. The
kernel's enabling list keeps the group's older jobs on for a Data store from an older seed (hosted 0092) —
on this store it is currently a no-op with a harmless outcome: launchd rewrites disabled.plist keeping only
entries that differ from the job's own state, so the 120 enable-list keys are gone (`oneios-jobs: 0 of 120
labels enabled in disabled.plist, 120 not disabled there (0092)`, 2026-12-04) and the list's jobs whose
cache entry has no `Disabled` key run anyway; none of the list's labels has `Disabled = true` in the 24A446
cache (checked 2026-12-04). The session of 2026-11-23 18:24
(`out/session-logs/2026-11-23-mac-s1824/`, before any bridge) shows it alive but restarting: 22 distinct
fairplayd.H2 PIDs in ~7 guest minutes, each re-unnesting the same `0x1e8a00000->0x1eaa00000` DYLD shared
region, at 17-18 % CPU in the busiest 10 s window — the same loop. **The bridge has now booted once on the
phone** (2026-12-04, the main1722 session's staged kernel): `oneios-fairplay: FairPlayIOKit started in
software (device root constant fallback (the Data store's node was not in the registry))` — the fallback
root, so per-phone identity keyed to the store is NOT in effect on this boot [F]. fairplayd drove none of
its selectors yet, so the selector map stays provisional (kernel/patches/oneios-hosted/fairplay/README.md
"The first staged boot").

**The blocker this kit fixes (its IOKit channel, not a Foundation library).** The kernel collection
carries **no FairPlayIOKit kext** — `com.apple.driver.FairPlayIOKit` is `FORCE_OUT` (obfuscated calls
through computed tables; kernel/prelink/README.md "Which kexts") [F]. fairplayd looks the service up
through IOKit and found nothing, and droidvm saw its services hang `lockdownd` and `accountsd` — the
apps behind them — without it (2026-11-23 handoff; the same shape here [U]).
`oneios-disable-jobs=` with 0053's three labels and `com.apple.fairplayd.H2` remains the off-switch
for a boot. It was never about Apple Music's `libCoreFP.so`: that library is Apple Music Android's
CoreFoundation port — an ARM64 **Android ELF** (BIND_NOW+SYMBOLIC) importing only 31 bionic `@LIBC`
functions and exporting `JNI_OnLoad` (`oneios-tool corefp deps`, reading the real file) [F] — which
iOS's dyld cannot load (Mach-O) and which contains no FairPlay key code.

**The kit (2026-12-03).** A hosted **FairPlayIOKit bridge** in the kernel, in the exact shape of the
software `AppleKeyStore` (keystore/, 0022). Its purpose is a **working FairPlay channel** on this boot:
fairplayd and the daemons behind it find the service, open it, and carry the software device-identity surface —
no content decryption, no playback licenses, no purchase bypass (those stay refused; "Honest limits"
below):

- `kernel/patches/oneios-hosted/fairplay/OneiOSFairPlay.cpp` + series **0118**: an `IOService` of
  class **`FairPlayIOKit`** (with the `CFBundleIdentifier` property `com.apple.driver.FairPlayIOKit`)
  in the exact shape of the software `AppleKeyStore` (keystore/0022). Its user client answers selectors
  0-5 as the open handshake and then the **device-identity provisioning** surface in software, under the
  RECOVERED wire shapes of the shipped fairplayd.H2 binary (ABI-fairplayd.md: `IOConnectCallStructMethod`
  only, 209 call sites; selectors 21/22/23/26 spilled as immediates) — the shapes are facts, the semantic
  assignment of our operations onto them is ours `[U]` until a staged boot maps the real per-operation
  numbers:
  - selector **21** (the recovered 552-byte in-place workhorse) scoped identity sign: a self-signed,
    per-device identity bound to a caller scope label — device root derived from the Data store's identity,
    so stable across boots and per phone; the `OFS1` blob is written at the frame's head, length by
    reference (published in the registry as `OneiOSFairPlayDeviceId`/`OneiOSFairPlaySelfSigned`);
  - selector **22** (recovered NULL-input/byref-out query) device identity: the self-signed `OFP1`
    certificate, 104 bytes;
  - selector **23** (recovered NULL-input/byref-out query) hardware info: the **NEW** operation the
    AppleMediaServices evidence demands — `AMSFairPlayGetHardwareInfo` copies a 24-byte kind-tagged struct,
    kind in 1..20, and the global FairPlay context refuses to initialize without it. The 24-byte `OHW1`
    record answers with **OneiOS's own kind allocation** (never an Apple number no evidence names);
  - selector **26** (recovered 16-byte in-place control op) device type: the OneiOS device-type code as the
    first word (first-word compatible with the bare-`uint32` `AMSFairPlayGetDeviceType` consumer), model
    prefix when a full frame is offered — OneiOS's own enum, never an Apple type code
    (`OneiOSFairPlayDeviceType(Model)` in the registry);
  - selectors **7** keyseed and **8** verify identity: the OneiOS numbers are kept [U] — their shapes (a
    32-byte per-device per-label key out; a whole presented blob in for verification) fit none of the
    recovered frames and no recovered immediate contradicts the small numbers;
  - every other selector `0xe00002c7` "not answered by this service", logged once per selector and
    process (`oneios-fairplay: selector N from NAME: 0x...`) so the channel completes instead of
    hanging and the boot log maps what remains (the first table's provisional 6/9/10 are retired there —
    the bridge never booted, so no client ever used them). **Never `0xE00002BD`** on any path: a
    lockdownd-style struct-method wrapper treats it as reopen (ABI-identityd-lockdownd.md §2.1), so shape
    mismatches answer `kIOReturnBadArgument`/`kIOReturnNoSpace` and the happy-path handshake (0-5)
    succeeds unconditionally. A start self-test (RFC 4231 HMAC vector, derivation
    determinism, blob sign/verify, tamper rejection — identity blob, scoped blob and all twenty
    hardware-info kinds) starts nothing if it fails. All **three entitled user-client spellings** register
    as classes sharing the table (`com_apple_driver_FairPlayIOKitUserClient` served by default,
    `AvpFairPlayUserClient`, `com_apple_driver_TestIOKitUserClient` — identityd is entitled to all three
    and forks on `kern.hv_vmm_present` toward the AVP spelling; which one a client drove is logged once per
    spelling). Where the scoped-sign shape comes from: Apple's own Android client produces its FairPlay
    device identity in software with **no Secure Enclave and no platform keychain** — a self-contained
    local FPDI library self-signs device-local material with a bag-configured session, and the result
    rides Apple requests as `X-Apple-FPDISignature` (kernel/patches/oneios-hosted/fairplay/README.md "What
    Apple Music does on Android", from the 7.1.0-beta bundle);
- `oneios-tool kernel gen fairplay` (the archive, force-loaded like keystore), wired into
  `kernel/build-hosted.sh`; **on by default in this branch — `oneios-fairplay=0` disables it** (do not publish
  the default before its S24 Ultra A/B boot; `kernel/tests/host.sh` enforces the default, the disable gate,
  and that the gate precedes the identity crypto).
- **Honest limits — a working channel, not content decryption.** This is not a security boundary and not the
  real FairPlay. The goal is that fairplayd and the daemons behind it find `FairPlayIOKit`, open it, and carry
  the software device-identity surface (device identity, keyseed, verify, device type) — the channel works
  instead of hanging or restart-looping. **No content decryption, no playback-license emulation, no App Store
  purchase bypass**: the DRM key/attestation operations (content keys, playback licenses, the SEP/attestation)
  need Apple's server-issued keys for a recognized device — per-device key material sealed in a Secure Enclave
  this phone has no path to — so they are not claimed and answer `0xe00002c7`, logged. The device certificate
  is self-signed, not Apple-issued, and there is no RSA keypair (kernel `rsa.h` is pub-only).

**Chain state on the store of 2026-12-04 (the owner's live Data store, image 27.2.1 24B156).** What runs
(pulled iOS log, that day's boot): appstored, itunesstored, amsaccountsd, accountsd, fairplaydeviceidentityd,
the App Store app itself; the bridge starts. What still breaks the store browse, each with its log line:

1. **fairplayd.H2's exit(0) loop** (above) — its device-identity provider is never resident; the next step
   is fairplayd-binary-level (the exit guard after the class-12 container lookup), not a policy or bridge
   change: the bridge is up and unanswered.
2. **The store has no OneiOS userland stage**: `OneiOS launch policy: no /private/var/oneios/bin/oneios-init
   in this seed: no service manager` — the owner's daily store predates the stage. `image sapd-patch --addon
   OUT.gpuaddon` can now add sapd's service files without replacing that store (hosted 0121, host-tested; see
   docs/sapd.md). The addon also carries a signed `oneios-init` by default, with a fourth read-only union for
   `/private/var/oneios/bin`; the phone boot must prove the manager and sapd together.
3. **No storefront**: the iTunesStore account is `username = local, storefront = (null)` and AMS refuses the
   chain — `AMSBagActiveAccountProvider ... The local account doesn't have a storefront` (itunescloudd),
   `AMSErrorDomain Code=7 "Account Not Found"` (fitcored/Fitness), `AMSErrorDomain Code=2` GUID-parameter
   failures on every AMS request encode. Even with sapd signing, a local account carries no storefront; the
   bag chain may answer once sapd is in, or the account must be seeded — unresolved by evidence here.
4. storekitd and sapd never appear in the log (sapd: item 2; storekitd: job state not examined).

**S24 Ultra follow-up (2026-12-05).** The 24B156 test boot with kernel collection `29a98642a4d0`
mounted all four OneiOS service directories, including the manager, and the guest CPU log recorded
`sapd-ios` running. FairPlayIOKit derived its device root from the existing Data store. The App Store
still showed loading, and `fairplayd.H2` kept exiting with status 0.

The App Store canceled JetEngine prewarm about 200 ms after sending it. `jetpackassetd` had received
the call and opened its SQLite cache about 105 seconds later. Its cache schema was already valid. A
separate App Store HTTPS request received HTTP 200. The GUID warnings came from the request encoder
running before it had a bag. The log shows no completed prewarm or end-to-end storefront session.

The local `sapd` startup code initialized a separate service object for warm-up and discarded its
signer. The listener now shares that state and reuses a successful warm-up on the first request.
The host build and tests passed. App Store browsing and Apple Music remain unverified on the phone.

**How the tooling installs it.** Local materials only, on by default in this branch with explicit opt-outs:

- kernel: build with the fairplay archive (series 0118; or the standalone kernel build that
  `image fairplay-patch --kernel` verifies).
- `oneios-tool build image --patch-fairplay` (make-image) and `oneios-tool image fairplay-patch SET`
  (an **already-built** set, in place): verify the local materials, inject
  `overlay/userland/corefp` (the overlay files the runtime hands to the guest —
  docs/image-format.md section 6) and the seed tree's `/private/var/oneios/corefp`, and with
  `--kernel /path/kernel.kc` verify + stage the fairplay kernel beside the set and print the phone
  swap commands (the repo's documented kernel-swap step; the old kernel's sha256 is kept in
  `phone sums`). Not a release payload; no S24 Ultra default changes.
- `oneios-tool corefp boot LOG` is the acceptance proxy between boots: from a text log of a staged
  boot (`phone log --save FILE`, a pulled ioslog.txt) it counts the chain — fairplayd spawn lines,
  fairplayd `error = 3`, `Hang detected` on lockdownd/accountsd, `AMSErrorDomain` (Code=205: no
  storefront/network), itunescloudd and amsengagementd — and it reports the bridge's own
  `oneios-fairplay: selector N from NAME: 0x...` lines as the **selector map** (the software
  surface's names when it is one of ours, else "not answered"). What a staged boot must show for the
  bridge: `oneios-fairplay: FairPlayIOKit started in software: ...`, then the selector lines (which of
  the recovered surface's selectors 21/22/23/26 + 7/8 fairplayd reaches and what else it asks), and the report free
  of fairplayd's `error = 3` and the lockdownd/accountsd hang.
- Everything above is host-tested (2026-12-03: `cargo test`, `kernel/tests/host.sh` incl. the 0118
  invariants for the selectors, self-test and mirrored table, `tools/oneios-tool/tests/corefp/run.sh`,
  on the real cores from Apple Music 7.1.0-beta (`inputs/corefp`, git-ignored) and a fake already-built
  set, plus a synthetic fairplay boot-log check); the kernel archive itself compiles inside a kernel build
  (`kernel gen fairplay`, the
  `iokit` record's flags) and **nothing is booted on a phone yet** [F]. The .so stays in git-ignored
  `inputs/`/`out/`; only the tooling and these docs are in git.

### 4b. The storefront-signing kit (`sapd`, `--patch-sapd`)

Administered **beside** the FairPlayIOKit bridge above: the kernel bridge keeps fairplayd's IOKit channel
complete, and `sapd` (docs/sapd.md) makes the `X-Apple-ActionSignature` the App Store / Weather chain's
requests must carry, by running Apple's x86-64 CoreFP under Unicorn **on the phone**. On the boot it
listens on `127.0.0.1:8099` (loopback only) and answers `POST /sign`, so storefront / catalog / Today /
Weather browse as content **without an Apple ID**. It is a OneiOS-native port (Rust, `tools/sapd`, built
by `scripts/sapd/build.sh` into `out/sapd`) of ipatool v2.7.0's SAP engine; hakios's `inject_mescal.m` /
`inject_store.c` (built from a pinned hakios commit) hook the AMS Mescal classes in the store/AMS
daemons and delegate signing to sapd, falling back to the phone's own path when sapd is absent.

- `oneios-tool build image ... --patch-sapd out/sapd`
  stages it from local materials: a `oneios-init` service
  (`oneios/services.d/sapd.conf` + `enabled/sapd`) under `/private/var/oneios` starts `sapd-ios` at boot;
  the binary, the four Apple files (under `sapd-home`, read-only) and the dylibs land in the seed tree /
  overlay. These builds leave the launchd cache intact. The separate `image sapd-patch --os-root DIR`
  command can update the daemon environment in a writable OS tree.
- **Boundary (docs/sapd.md): sapd signs; it does not decrypt or bypass.** The signature has no Secure
  Enclave and no Apple-issued per-device key; Apple's servers decide what it may buy. Content/install/
  streaming stay server-gated. This is the design, not a secret.
- Host-tested (2026-12-03): the Rust unit tests, the four pinned assets fetched + SHA-256 verified, and a
  **real signature against Apple's servers** (`scripts/sapd/host-test.sh`) — a 501-byte
  `X-Apple-ActionSignature`. The iOS cross-link and the inject dylib need the SDK/ld64/ldid (docs/sapd.md
  "The build"); nothing is booted on a phone yet [F]. Nothing of Apple's is committed (out/ is
  git-ignored).

### 4c. The device identity (`identity-*`, `oneios-tool phone identity`; 2026-12-05)

**Why: App Store and Weather stuck at "loading" (iOS's log of the 24B156 session of 2026-12-04 17:27Z-18:45Z,
`oneios-tool phone pull-log`).** Every `AMSBagNetworkTask` (bag.itunes.apple.com; Weather, AppStore, WeatherWidget,
gamed) encodes its request (`Skipping GUID ... bag was not provided`) and never sends it, and Weather's JWT path stops
at `[com.apple.weather:AuthService] About to request a signature`: both wait for Anisette (akd's one-time-password
headers), and Anisette provisioning never completes. The chain, with the lines:

| Step | iOS's log | Whose |
|---|---|---|
| adid has no provisioning file yet | `adid[228] Error A6: <private>` / `A7: 2` (ENOENT) / `A4: -45052` (275 times) | expected before the first provisioning |
| so akd provisions | `akd[169] ADIGetIDMSRouting failed! Error: -45059` (170), `Kicking off Anisette provisioning....` (85) | expected |
| Apple's server answers the start | `Start provisioning response code: 200`, `ADIProvisioningStart succeeded!` (56) | Apple: accepted |
| the device-local end fails, every time | `ADIProvisioningEnd failed. Error: -43004` (56 of 56; the HTTP answer before it was 200 each time), `Provisioning failed. No Anisette for you today!` (AKAnisetteError -8004) | **ours** (the device side; the exact check behind -43004 is inside CoreADI, unmapped [U]) |
| each waiting client starts it again | 85 provisionings from 17:28 to 18:40, up to 13 a minute | akd's own retry, made a storm by the failure above |
| Apple rate-limits the storm | `Start provisioning response code: 503`, `No response body for start provisioning request!` (29, from 17:30:45) | Apple's server decision, a consequence |

What adid reads while provisioning (its MobileGestalt lookups at `A26` / `A27 - 1`): `UniqueChipID`
(`re6Zb+zwFKJNlkQTUeT+/w`), `UniqueDeviceID` (`nFRqKto/RuQAV1P+0/qkBA`) with `missing value for property udid-version`
(also MobileGestaltHelper, 23 times), and `SerialNumber` (`VasUgeSzVyHdB27g2XpN0g`). The guest tree had none of an
iPhone's identity: no root `serial-number` or `mlb-serial-number` (24A446 DeviceTree.v54ap fills both from syscfg),
no `/product udid-version` (V54's is 2), no `/baseband device-imei`; `/chosen unique-chip-id` was a random 48-bit
value. Two more things of ours are in the same log and are **not** fixed by this section:
- **System containers are not mapped into the sandbox**: the kernel logs `Sandbox: no system container path found for
  ID "com.apple.adid"` (also `com.apple.akd`, `com.apple.appstored`, `com.apple.itunesstored`, `com.apple.apsd`,
  `com.apple.mobileactivationd`, locationd every 4 min: 51 lines, 26 IDs), adid then logs `Error A14: 2` right after its
  own `container_system_path_for_identifier`, and akd's sqlite finds no usable temporary folder (`Attempted temporary
  directory at path '/var/mobile/tmp/' with stat() errno 0 and access errno 1`, then `/var/tmp`, `/usr/tmp` (errno 2)):
  akd's own `akd` profile has no container `tmp`, and the others are denied. Sandbox.kext gets those paths from
  containermanagerd's `container_map` syscalls (its strings: `syscall_container_map when setting a container mapping`);
  why the mapping is missing remains open. On the 2026-12-05 24B156 S24 Ultra boot, the kernel loaded the Sandbox
  policy and later logged `oneios-errno: containermanagerd_system[105] bsd 381 errno 45 count 64` and
  `oneios-errno: containermanagerd_system[105] bsd 170 errno 34 count 64`. XNU's MAC authorization check and policy
  handler can each return the caller's errno. The logged `ENOTSUP` lacks the policy and selector needed to identify
  a mapping call. The code-signing blob and identity queries use `ERANGE` to report a short buffer, so the count
  alone gives no evidence that an entitlement was denied. The same boot logged SQLite's data protection fallback,
  which does not explain the missing mappings on its own. For the next boot, add
  `oneios-sysfail=containermanagerd_system,akd,adid` to `boot-args-add`. Hosted 0034 logs
  `oneios-errno: NAME[pid] __mac_syscall("POLICY", CALL) errno E` and
  `oneios-errno: NAME[pid] csops_audittoken(ops OP, size BYTES) errno E`. A successful provisioning run should
  reach `ADIProvisioningEnd` without a failure, and the log should be clear of
  `Sandbox: no system container path found for ID "com.apple.akd"` after akd starts [U].
- **FairPlay's device root was the constant fallback** (`oneios-fairplay: FairPlayIOKit started in software (device
  root constant fallback (the Data store's node was not in the registry))`): fixed in hosted 0118's archive
  (kernel/patches/oneios-hosted/fairplay/README.md, "The per-device identity"). adid **does** use this service:
  it opens FairPlayIOKit and calls selector **100** (`in=144 out=144`), and in a boot where the bridge answered
  `0xe00002c7` the Anisette provisioning ended `-43004`. Since 2026-12-10 the bridge answers selector 100 with
  the software device-identity certificate in the frame's payload (the same multiplexed RPC shape selector 21
  stages), so provisioning can complete; the honest boundary (no content key, no SEP) is unchanged. What a
  staged boot must show: `oneios-fairplay: selector 100 (provisioning (adid))` from `adid`, a `0x0` result, then
  `ADIProvisioningEnd` without `failed`. Not yet phone-booted.
- **What the 2026-12-10 S25 Ultra boot (v0.1.72, 24B156, with the Apple ID shim's ABI fix) showed.** The shim's
  hooks now install on 24B156 (no `Unexpected ABI` line), and `akd` reached `ADIProvisioningStart succeeded!`
  with Apple's `Start provisioning response code: 200`. `adid` logged the same lines as the 2026-12-06 boots:
  `Error A14: 2` (right after its own `container_system_path_for_identifier`), `Error A9: 0`,
  `Error A4`/`A5`/`A25: 4294922244` (`-45052`), then `A26`, `A27 - 1`, `A28`, `A30`, `A30 - 0`, `A33` between the
  start and the end. `akd` still ended `ADIProvisioningEnd failed. Error: -43004` with `AKAnisetteError Code=-8004`
  and `AKUnderlyingADIErrors Code=-43004`. `fairplayd.H2` still got `selector 21 -> 0xe00002c7` and exited after
  about 257 ms, which is shorter than any exit recorded with the bridge present (2.7 to 5.5 s); the fast-fail stub
  of `tools/sapd/fairplay_serve.c` then serves `com.apple.fairplayd*` with `KERN_FAILURE`. The kernel line
  `Failed to handle the new encryption key. Error 0xe00002d8` is Apple's stock XNU (`bsd/kern/sys_generic.c`, the
  `kern.coredump_encryption_key` sysctl answering `kIOReturnNotReady` because no polled corefile is open): it is in
  every earlier boot log of this tree, nothing of OneiOS is on that path, and it has nothing to do with FairPlay or
  ADI. Three things follow for the next boot: **no log in this repository contains a selector-100 line**, so the
  pulled ioslog must be searched for `oneios-fairplay: selector 100 (provisioning (adid)) from adid (in=144
  out=144): 0x0` before the v0.1.72 answer can be called exercised; the repo's own next steps if `-43004` stays are
  the system-container mapping (hosted 0129, opt-in `oneios-container-fix=1`, default `0`, host-tested only) and
  `oneios-sysfail=containermanagerd_system,akd,adid`; and `AKAnisetteError Code=-8007` is not explained anywhere in
  this repository (it appears only in boot logs, after an `-8004`/`-43004` pair). `A5`, `A9`, `A25`, `A28`, `A30` and
  `A33` are likewise undocumented; only `A4`, `A6`, `A7`, `A14` and `A26`/`A27` are.
  The pulled logs of that boot (`xnuhost-24B156-v0.1.72.log`, `oneios-v0.1.72-24B156-errors-bundle.txt`, S25 Ultra
  SM-S938B, `boot-args-add: oneios-audio-curve=0 oneios-container-fix=1`, `identity-udid-version=2`) add three
  facts. **adid never opened the FairPlay user client**: the bridge logged `user client opened ... from
  fairplayd.H2`, from `fairplaydeviceidentityd` and from `lskdd` only, and no selector-100 line exists, so the
  v0.1.72 answer was not exercised in that boot at all. **The system-container mapping was already on**
  (`oneios-container-fix=1`), so `-43004` is not explained by it. **The shim's hooks installed**: no
  `Unexpected ABI` line in the xnuhost log, and `akd` got as far as Apple's 200.

**The profile.** Like a Hackintosh's SMBIOS: keys of the session config (`STAGE/config/xnuhost.conf`, docs/booter.md),
each unset by default (then the tree is byte for byte the one of before, and so is MobileGestalt's cache identity),
checked by one rule for xnuhost and oneios-tool (`runtime/switches/src/identity.rs`):

| Key | Rule | Where the guest gets it | Who reads it there |
|---|---|---|---|
| `identity-serial=` | 8-20 of A-Z 0-9 (the iPhone's is 10 since 2021) | root `serial-number`, NUL-padded to 32 bytes (Apple's `syscfg/SrNm/0x20`) | XNU's `IOPlatformExpertDevice::configureDefaults` -> `IOPlatformSerialNumber` -> MobileGestalt `SerialNumber` (adid, Settings > About) |
| `identity-mlb=` | 12-20 of A-Z 0-9 (17 on an iPhone) | root `mlb-serial-number`, 32 bytes | libMobileGestalt names `mlb-serial-number` (MLBSerialNumber) |
| `identity-imei=` | 15 digits, valid Luhn check digit | `/baseband device-imei`, the digits NUL-padded to 32 bytes; the node has nothing else (no compatible: no driver matches) | libMobileGestalt names `IODeviceTree:/baseband` and `device-imei` beside `InternationalMobileEquipmentIdentity` (its strings in 24B156's shared cache); whether it answers the IMEI from there or only from CommCenter is [U] |
| `identity-model=` | 6-15 of A-Z 0-9 `/`, starts `M`, ends `/A`, one slash (e.g. `MXYZ3HN/A`) | root `model-number`, NUL-padded to 32 bytes | MobileGestalt `ModelNumber` and the region of `RegionInfo` (the two letters before `/A`); Settings > General > About "Model Number" |
| `identity-ecid=` | hex, not 0 | `/chosen unique-chip-id` instead of the one kept with the Data store (`DATA/unique-chip-id`, which stays) | MobileGestalt `UniqueChipID` (adid), the UDID; the guest's MAC addresses follow it |
| `identity-udid-version=` | `2` (or `off`) | `/product udid-version` | MobileGestalt `UniqueDeviceID` = `00008150-<ECID in 16 hex>` (adid; the `missing value for property udid-version` line goes away) |
| `identity-production-fuses=` | `auto\|0\|1` (default `auto`; legacy `yes\|true\|on\|no\|false\|off` also accepted) | `/chosen` sets all five fuse keys (`certificate-production-status`, `effective-production-status-ap`, `certificate-security-mode`, `effective-security-mode-ap`, `effective-security-mode-sep`) to `1`, and root gets 32-byte NUL-padded `region-info` (`LL/A`) and `regulatory-model-number` (public model code, e.g. `A3257` for `iPhone18,2`, no personal serial/IMEI) | Guarded production-fused identity for Apple ID / App Store daemons (`docs/sapd.md`): `auto` enables production fuses **only** when all four safety gates pass — `sheng-gpu-addon=0` is not set, `oneios-appleid-compat=0` is not set, the kernel supports hosted 0124 (`oneios-appleid-compat`), and the loaded boot addon carries a non-empty `addons/liboneios-activation.dylib` — otherwise it stays dev-fused (`0`) so `mobileactivationd` hactivates natively and never traps `Setup.app` in `"Unable to Activate"` (issue #109). `0` forces dev fuses; `1` forces production fuses (with a `WARNING` log when any gate is unmet). Proof (`xnuhost.log`): `identity: production-fuses=<auto\|0\|1> -> <0\|1> (<reason>)` |

Each value is `off` or unset for "as before". The whole tree changes MobileGestalt's cache identity (`/chosen
oneios-identity`, hosted 0084 drops the cache once); `/baseband` is hashed only when present. A serial, MLB or model
is **never a real device's in this repo**: `phone identity generate` makes them at random on the owner's machine
(digits and consonants; the model is `M` + four + a region + `/A`, a real-looking but made-up part number), the IMEI
is the owner's phone's own, and the values live only in the phone's session config.
Whether Apple's servers accept a made-up serial is Apple's decision. Also fixed with it (2026-12-05): the loader wrote
the serial in the Mac's `IODTPlatformExpert` layout (bytes 13..21 then 0..3); ARM XNU reads the property as a C string
(`pexpert/arm/pe_init.c` -> `ConfigureIOKit` -> `configureDefaults`), so the iOS 16.5 serial `ONEIOS16A56` showed as
`A56`. It is the plain NUL-padded text now (not booted on the A56).

**Commands** (tools/oneios-tool/README.md "phone identity"): `oneios-tool phone identity show [--reveal]` (the
profile, the ECID and the UDID it gives, the phone's own IMEI; masked to the last four characters unless `--reveal`),
`phone identity generate [--force] [--no-udid]` (serial, MLB, model number, `identity-udid-version=2`), `phone identity imei
--from-phone` (Android's phone service as root: `service call iphonesubinfo 1`, getDeviceId, Luhn-checked; works
without a SIM) or `phone identity imei VALUE`, `phone identity clear`. They edit the session config like `phone conf
set` (no image restage, refused during a session). xnuhost logs one line each boot, masked: `identity: profile serial
******XXXX, mlb ..., imei ***********XXXX, ecid kept with the Data store, udid-version 2 (UDID ...XXXX)`.

**The proof boot** (not booted yet): `phone identity generate`, `phone identity imei --from-phone`, a switch with the
kernel of this change (hosted 0118's fairplay fix) and `oneios-sysfail=1` in `boot-args-add`. Lines: xnuhost's
`identity: profile serial ******...`; iOS's log: no `missing value for property udid-version` from adid; then either
`ADIProvisioningEnd` without `failed` and `AMSBagNetworkTask ... === Finished ===` / Weather `received response`, or (if
-43004 stays) the sysfail table's containermanagerd_system row and the `no system container path found` lines, which
then are the next fix. Host-tested: `cargo test -p oneios-switches -p xnuloader`, `cargo test -p xnuhost --lib config`,
`cargo test -p oneios-phone --lib identity`; `phone identity show` read the S24 Ultra's IMEI (Luhn-valid) and the
Data store's ECID on 2026-12-05 (read only).


## 5. iPadOS to iOS: what differs from UniXNU and droidvm

Everything they publish at 27.0.1 is iPad17,3 (J820AP). Checked against the iPhone18,2 device tree of the
owner's IPSW (`out/kernel-inputs/24A446/devicetree.bin`, read locally, never committed):

| Piece | iPad (droidvm) | iPhone18,2 here |
|---|---|---|
| model, target-type, compatible | iPad17,3, J820, J820AP | iPhone18,2, V54, `V54AP iPhone18,2 AppleARM` [F] |
| chip-id, board-id | 0x8142, 12 | 0x8150, 0x0E [F] |
| `/product` idiom, subtype, scale | pad, 2732, 2 | phone, 2868, and the UI scale (3, or 2) [F] |
| Display | 2048x2732 @2x landscape handling | the host panel's native mode, 1440x3120 portrait at 120 Hz, every pixel rendered by the guest; @3x (480x1040 points) or @2x (720x1560 points). Section 5.1 |
| Scale fixup | two instructions of the iPad cache so a virtual display is not forced to an iPad mini layout | QuartzCore's rule read in this build's cache (it is the iPad's code at the same offset): @2x is its own answer, @3x takes two text fixups xnuhost adds. Not verified in a running guest. Section 5.1 |
| Buttons | hold, voldown, volup, home-button-type 2 | the same three; the tree also has `ringeren` (Action button), no host key for it |
| Baseband | none (Wi-Fi iPad) | the tree has `/baseband` (`baseband,n41`): the booter must leave it out |
| `/filesystems/fstab` | not in their trees either (UniXNU's boots log the same APFS line) | the tree has it; the booter must leave it out (section 10) |
| Telephony daemons | CommCenter disabled | kept and idled (section 4) |
| fairplayd | `fairplayd.A2` | `fairplayd.H2` |
| Setup panes | iPad set | the same flags cover SIM and Face ID panes [I] |
| Hardware daemons | - | nfcd, seld, seserviced, nearbyd (UWB), softposreaderd, aned disabled; biometrickitd, cameracaptured idle |
| Trackpad, Pencil, pointer fixes, `BKForceMirroredOrientation`, iPad wallpaper overlay, windowed apps | present | dropped: none applies to a phone. The kernel's wallpaper bind mounts name iPad files and must go |
| Metal clients | `*` on 27 | the named list (`WidgetRenderer_Default`, `*Poster*`, `iconservicesagent`, `SBRendererService`); backboardd always has it |
| Addon visible-check | `AGXMetalG17G.bundle` | the iPhone's AGX bundle name [U] |
| Dynamic Island, always-on | - | follow the identity (`island-notch-location`, `oled-display` are in `/product`) [U] |
| `/product` as the guest gets it | - | [F, 2026-11-13] not the profile's `[adt.product]` and not the IPSW tree's: xnuhost copies `/product` only from `<image>/identity.adt`, which no script writes (none in the PC's set; a `kernel.kc.adt` sidecar could carry one, none does), so the guest has `product-name`, `artwork-scale-factor` and `model` only (until 2026-11-22; since then the loader's no-identity branch also writes 24A446 V54's `artwork-device-idiom` phone, `artwork-device-subtype` 2868, `artwork-dynamic-displaymode` 0, `graphics-featureset-class` APPLE10 and its fallbacks without APPLE2, and `artwork-display-gamut` sRGB: "The artwork answers" below) (no `artwork-device-idiom`, `artwork-display-gamut`, `oled-display`, `island-notch-location`, ...). The profile says `artwork-display-gamut "sRGB"`, xnuhost's machine tree `P3` when an identity is given. `--set identity=out/kernel-inputs/24A446/devicetree.bin` is the A/B test (`kernel/patches/oneios-hosted/display/README.md`, "Colour, depth and the panel") |

### 5.1 The screen: native resolution, 120 Hz, UI scale 3 or 2

The guest does not present the iPhone 17 Pro Max's own 1320x2868 frame. It renders the Galaxy S24 Ultra's panel at
its native mode, **1440x3120 at 120 Hz**, and the display helper shows that frame 1:1 (`runtime/display/README.md`).
The UI scale is a setting, at full resolution either way:

| Scale | Points | Against the Pro Max's 440x956 | Physical size of a point (505 ppi) |
|---|---|---|---|
| 3 (default) | 480x1040 | 9 % more points each way | 1/168 inch (the iPhone's: 1/153): everything 9 % smaller; a 44-point target is 6.6 mm (7.3 mm on the iPhone) |
| 2 | 720x1560 | 64 % more points each way | 1/253 inch: everything 61 % of the iPhone's size; a 44-point target is 4.4 mm |

**Setting it.** One value, in every place that states it:

```sh
oneios-tool build image PROFILE --repo . --scale 2 --kernel-kc KERNEL   # the image: roottweak apply --scale 2
xnuhost ... --set scale=2                              # one run, over the image's value (bench)
```

| Place | Written by | Read by |
|---|---|---|
| `boot-contract.json` `display.scale`, `display.points`, `adt.chosen.display-scale`, `adt.product.artwork-scale-factor` | roottweak (`config.device(scale=)`) | people, the booter |
| `identity.expect` on the Data seed: `main-screen-scale`, `main-screen-width`, `main-screen-height` | roottweak | `oneios-mg` in the guest |
| `overlay/userland/xnuhost.conf` `scale=N` | roottweak | xnuhost |
| `/chosen display-scale`, `/product artwork-scale-factor`, `/chosen/xnuhost display-*`, boot argument `offline-legacy-unit-scale=N` | xnuhost (`docs/booter.md` 2.8) | MobileGestalt, the framebuffer driver |
| `/chosen text-fixups` (scale 3, build 24A446 or 24B156) | xnuhost | the kernel, for QuartzCore |

Width and height are not a setting: xnuhost takes them from the panel, and the profile's `[display]` (1440x3120,
120 Hz) is what it finds on this phone. An image built before this change has `main-screen-width=1320` in its
seed's `identity.expect`: rebuild the image set, or `oneios-mg` reports the difference. `out/image/24A446` has
not been rebuilt.

**What iOS 27 reads** (24A446; [F] read in the cache or a reference, [I] inferred, [U] unknown):

- `main-screen-scale`: MobileGestalt answers it from `/chosen display-scale` [F: UniXNU
  `docs/guide/mobilegestalt.md`]. `main-screen-width`/`height`: [I] from the framebuffer's mode
  (MobileGestaltHelper opens the framebuffer in every boot), not from the device tree, which has no such
  property; not confirmed in the cache.
- The render server's scale: `-[CADisplayMode preferredScale]`, QuartzCore, `dyld_shared_cache_arm64e.01` at
  file offset 0x40b1758 [F: disassembled here; the instruction Droid-VM patches for the iPad, `cmp x8, #1080`,
  is at the same offset 0x40b17b8, so the phone and the iPad have one QuartzCore]. In order: the mode's own
  preferred scale if it has one (a real iPhone's panel driver supplies 3); else, in a virtual device, 2, or the
  mode's native-scale field when that is more; else 2 for a mode taller than 1080 pixels and 1 otherwise.
  `display-scale` is not read. This framebuffer's modes carry no preferred scale, so **the unchanged answer is
  2**. For 3, xnuhost adds two fixups (`mov w9, #2` -> `#3` at 0x40b17a8; `mov w8, #1; cinc` -> `mov w8, #3;
  nop` at 0x40b17bc). iOS 27.2.1 (24B156) has the same function, the same 32 instructions, at 0x3f9d6f4 (found by its bytes, one match in .01, and checked by its selector, entry 11 of the same method list): its two fixups are at 0x3f9d744 and 0x3f9d758 with the same bytes (`runtime/xnuhost/src/config.rs` `SCALE_FIXUPS_3X`, per build; a build not there gets none). Which of the two paths this guest takes ([U]: the byte tested is a global set once, taken
  to be "virtual device") does not matter, both are changed.
- The refresh rate: the framebuffer's refresh attributes and `IOMFBDisplayRefresh` (minimum interval 1/120 s,
  maximum 1/24 s), as a ProMotion panel reports them (`kernel/patches/oneios-hosted/display/README.md`). No
  MobileGestalt answer is written for it; [U] whether anything consults one.
- `ArtworkDeviceSubType` stays 2868 and `artwork-device-idiom` phone: the subtype names the Pro Max's set of
  artwork and its layout metrics, and nothing in an iPhone's OS image is made for a 3120 subtype [I].

**The artwork answers (fix-artwork-traits, 2026-11-22).** CoreUI picks each image of an asset catalog (`Assets.car`) by
the device's artwork traits, which it asks MobileGestalt for (`ArtworkTraits`: `ArtworkDeviceIdiom`,
`ArtworkDeviceSubType`, `ArtworkDisplayGamut`, `ArtworkGraphicsFeatureSetClass`, `ArtworkDeviceScaleFactor`), and
MobileGestalt reads them from `/product`. Without an identity tree the guest's `/product` had only `product-name`,
`artwork-scale-factor` and `model`, so the answer was `{ArtworkDeviceScaleFactor = 3}`:

- [F] iOS's log (the 2026-11-22 20:28 session): `CUICatalog: couldn't get 'kMGArtworkDeviceIdiom' from MGCopyAnswer got
  '{ArtworkDeviceScaleFactor = 3;}'` (and the same for `kMGArtworkDisplayGamut`, `kMGArtworkGraphicsFeatureSetClass`),
  117 lines, from SpringBoard, iconservicesagent, Preferences and the apps.
- **Not the cause of the `faccessat` storm** (checked on the phone): Spotlight's 171000-179000 `faccessat` calls each 30 s
  (105% of a core; MobileNotes 74000; WebSheet about 6000 a second), which the stack samples put in UIKit's
  `__UIImageCollectImagePathsForPath`, went on with this fix on a fresh Data store (172846 in one 30 s period), while
  the CoreUI lines went from 117 to 0. The storm, and the keyboard that waits for Spotlight's busy main thread, are
  still open (the next boot names the files with `oneios-sysfail-enoent=1`).

The loader (`runtime/loader/src/machine.rs`, `Machine::tree`; `machine.c`'s `xl_machine_tree` when this was written) now writes, without an identity, the values of 24A446's
V54 device tree (`out/kernel-inputs/24A446/devicetree.bin`, read with `xnuloader-inspect adt`): `artwork-device-idiom`
"phone", `artwork-device-subtype` 2868 (or 2340 on a 1080x2340 panel, the iPhone 12/13 mini 360x780-point grid; `artwork-subtype=N` overrides either; ported from `NoNameBuilder/OneiOS` `2a021be7`), `display-corner-radius` when `corner-radius=N` is non-zero (two little-endian u32s, radius and 1; 34 on `galaxy-s25`, `120df342`), `artwork-dynamic-displaymode` "0", `graphics-featureset-class` "APPLE10",
`graphics-featureset-fallbacks` "APPLE9:APPLE8:APPLE7:APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE1:GLES2,0" (APPLE2
taken out, as with an identity; since 2026-11-25 only with xnuhost's `astc=0`: at the default `astc=1` APPLE2 and MTL2,2 stay, MobileGestalt
answers DeviceSupportsASTC, and SpringBoard's snapshots are kept JPEG or PNG by the Metal plug-in's `SnapshotFormat.inc`, which
is what the blank app-switcher cards below came from; docs/switches.md `astc`), and `artwork-display-gamut` "sRGB" (the device tree has P3; the display helper tags the
frames sRGB). Test: `runtime/loader/tests/test_loader.c` (177 checks, the C loader; its cases are in `runtime/loader/tests/loader.rs` since the Rust port). On the phone (2026-11-22 21:28, a fresh Data store from the seed): 0 `couldn't get 'kMGArtwork...'` lines in iOS's log (117 the session before). MobileGestalt's cache
(`containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist`,
`CacheVersion` 24A446) pulled at 21:22, before that boot, held `ArtworkTraits = {ArtworkDeviceScaleFactor = 3}` (key
`oPeik/9e8lQWMszEjbPzng`): the answers of the tree of its own boot. **Correction (2026-11-22, enable-camera-app):** an
existing store did not keep an old cache. Until hosted 0084 the kernel removed the cache at every boot (the base's
`native_gestalt_cache_drop`, `bsd/kern/kern_exec.c`), and MobileGestaltHelper made it again from that boot's tree
(below).

**MobileGestalt's cache follows the tree (hosted 0084, 2026-11-22).** MobileGestalt reads the device tree and keeps the
answers (strings in `CacheExtra`, booleans such as `still-camera` in `CacheData`); it builds the file again only for
another OS build. With the cache removed at every boot, each boot ran its first seconds without one: iOS's log of the
phone's boot of 2026-11-22 17:01 has `Could not open .../com.apple.MobileGestalt.plist: No such file or directory` from
144 processes between 17:01:39.6 and 17:01:47.6 (271 in 21 s at 16:30, 48 on the fresh store at 15:59), one line each
process; each then worked out its answers itself [I: IOKit lookups and XPC to MobileGestaltHelper, whose `platform fast
path elided` lines number 189]. Now xnuhost's loader writes `/chosen oneios-identity`, a hash of what MobileGestalt can
read that stays the same from boot to boot (`machine::identity` in `runtime/loader/src/machine.rs`, C: `xl_machine_identity`; [booter.md](booter.md), the loader), and the kernel,
before launchd, compares it with the marker `/private/var/oneios/mobilegestalt-identity` (16 hex digits). When they
differ, or there is no marker (every store from before 0084), it removes the cache and writes the marker: the next
answers are worked out from this tree, so a device-tree change (the camera nodes of `docs/hardware.md` 7) reaches an
existing Data store once. When they are the same the cache stays. One line in `xnuhost.log`: `oneios-mg-cache:
identity 1a2b... (marker none): cache removed (0), marker written (0)`, or `... (marker the same): cache kept`. Boot
argument `oneios-mg-cache=2`: removed at every boot (the old way, the A/B switch); `=0`: never removed. A tree with no
`oneios-identity` (an older xnuhost): removed at every boot, as before. What proves it on the phone: the second boot
after a change has `cache kept` and no `Could not open .../com.apple.MobileGestalt.plist` line in iOS's log. Not run
on the phone yet. A new Data seed carries no cache (the root tweaks remove it) and no marker.

**The iOS 16.5 identity (fix/a56-ios16-faults, 2026-11-24; the Galaxy A56, OneiOS issue 73).** iOS 16.5's
MobileGestalt (20F66, read in `libMobileGestalt.dylib` of its cache on the build laptop) does not take the product
from the root's `model`: `MGGetProductType` and `MGIsDeviceOfType` copy `IODeviceTree:/product product-id` (a 20-byte
value) and look it up in a table of 363 products (20 bytes, flags, the product type). The tree xnuhost made for
iOS 27 had no `product-id` (it was thought 24A446 did not read it; 24A446 and 24B156 do: below), so on 20F66 the product type was -1:

- bluetoothd (`/usr/sbin/bluetoothd` of 20F66) picks its chip in one function (0x10029aa14) by `getenv("BT_CHIP")`
  (only `ACI BT`) and then dozens of `MGIsDeviceOneOfType` lists of these ids; none matched, it logged "Unknown
  platform", left the chip null, and its caller read `[chip + 0x260]` (`ldr w23, [x0, #0x260]` at 0x100274cf0): `trap
  ... far 0x260 ... pc ...cf0 lr ...cf0` and `Process[N] crashed: bluetoothd` every 10 s, 29 times. Its xnuhost log
  had the lookup: `oneios-iokit: bluetoothd[N] property "product-id" (no plane) of IOPlatformDevice "product" -> not
  found`. The iPhone X's id is in one of the factory's lists (at 0x10029b110, chip 15) and in two other functions' (0x1002dcafc, 0x1002fbe74): with it the factory makes chip 15.
- Settings > General > About had no Model Name. [I] MobileGestalt reads the marketing name from `/product
  product-name` (and `product-description`), but only once it knows the product.
- The Serial Number was N/A: MobileGestalt answers it from `IOPlatformExpertDevice`'s `IOPlatformSerialNumber`, which
  XNU publishes from the root's `serial-number` (`IOPlatformExpert::publishPlatformUUIDAndSerial`). Our tree had
  none, for iOS 27 too.

What xnuhost gives a 20F66 image set now (the runtime alone, no image remake; `runtime/xnuhost/src/config.rs`
`IOS16_PRODUCT_ID`, `IOS16_SERIAL`, the loader's `Machine::product_id` and `serial_number`, docs/booter.md):
`/product product-id` = the iPhone X's (`fd079b298144a7deb4d7c87fef3eb474d8f0e7eb`, from `DeviceTree.d22ap` of the
same restore file, `oneios-tool remotezip get` + `image im4p` + `xnuloader-inspect adt`; entry 36 of the table),
`/product product-description` = `product-name` = "OneiOS guest" (ours), and the root's `serial-number` for the
made-up serial `ONEIOS16A56` (never an Apple serial; the default, and what the A56 shows; the Galaxy A55's host row
sets `ios16-serial=ONEIOS16A55`, so its About shows that; 8 to 20 characters of A-Z and 0-9, the plain text NUL-padded to
32 bytes as ARM XNU's `IOPlatformExpertDevice::configureDefaults` reads it: the Mac layout written before showed
`A56`, section 4c). The root's `model` (iPhone18,2) and `target-type` (V54) stay as they are, so the jetsam
properties and every per-board table follow what they followed before; whether 16.5 wants D22's there too is open.
The tree changes, so `/chosen oneios-identity` changes and MobileGestalt's cache is made again once (hosted 0084).
iOS 27 (any other build) without an identity tree: since 2026-12-06 the iPhone18,2's `product-id`
(`198f22780020de24b092bead6616e6f88085e33c`, `IOS27_PRODUCT_ID`, from 24B156's `DeviceTree.v54ap`) and the same
`product-description`, no `serial-number` (`product-id=auto`; `off` gives the tree before). iOS 27's `MGIsDeviceOfType`
compares it too, and CoreMotion finds its platform (and so its accelerometer and gyroscope) only that way: without it
`No accelerometer; not detecting orientation!` (docs/hardware.md 7i).
**The proof on the A56** (not booted here): xnuhost's `ios16: /product product-id fd079b29... serial-number
ONEIOS16A56`; `oneios-iokit: bluetoothd[N] property "product-id" ... -> found`; no `trap ... far 0x260` and no
`crashed: bluetoothd`; About shows a Model Name and Serial Number `ONEIOS16A56`. What bluetoothd does after the chip
(its BlueTool chip boot, the transport) is docs/hardware.md section 4.

**Layout risks. None of this has been seen: no frame of SpringBoard's has been rendered at any size.**

Both scales:

- 480x1040 and 720x1560 are not the point size of any iPhone. Apps and SpringBoard that lay out from the
  screen's bounds fill it; code that looks the device up in a table of known sizes (keyboard metrics, the
  status bar and Dynamic Island geometry, SpringBoard's icon grid, wallpaper and Lock Screen layouts keyed by
  the artwork subtype) gets the Pro Max's 2868 entry for a screen that is 40 points wider and 84 taller (at 3),
  or misses.
- Apps built against old SDKs, or without a launch storyboard, run in a compatibility size iOS picks from the
  device classes it knows: letterboxed, at a size [U] for this screen.
- The safe-area insets, corner radius and the island's place are the Pro Max's (from the subtype). The S24
  Ultra has a centred punch-hole camera near the top edge and nearly square corners: the island is drawn around
  where the hole is, roughly; rounded-corner masks cut a little picture off. [I]
- If MobileGestalt's scale and QuartzCore's differ (the fixups not applied at 3, or `--set scale-fixup=0`),
  UIKit lays out for one and the render server draws for the other: a UI that fills a quarter more or less of
  the screen than it should. The first SpringBoard frame at each scale shows which.
- 19 % more pixels than the iPhone frame per frame, and twice the frames: the helper's copy, the CPU-copy
  path of the framebuffer and the GPU's fill rate all scale with it.

Only at 3:

- It depends on the two text fixups, which exist for builds 24A446 and 24B156 only and have not been seen applied. Without
  them QuartzCore runs the display at 2.
- The least risk to layouts: iPhone assets, fonts and metrics are all made for 3; only the point size is new.

Only at 2:

- It is QuartzCore's own answer (no fixup), and the path Droid-VM runs on the iPad.
- No current iPhone is @2x. The OS image of an iPhone18,2 carries @3x phone artwork; @2x lookups fall back to
  other variants or scale them [I]: softer or wrongly sized glyphs and icons are possible, and
  `artwork-scale-factor` 2 with subtype 2868 names a set that does not exist.
- 720 points is wider than any iPhone and nearly an iPad mini's 744. UIKit takes size classes from the idiom
  and the window, so a phone stays compact in portrait [I], but apps that switch layout on width (two columns
  past some width) will; SpringBoard's grid has room for more columns than its phone layouts define ([U] what
  it does with it).
- Touch targets are 4.4 mm; text is 61 % of its size on an iPhone. Dynamic Type or Display Zoom in Settings
  are the guest's own remedies.

Whether 3 is "more correct" than another value: 3 is the only scale an iPhone identity is built for, and
480x1040 is the closest a whole-number scale gets to the Pro Max's 440x956 at this panel's size; a fractional
scale (3.27 would give 440 points) is not something UIKit has. So 3 stays the default.

## 6. Boot contract: what the booter and kernel must provide

`boot-contract.json` (schema 1). The booter builds the device tree from `adt`; the kernel implements
`launch_policy`, `addon_mounts` and `kernel_features`.

- `adt.root`, `adt.chosen`, `adt.product`, `adt.buttons`: values to set. The rest of `/product` is copied
  from the IPSW's v54ap tree, less `name`, `AAPL,phandle`, `exclaves-enabled`, `has-exclaves`,
  `artwork-display-gamut`, and with `APPLE2` and `MTL2,2` taken out of `graphics-featureset-fallbacks`
  (droidvm `make-droidvm-adt.py`: otherwise the app switcher's cards are blank: SplashBoard wrote them as ATX). xnuhost's
  loader keeps both at `astc=1` (2026-11-25), with SpringBoard's snapshot format held to JPEG or PNG instead
  (`userland/metal/SnapshotFormat.inc`, `oneios-snapshot-astc`).
- `adt.required`: properties that need a value or the guest stalls: `unique-chip-id`, the three MAC
  addresses (MobileGestalt waits 5 s per answer without them), `manifest-properties` (cryptexd), a `wlan`
  node, `/bluetooth` transport-encoding 10, `/defaults/vmm-present`.
- `adt.absent`: `baseband`, and `filesystems/fstab` (section 10: with Apple's node the boot stops in
  mount-phase-2).
- `display`: the framebuffer to present (the panel's native mode, the scale and the points it gives), and
  `scale_note` (what QuartzCore does with the scale; section 5.1).
- `launch_policy.disable_jobs`: the labels. `launch_policy.override`: where they are in force from. The seed
  carries `db/com.apple.xpc.launchd/disabled.plist` and the kernel's unpack of the seed sets its owner (root)
  and mode; the kernel's launch policy writes nothing itself (`kernel/patches/oneios-hosted/0004-README.md`,
  step 5). The report's line "the kernel writes the same override" is from before that was decided; its wording
  stays until the seed changes for another reason, because the report is a file of the seed and a seed with
  another hash makes every Data store start over.
- `launch_policy.service_manager`: start `/private/var/oneios/bin/oneios-init` once and give its task
  launchd's bootstrap port (droidvm `spawn_service_manager`, `droidvm_fix_ownervisor_bootstrap`).
- `launch_policy.force_enabled`: disabled jobs that will run anyway.
- `addon_mounts`: read-only bind mounts after Data is mounted (the Metal plugin over `/System/Library/Extensions`:
  `kernel/patches/oneios-hosted/0031-gpu-addon-mount.patch`, on without a boot argument, `docs/gpu.md` 5.1; the
  capture plug-in's folder over `/System/Library/MediaCapture`: `0056-camera-plugin-mount.patch`).
- `app_cryptex`, `staged_apps`: the two views of section 3.
- `kernel_features`: launch policy, service manager, no launch constraints for owner binaries, owner
  trust module, data-protection class in an xattr, the key-store stand-in (no passcode, wrap/unwrap),
  the software AES service, MobileGestalt cache drop, text fixups.

## 7. Guest helpers (`userland/helpers`)

| Helper | Job |
|---|---|
| `oneios-init` | Our service manager outside launchd. Reads `services.d/NAME.conf` (`arg=`, `env=`, `uid=`, `keepalive=`, `throttle=`, `bootstrap=`), starts what `enabled/` names, restarts with a throttle, logs to `log/`, writes `state/status`. Ignores a service file that others can write |
| `oneios-bootstat` | `ONEIOS-GUEST stage=backboardd-up|springboard-process|springboard-up ...` on the console and in `state/boot` |
| `oneios-mg` | Asks MobileGestalt and compares with `identity.expect` (ProductType iPhone18,2, DeviceClass iPhone, main-screen 1440x3120 at the image's scale, subtype 2868) |
| `oneios-thermal` | Service `thermal`: copies the kernel's `OneiOSThermal` `ThermalPressureLevel` (the phone's thermal pressure, `drivers/thermal`) into the notify state `com.apple.system.thermalpressurelevel` every 5 s, and sets it again when thermalmonitord (which has no sensors here) changed it. `ONEIOS-GUEST thermal level=N name=... step=... case=... soc=...` on the console |
| `oneios-oslog` | Service `oslog` (`bootstrap=1`, staged alongside `oneios-init` via 0121): reads iOS `os_log` via `LoggingSupport.framework` (`OSLogEventStore.localStore` + `OSLogEventStream` polled every 5 s by default, probing `OSLogEventProxy` selectors via `class_respondsToSelector` because iOS 27's `-[OSLogEventProxy respondsToSelector:]` returns `NO` unconditionally; zero `diagnosticd` CPU; `--live` / `oneios-oslog=live` opts into `OSLogEventLiveStream`; `oneios-oslog=0` disables; `oneios-oslog=all` includes Info/Debug) and streams formatted `ioslog show -f text` lines through `/dev/oneios-oslog` (`OB_CH_OSLOG`, channel 8) to `session/ioslog.log` (64 MiB rotation). S24 Ultra boot12 proved `hasMsg=1` and real formatted output, but revealed that early-boot pre-`timed` `.tracev3` chunks carry future timestamps (~38 h ahead): `activateStreamFromDate:[now - 30s]` scanned ~10 prior boots (66–86% CPU for ~80 s) and early-boot future timestamps poisoned the `(sec, usec)` watermark and `source.newestDate` short-circuit so post-`timed` live boot12 events were dropped. Fixed to read `kern.bootsessionuuid`, start via `activateStreamFromLastBoot`, filter `OSLogEventProxy.bootUUID` before touching watermarks, deduplicate intra-boot via monotonic `machContinuousTimestamp` (immune to wall-clock steps backwards), guard `(sec, usec)` and `source.newestDate` against future timestamps (`> now + 60 s`), and preserve `activateStreamFromPosition:` EOF across idle 0-event sweeps. Read live via `oneios-tool phone ioslog`, `phone log --file ioslog`, `phone pull-log --live`, or the GUI's `ioslog` chip |
| `oneios-seed` | First start: unpacks `data.seed` (pax tar) into the new Data volume as root, with owners, modes, links and extended attributes; marks it with the seed's SHA-256; refuses `..`, absolute paths, links out of the volume, devices and hard links |

Built by `helpers/build.sh` for `arm64e-apple-ios27.0` with the toolchain of `scripts/ios` (`docs/building.md`
section 9: Xcode's on macOS, the cross toolchain on Linux), linked against the guest's iOS 27 stubs and signed by
`oneios-tool ios sign` with 4 KiB pages and the `no-container` entitlement (XML and DER). Built on the Mac on
2026-11-12 (Xcode 27.2): all four pass `macho-check.py` (`oneios-thermal`, added the same day, builds and signs; not checked with `macho-check.py`, not run in a guest). `oneios-bootstat` declares libproc's two calls itself (the
iPhoneOS SDK has no `libproc.h`; 24A446's libSystem exports both). **Not in any image yet:** with helpers in the seed
the kernel starts `oneios-init`, which changes every boot, so the Mac build went to `out/userland/helpers-mac`, which
the hook does not read (it reads `out/userland/helpers`, or `ONEIOS_HELPERS`). arm64e because iOS 27
kills arm64 platform binaries at exec (ownervisor `build.py`). A debug shell (dropbear) is not built here;
`helpers/README.md` says where to take one (`external/ownervisor`, `external/applebox`, droidvm
`ipados27/scripts/add-ownervisor-data.py`).

### 7.1 The Metal plug-in

Built by `userland/metal/build.sh` on macOS (Xcode) or Linux (`docs/gpu.md` section 7 has the pieces, the pins, what
differs from upstream and the sizes and CDHashes of each host's build), placed by this part. The build leaves `out/userland/NativeAdrenoMetal.bundle` (`Info.plist`,
`NativeAdrenoMetal`, `libvulkan_freedreno.dylib`, `oneios-target`) and beside it `NativeAdrenoMetal.build.json`:
the SDK used, the source pins, each binary's size and the CDHash the build signed it with. The hook picks the
bundle up, reads each Mach-O's CDHash from its signature into `owner-trust.json`, and compares them with the build
record: a bundle changed after its build stops the image build. The manifest's `tweaks.info` gets `metal_plugin` (placed,
target, CDHashes, SDK). The same stack passes MetalCheck 41/41 on an SM8650 / Adreno 750 phone under iPadOS 27.0.1
[F, references]; here nothing has loaded it.

**It must not be staged as upstream builds it.** Read in `external/NativeMetal/NativeAdrenoMetalPlugin.mm`:
the plug-in writes QuartzCore's options at fixed addresses of the iPad17,3 24A446 shared cache, taken
relative to `CARenderServerStart` (0x1846dce88), with no check of which cache is loaded. In the iPhone's
cache the same writes land on other memory of backboardd. So `roottweak` places a bundle only if it holds a
file `oneios-target` with `iPhone18,2 24A446`, which whoever re-finds the addresses for the iPhone cache adds
(`userland/metal/build.sh` does, after rewriting the addresses from `userland/metal/hooks/iPhone18,2-24A446.json`;
`docs/gpu.md` section 7 has the table and how each was found); otherwise the line is `off` and the guest renders on the CPU (`--metal-plugin-unchecked`
overrides). Also read there: `<Name>.publish` and `<Name>.primelist` are looked up beside the bundle, which
is where they are placed; `<Name>.clients` is read by the kernel's GPU driver, not the plug-in; and the
plug-in's debug switches are fixed paths under `/private/var/ngpu/debug`, not under `/private/var/oneios`.
GPU tests once it runs: droidvm `package/metalcheck`, `gfxprobe`, `gfxbench`.
Where the bundle comes from: on a PC `--metal-plugin` (`oneios-tool build image`: `out/userland/NativeAdrenoMetal.bundle`); on
the phone (Make iOS image, `serve make-image`, since 2026-11-24) the staged runtime's `lib/guest/` copy, with the
capture plug-in, when its `oneios-target` is the image's ([image-format.md](image-format.md), "The Metal plug-in of an
image made on the phone").

**It also carries backboardd's brightness mode** (since 2026-11-12): `build.sh stage` appends
`drivers/brightness/BacklightMode.inc` to the staged `NativeAdrenoMetalPlugin.mm`. In backboardd only, its constructor
gives CoreBrightness's `-[BrightnessSystemInternal initBLControl:]` mode 1 (BLControl) where vmm-present selects 3
(VMBLControl, which never reaches the backlight service). It runs because the plug-in loads on backboardd's main thread
before that thread instantiates BrightnessSystem; a session without the plug-in keeps VMBLControl. `oneios-bl-mode=0`
in the kernel's boot arguments turns it off. Why and what to look for: `drivers/brightness/README.md`.

### 7.2 The Galaxy A56's guest Mesa (`userland/metal-amd`, iOS 16.5)

For the A56 only (20F66, arm64; nothing of it is in an S24 Ultra or iOS 27 image). `userland/metal-amd/build.sh`
builds Mesa's radeonsi (ACO, no LLVM) over the amdgpu virtio native context and a Darwin vdrm backend that speaks to
the guest kernel's accelerator user client (open type 0x4149, `DroidVMVirtgpuABI.h`), into `out/metal-amd/ios`:

- `liboneios_radeonsi.dylib`: exports `oneios_radeonsi_screen_create(why, why_size)` alone (the radeonsi
  `pipe_screen`, K3 of [a56-gpu.md](a56-gpu.md)); install name `@loader_path/`. The A56's Metal plug-in does not load it: its
  `libOneiOSRadeonAir.dylib` compiles the same target's sources in (section 4 of a56-gpu.md), so the bundle carries
  one library with radeonsi in it.
- `oneios-amdgpu-probe`: a lasting command-line tool for a root shell on the A56: the device, the capset's GPU facts,
  a guest BO, a GFX NOP IB and its fence, one `PASS`/`FAIL` line each; `--screen` adds the radeonsi screen and a
  clear read back.

Both are arm64, minos 16.5, signed by `oneios-tool ios sign`, checked against the 20F66 stubs. Every process that
opens the GPU logs `vdrm-darwin: connected: ...` to iOS's unified log, and every screen `oneios-radeonsi: screen
"..."`. **Not placed in any image yet and not run in iOS**: the image hook does not know them; the Metal stage places
the dylib with its bundle. Where they come from, what is stubbed and the host tests: [a56-gpu.md](a56-gpu.md)
section 3; the build: [building.md](building.md) section 9, "The A56's guest Mesa".

### 7.3 The Galaxy A56's Metal plug-in (`userland/metal-amd`, iOS 16.5)

`OneiOSRadeonMetal.bundle`: Jesvi-iOS a13e406's Metal device and AIR Metal layer (MIT; `userland/metal-amd/NOTICE`
lists every file taken and changed) for the A56's 20F66 image, built by `userland/metal-amd/air/build.sh plugin`
([building.md](building.md) section 9). The bundle holds `Info.plist` (`CFBundleExecutable` OneiOSRadeonMetal,
`NSPrincipalClass` OneiOSRadeonMetalDevice), `OneiOSRadeonMetal` (the Objective-C device, arm64, iOS 16.5),
`libOneiOSRadeonAir.dylib` (the AIR frontend, Mesa's Gallium and, from the guest Mesa stage's build, radeonsi; loaded
with `dlopen` from beside the executable) and `oneios-target` (`iPhone10,3 20F66`). Metal finds it through the
accelerator the kernel publishes on an amdgpu host (`MetalPluginName` OneiOSRadeonMetal,
`MetalPluginClassName` OneiOSRadeonMetalDevice: [a56-gpu.md](a56-gpu.md) section 5).

Which processes get a device (the plug-in decides, in `-initWithAcceleratorPort:`; a process it declines gets nil, no
device, and keeps the road it has without one, as with NativeAdrenoMetal): every process but `backboardd`,
`mediaserverd`, `PosterBoard`, `AegirPoster` and `WeatherPoster` (Jesvi-iOS's own list of processes kept off this
Metal: [a56-gpu.md](a56-gpu.md) section 4 says why backboardd is). `OneiOSRadeonMetal.clients` beside the bundle (one
process name a line, `*` for all), when it exists, decides instead. `oneios-radeon-backboardd=1` in the boot
arguments gives backboardd the device (a test of the render server on this layer; not shown to work).
`oneios-metal-profile=N` sets the feature profile (Jesvi's `metal_profile=`; default 1).

Its log: os_log subsystem `com.oneios.radeonmetal` (`oneios-tool phone pull-log`), and for its errors, the device's
start and the first two pipelines a kernel text row in `xnuhost.log`: `oneios-gpu-text: PROCESS[PID] RM ...` (hosted
0039's rows; the accelerator's class must start with `AGX` for the kernel to log them).

**Not placed yet.** The image hook (`oneios-tool image tweaks`) places `NativeAdrenoMetal.bundle` for the S24 Ultra
image; no tool places this bundle in the 20F66 image, and the kernel mounts the addon as for the Adreno bundle (hosted 0031), and since hosted 0108 names the
A56 bundle in its lines (`oneios-gpu-addon: .../OneiOSRadeonMetal.bundle/Info.plist ...: visible`, the dyld lines of
`OneiOSRadeon*` files, the clients file named after the published plug-in; a56-gpu.md section 5). `oneios-tool ios gpuaddon` already keeps its name
(`addons/OneiOSRadeonMetal.bundle/...`, `addons/OneiOSRadeonMetal.publish`).

### 7.4 The Galaxy A56's OpenGL ES (`userland/metal-amd/gl`, iOS 16.5)

`OneiOSRadeonGL.bundle` is NegroniGL of the owner's iOSPlus10 (MIT; `userland/metal-amd/gl/NOTICE` lists every file
taken and changed), ported to 20F66 and to the A56. It is Mesa's GLES frontend over the A56's radeonsi (the same K3
screen as the Metal layer, compiled in), built by the guest Mesa stage's hook `userland/metal-amd/gl/build.sh`
([building.md](building.md) section 9). Its purpose: backboardd's CoreAnimation composites on the GPU through its
OpenGL ES renderer ([a56-gpu.md](a56-gpu.md) section 4a).

The bundle holds:
- `Info.plist` (`CFBundleExecutable` OneiOSRadeonGL, `com.oneios.radeongl`, MinimumOSVersion 16.5);
- `OneiOSRadeonGL`, an MH_BUNDLE, arm64, iOS 16.5. It exports libGFXShared's 129 GLD names, the 18 GLI names
  OpenGLES's `eagl_init` binds, `gliTerminateLibrary` and `oneios_gl_probe`;
- `oneios-target` (`iPhone10,3 20F66`).

How iOS finds it:
1. libGFXShared reads the accelerator's `IOGLESBundleName` (`OneiOSRadeonGL` with the kernel's `oneios-gpu-amd-gl=1`,
   which xnuhost adds when the gpuaddon carries the bundle).
2. It loads `/System/Library/Extensions/OneiOSRadeonGL.bundle/OneiOSRadeonGL` (hosted 0031's union of the gpuaddon's
   `addons/`).
3. The bundle points OpenGLES's GLI table at itself (20F66's addresses, checked before they are written).
4. Every EAGLContext of that process is then Mesa's.

Which processes get it (the bundle's gate, once per process):
- every process, unless `OneiOSRadeonGL.clients` beside the bundle (`*`, `NAME`, `-NAME`) says otherwise, or
  `OneiOSRadeonGL.bundle/off` exists (every process closed);
- the screen is radeonsi. Where radeonsi does not open, softpipe (the CPU) stands in for every process but backboardd
  (CoreImage needs a context, [gpu.md](gpu.md) 5.2), and backboardd keeps CoreAnimation's CPU renderer;
- `oneios-gl-softpipe=1` in the boot arguments gives backboardd softpipe too (a test of the EAGL road), and `=0` gives
  no process softpipe;
- backboardd runs a preflight (a triangle and an IOSurface drawn and read back) before it is handed a context.
A closed gate gives the process nil EAGLContexts, as before the bundle.

Its log:
- os_log subsystem `com.oneios.radeongl` (`oneios-tool phone pull-log`), records `SEV CAT message`;
- in `xnuhost.log`, `oneios-gpu-text: PROCESS[PID] RG ...` rows (hosted 0039) for its errors and the first lines of the
  gate, the screen, the contexts, the drawables and the first frame;
- the rate once at the 600th frame, then every 3600th (`GLI 600 frames, N a second since the first; copies: ...`).

The lasting tool `oneios-gl-probe` (built beside the bundle, `$METAL_AMD_OUT/gl/oneios-gl-probe`) loads the bundle in a
shell and prints one PASS/FAIL line: the screen, a triangle, an IOSurface round trip.

**Placed by** `oneios-tool ios gpuaddon OneiOSRadeonMetal.bundle OUT --gl OneiOSRadeonGL.bundle` (and
`userland/metal-amd/air/build.sh addon` when the GL bundle is built). The image itself is not changed.

## 8. What launchd, backboardd and SpringBoard need

| Stage | Needs | Who |
|---|---|---|
| launchd starts | The OS and SystemOS volumes mounted as Apple's root; the dyld cache; AMFI with Apple's three trust caches. Boot tasks with RequireSuccess (fsck, mount phases, data protection, launchd_cache_loader) must succeed: nothing here touches them | kernel, booter |
| Data volume | First start: `newfs_apfs -e -x -v Data` on the store, mount at `/private/var`, the seed unpacked **in the kernel** with its owners and modes, then launchd (`0004-README.md`; booted). The user-space unpacker `oneios-seed` is not used; the hook still places it in `overlay/userland/bin` when the helpers are built. No `/filesystems/fstab` in the tree and no Overprovision volume: section 10 | userland (the seed); kernel (the rest) |
| launchd settles | `disabled.plist` in force (booted: section 10); `unique-chip-id`, MAC addresses, `manifest-properties` in the tree; software AES (or configd waits 5 minutes); no watchdogd | kernel, booter; this part's list |
| keybagd, securityd | Key-store stand-in: no passcode, wrap/unwrap for the keychain, no stash on selector 34, and zero-byte SEP key metadata on selector 93. The `keybags/` directory stays empty. In the hosted kernel since `0022-keystore.patch` (`kernel/patches/oneios-hosted/keystore/README.md`: class keys from a constant, AES key wrap in software, the protection class of a Data file in an extended attribute; **not a security boundary**) | kernel; `data-layout` |
| backboardd | The original IOMobileFramebuffer with a host display behind it; a Digitizer/Touch Screen HID service; the CA preferences of 3.1; backlight properties (iOS 26.5's CoreBrightness crashed on missing `backlight-calibration-parameters`; [U] on 27) | kernel, booter; `preferences` |
| SpringBoard | Identity = iPhone (`oneios-mg` checks it); Setup skipped; migration recorded; watchdogs relaxed; CommCenter and sleepd answering; PosterBoard's store (data-protection class); staged apps and a LaunchServices database that names them (built at the store's first boot, kept from then on by hosted `0043` when it names every app of `/Applications`; a recovery file `com.apple.LaunchServices.error` that a killed session left beside it is removed before launchd by `0060`, or lsd would throw the kept database away, register every app again and so make iconservicesagent draw every icon again; `oneios-ls-state:` and `oneios-icons-state:` lines say what both stores held at boot); the drawn-icon store `com.apple.IconsCache/<UUID>` kept too (iconservicesagent empties it only when its `__cache_info__` names another build or language, the folder is not `_iconservices`' or has an ACL: read in 24A446's iconservicesagent, `-[ISMutableIconCache initWithURL:]`); @3x | all; `preferences`, `launchd-jobs`; kernel |
| Home screen with GPU | Metal plugin placed and trusted; clients list; kernel accelerator publishing `MetalPluginName` | plugin built and placed (`userland/metal`), not run; kernel |

## 9. What is still missing for SpringBoard

1. Done: the run on the real root (all 142 labels of the default policy are in the iPhone's cache) and a PC boot with it (section 10).
2. iOS builds of the helpers (`helpers/build.sh` moved to the toolchain of `docs/building.md` section 9), and their CDHashes in the kernel's owner trust module. Until then the kernel's line `no /private/var/oneios/bin/oneios-init in this seed: no service manager` stays. It is about our own helpers (boot stages on the console, the MobileGestalt check, a debug shell), not about the daemon policy.
3. Done by the kernel: the first-start Data path (`0004`), with the seed unpacked in the kernel.
4. The scale: read and wired (section 5.1), not yet seen. @2x is QuartzCore's own answer; @3x relies on two text fixups. The first SpringBoard frame decides both, and the layout risks of a 480x1040 or 720x1560 point screen.
5. Kernel features of section 6 for this profile (release-kernel, booter).
6. CommCenter without a baseband: in the PC boot launchd refused `com.apple.CommCenter.plist` (`_LimitLoadToDeviceTree baseband`: "cannot be loaded on this hardware"), loaded `com.apple.CommCenter-noncellular.plist` under the same label and CommCenter ran with no exit in the 5 minutes the log covers. Longer runs and SpringBoard's use of it: [U].
7. The Metal plug-in is built for the iPhone's cache and placed (section 7.1), but no boot has loaded it (`docs/gpu.md` sections 5.1 and 7: the kernel side is linked; a boot needs an image set with the bundle and a kernel that trusts its two CDHashes). Until then CPU rendering.
8. Camera, cellular, Face ID, NFC, haptics: idled or disabled, not provided.


## 10. The PC boots of 2026-11-11: what the image and the device tree answer

Two boots under qemu-aarch64 (`docs/building.md` section 5; `out/kernel/24A446/kernel.kc` as it was at 03:28,
sha256 `8ba32d67...`; the image set of 24A446 with this hook's seed). Their logs are in `out/q8/` on the build machine
(`boot1.log`, `boot1-launchd.log`, `boot2-fstab.log`); nothing of this ran on the phone.

### How to read what user space did

launchd writes its own log to the Data volume, `/private/var/log/com.apple.xpc.launchd/launchd.log`: every job it
spawns, every job it refuses and why, and every exit with its reason (`exited due to SIGSEGV`, `OS_REASON_DYLD`,
...), which the console does not show. After a run has stopped:

```sh
apfs-fuse -o ro,vol=2 DATA_DIR/data.img MNT        # the Data volume is the third of its container (index 2)
less MNT/root/log/com.apple.xpc.launchd/launchd.log
oneios-tool image tweaks boot-check --data MNT/root --root OS_MNT/root   # OS_MNT: apfs-fuse -o ro out/image/24A446/os.img OS_MNT
fusermount3 -u MNT
```

`boot-check` exits 1 when a disabled job was started (other than one marked `DisableAllowed = false`), when the
override would not be read (owner, mode) or when there is no launchd.log.

### The daemon policy: in force, as data

No binary and no kernel hook is needed for it. launchd of 24A446 (read in its code, then booted):

- reads `/private/var/db/com.apple.xpc.launchd/disabled.plist` once per boot, after the boot task
  `finish-demo-restore` and before `sysstatuscheck`; with `disabled.migrated` beside it, it does not look for the
  older `/private/var/db/launchd.db/*/overrides.plist`;
- takes the file only when `st_uid == 0` and `st_mode & 022 == 0`; otherwise it goes on with no override and
  logs nothing. The seed has it as root:wheel 0644 and the Data volume of the boot shows the same.

Boot 1, `boot-check` on the Data volume it left (stopped 8 minutes after launchd started; launchd.log covers the first 5):

```
override: 142 jobs disabled; root owns it, mode 0644: launchd reads it
launchd.log: 70 jobs spawned, 54 pending at load
cache: 27 of the disabled jobs want to run at load, 0 of them pending or spawned; of the 93 other such jobs, 46
lookups of disabled jobs that found no service: com.apple.analyticsd (asked by backboardd[55])
no disabled job was started: the policy is in force
```

The cache has 725 jobs. The 27 are those of the 142 with `RunAtLoad` or `KeepAlive` (assistantd,
identityservicesd, imagent, watchdogd, routined, the software update jobs, ...); the other 115 start on demand
and were not asked for. The process count of a boot does not drop against the earlier runs, because those runs
had the same seed: the kernel's line "no service manager" was read as "no daemon policy", which it is not.
launchd refused 18 more jobs by itself ("cannot be loaded on this hardware", "on current os variant").

### `/filesystems/fstab`: the tree must not have it

What reads it in 24A446 (each read in its code):

| Reader | With the node | Without it (what the tree gives now) |
|---|---|---|
| APFS kext, `DT_get_fstab_entries` (behind `sysctl vfs.generic.apfs.edt_fstab`, which is what `getfsent` of libsystem_info reads) | takes the container that holds a System-role volume as the boot container and looks up each entry's `vol.fs_role` in it; a role that is not there fails the whole list (read, not booted), except Data (0x40), whose entry is blanked (booted) | logs `failed to get filesystem entry at: /filesystems/fstab` once per call; `getfsent` returns nothing |
| `/sbin/fsck` (boot task fsck) | `os_env_type` 1: runs `fsck_apfs` on the OS container (15 s under qemu, passed) | `failed to get filesystem info`, `not booting main or diagnostic OS. Skipping fsck on OS container` |
| `/sbin/mount -P 1`, `-P 2` (mount-phase-1, -2) | looks for a Data-role volume in the boot container; with `os_env_type` 1 and phase 2 a missing one is `mount: missing data volume`, exit 66 | `data volume missing, but not required in env: 0`; no entries, nothing mounted; phase 2 goes on to `apfs_boot_util` |
| `apfs_boot_util 2` | only for the exclaves storage path, which a system without exclaves skips | the same |

Apple's node describes one container with the System, Preboot, xART, Data, Baseband-Data, Update and Hardware
volumes. OneiOS has one container per image and a Data store of its own, and the kernel has mounted all of them
before launchd (`0004-README.md`), so there is nothing for the mount phases to mount.

Boot 2 was the test: the same set and Data store, the tree with `/filesystems/fstab` = `os_env_type 1`, Apple's
`system-vol` and `data-vol` entries (a private xnuhost that copies a sidecar's whole subtree; not committed).
Result: fsck ran `fsck_apfs`; mount-phase-1 logged `failed to lookup data volume`, `not required in env: 1` and
`DT_get_fstab_entries:12873: failed to get volume for role: 64`; mount-phase-2 logged `mount: missing data
volume` and the kernel stopped with `panic: mount[8] exited ... exit status 66`.

So: `adt.absent` names `filesystems/fstab` (device profile, boot contract), the booter leaves it out as it does
now, and the one kext line per mount phase is the expected output of this layout, as on UniXNU's boards. Not
tried: a node with entries but no `os_env_type` (it would only silence the line).

### Overprovisioning: nothing to supply

`apfs_boot_util 2` always does it on iOS (`APFSOverProvModel()` in APFS.framework is the constant 2; only a
recovery boot skips it). It takes the container of `/` by `statfs`, which here is the SystemOS image (the union's
top layer: "Found container size of 6157238272 bytes"), reserves 1 % of it (at most 1 GiB) and looks there for a
volume with role 0x2c0, else creates one named `Overprovision`. The image is read-only and hash-checked, so the
creation fails with `e00002c1` and the task's own code goes on ("Ignoring..."). Neither the image set nor the
tree can answer it: the volume would have to be in Apple's image. Nothing is lost: the reserve keeps free blocks
for the NAND of a real iPhone; here the writable store is a sparse file on One UI's file system.

### `tzinit: Unable to locate data; resetting to system partition`

The normal first boot of a volume with no downloaded time zone asset: tzinit finds no `/var/db/timezone/tz_latest`
and points `/var/db/timezone/zoneinfo` at `/usr/share/zoneinfo.default` (the link is on the Data volume after
boot 1). Nothing to supply.

### Seen in passing, for their owners

- The Data volume made by `newfs_apfs -e -x -v Data` has no APFS role (`apfsutil`: "No specific role"), not the
  Data role (0x40). Nothing in these boots asked for it; newfs_apfs has `-R role` and the string "Volume role 0x%x
  is not allowed for an unencrypted volume" (not tried).
- xnuhost's sidecar tree merge (`<kernel>.adt`) copies a node's properties and its children's, not deeper levels.
- launchd.log of boot 1 names the exits the console does not: parsecd, runningboardd and powerexceptionsd with
  SIGSEGV, wcd and SpringBoard (twice in the log's 5 minutes) with SIGTRAP, powerexceptionsd once with the dyld
  assertion `!sMemoryManagerInitialized`, `iomfb_fdr_loader` exit 1.


## 11. What else costs performance or reliability (audit of 2026-11-22)

Inputs: the session folder `out/session-logs/2026-11-22/kbd-debug/` (not in git): iOS's log of the boot
`336E41F9DB7E414ABD4233A338BB9398` (262923 entries, 47.6 min once the times are right: the first item below),
`xnuhost.log` (that boot), `xnuhost-s3.log` and `live5.log` (a later session, host time 7205-8340 s), the
MobileGestalt cache `mg/mg.plist`; the iPhone18,2 tree `out/kernel-inputs/24A446/devicetree.bin` (read with
`xnuloader-inspect adt`, not committed); the root's `System/Library/xpc/launchd.plist` (`oneios-tool image apfs-copy`
of `os.img`). The cache's keys are obfuscated: a key is the first 22 characters of base64(MD5("MGCopyAnswer" + name))
(checked: `ArtworkTraits` gives `oPeik/9e8lQWMszEjbPzng`). A process start shows in the session logs as one
`triggered unnest of range ... of DYLD shared region` line.

| Item | Evidence | Cost | Fix |
|---|---|---|---|
| `ioslog` read the phone's times 52 times too slow | The decoder library converts ticks only for the timebase 125/3 (24 MHz); the phone's is 625/12 (19.2 MHz). The kernel's 10 s `oneios-cpu` lines were 0.19 s apart; `health` said the boot lasted 55 s | every gap, rate and "when" read from iOS's log was wrong (counts were right) | **Done**: `oneios-tool ioslog` scales the times itself (`tools/oneios-tool/README.md` "ioslog"); backboardd's own clock and the 10 s lines now agree with the entries' times |
| Background I/O throttled as on a rotating disk | Each session: `spec_open : ... isssd is (0)` for every hosted disk. XNU then uses periods of 40/85/200 ms (tier 1/2/3) in windows of 25/100/500 ms; the iPhone's NAND gets 5/15/25 ms and its `/defaults` sets `kern.io_throttle_period_tier3` 20, `kern.io_throttle_window_tier3` 100 | a utility or background I/O (indexers, `assetsd`, SQLite writers) slept up to 85 or 200 ms each while a foreground I/O was within the window; a lock they hold is held as long [I: not measured] | **Done**: `/defaults` has the iPhone's effective values (`runtime/loader/src/machine.c`, loader test). **Proposed**: the hosted disk publishes `Device Characteristics` = {`Medium Type` = `Solid State`} (`kernel/patches/oneios-hosted/storage/OneiOSHostedDisk.cpp`), so DKIOCISSOLIDSTATE answers 1 for APFS and the other askers too (kernel build needed) |
| `aonsensed` respawn loop | `live5.log`: 21 starts from 7790 s, every 10-20 s. iOS's log: `exited due to exit(0)`, then `Successfully spawned aonsensed ... because event publisher` at once; its job publishes `com.apple.proximity.launch` (deviceaccessd subscribes). wifid and locationd: `AONSense.isAvailable,false` | an xpcproxy, a dyld launch and a MobileGestalt cache load each 10-20 s | **Done**: daemon policy group `loops`; hosted 0053's default list for an existing Data store |
| `prngseedd` (`seputil --daemonize-reseed`) respawn loop | `live5.log`: 16 starts, about every 10 s; `Successfully spawned seputil because xpc event` (activity `com.apple.prngseedd.reseed`, interval 1800 s). No SEP here | the same per start | **Done**: as above |
| HWModelStr `oneios,xnuhost` | cache `/YYygAofPDbhrwToVsXdeA` = `oneios,xnuhost` (also `GGIIDN/ANr8X2WrgS6nBYQ`); audiomxd `Device tuning directory not found: /Library/Audio/Tunings/oneios,xnuhost`, `Cannot find preset file oneios,xnuhost/Sidetone/...`; atc `deviceModel=oneios,xnuhost` | per-board tables are not found (audio tunings, VAD strips) | Not changed: the board name stays out of `compatible` on purpose (`docs/hardware.md`, "Why not the board name"); hosted 0078 links only the haptics folder (since 0086 also the Actuator's VAD strip, `oneios,xnuhost/VAD/d42_actuator_general` -> `AID8022/VAD/actuator_general`: docs/hardware.md section 5). This boot's audiomxd still had no `/Library/Audio/Tunings/oneios,xnuhost`: check that its kernel had 0078 |
| marketing name `OneiOS guest` | cache `marketing-name` (`Z/dqyWS6OZTRy10UcmUAhw`) and `PhysicalHardwareNameString` (`bbtR9jQx50Fv5Af/affNtA`) = `OneiOS guest`; the iPhone tree's `product-name` is `iPhone 17 Pro Max` | Settings' About; apps that read the name | Proposed (the no-identity `/product`, the parent's) |
| `/product` keys of the iPhone the guest lacks | not in xnuhost's tree without an identity: `oled-display` 1, `display-corner-radius` 8 bytes (u32 62, u32 1: the Pro Max's 62-point corners [I]), `island-notch-location` 144, `device-perf-memory-class` 12 (since 2026-11-29 the opt-in `ONEIOS_MEMORY_CLASS=auto` or a class number writes CoreUI's class of the VM's RAM instead: [booter.md](booter.md) 2.1), `compatible-device-fallback` `iPhone17,2`, `supports-burnin-mitigation` 1, `thin-bezel` 1, `ui-background-quality` 100, `ui-weather-quality` 100, `display-workgroup-interval` 1, `hid-workgroup-interval` 1, `unique-model` `V54AP` (given since 2026-11-22 with the cameras, as "OneiOSAP" from 2026-11-23 and "ONEIOSV54AP" since 2026-12-10: with "V54AP" AVGestalt's webcam answer stopped all audio, and "OneiOSAP" has no digit for CommCenter's hardware-model parser on 24B156, docs/hardware.md section 7), `sub-product-type` and `fdr-product-type` `iPhone18,2` | per key: corner mask, Dynamic Island, cache sizes by memory class [I] | Proposed (the parent's; values in the report of 2026-11-22). The S24 Ultra's own corner radius is [U]: the display helper can read it from Android (`Display.getRoundedCorner`) |
| DeviceColor, DeviceEnclosureColor `unknown` | cache `mumHZHMLEfAuTkkd28fHlQ`, `JhEU414EIaDvAz8ki5DSqw` = `unknown` (iBoot fills them from syscfg; there is none) | colour-keyed defaults [I] | Proposed, low |
| analyticsd retries triald | 23 failed lookups of `com.apple.triald.namespace-management` by analyticsd; 45 `[TrialStateRelay] No sandbox extensions present, attempting to retry`; 138 `Namespace resolver file not present`; triald is in group `base` | analyticsd 10-147 % in the `oneios-cpu` lines; the retry's share [U] | Proposed: an A/B boot with `oneios-enable-jobs=com.apple.analyticsd,com.apple.triald` |
| MobileMail without maild | 1213 errors `EMRemoteConnection ... will re-attempt on daemon re-launch`, 1211 of them in one minute (15:08); Spotlight 5 failed lookups of `com.apple.mobilemail.services.xpc`; maild is in `base` | each send fails at once (no timeout) | none now |
| passd without nfcd | 136 `Failed to re-register with nfcd`, 119 `Unexpected connectionID`; nfcd in `base`, passd kept | fast failures | none now |
| MobileAsset short-term locks, errno 2 | 351 for `com.apple.linguisticdata`, 60 `AppleDepth.MLModel`, 52 `siri.tts`, 11 `search.queryparser` (kbd, Spotlight, cameracaptured, sirittsd, wifid); the file is `/private/var/MobileAsset/AssetsV2/locks/com.apple.UnifiedAssetFramework/<set>/shared_locks/atomic_instance_latest.locker`, a link mobileassetd makes for a downloaded asset set | each lock fails at once; the keyboard's path: `ioslog keyboard` | Not a seed fix: a link with no asset behind it would be a lie to the clients |
| chronod cannot write HEIC | 116 `CMPhotoCompressionSessionAddImage ... (codec: 'hvc1')`, 105 watchdog kills by chronod | blank widgets, retries | Known: the encoder bridge (`docs/hardware.md` 7g), off by default |
| runningboardd `setGPURole ... nil IOGPU device ref` | 123 | fast failures | the GPU path (`docs/gpu.md`) |
| backboardd `swap_wait ... = 0xe00002d5` | 230 lines, all in the first seconds of the boot | boot only | the display path |
| AttentionAwareness in backboardd | 5002 `notify client` lines in 8 minutes (2967 in one), to HomeGrabberView, AppSuggestionManager and sharingd; SpringBoard 2087 `attention client lost event tag is not a number`; events reached the clients 16-26 s after their own time | backboardd's CPU [I]; the delay looks like a result of backboardd's load, not its cause [I] | Proposed: look at it after the asset catalog fix |
| Wi-Fi scans | `scans asked 20 (started 4, reused 16)` | none | nothing to do: the driver reuses scans |
| cfprefsd `Couldn't open ... No such file or directory` | 4287 in the first 11 minutes of the boot, from 791 a minute down to 16 | first reads of absent plists | nothing to do |
| Most threads on the two E vCPUs (s9, 2026-11-22) | `perf: cpuN:` vCPU 0-1 0% idle, vCPU 2-7 85-99% idle in every period; the render server at 20-32 frames a second with 1.4-5.6 ms of GPU time; iOS's log (`s9b-ioslog`): SpringBoard 90 hangs (214.9 s), chronod 126 watchdog kills of widget extensions (`getAllDescriptors`, timelines) | launch and Control Center lag, blank widgets | Hosted `0085`: the Edge scheduler's E -> P edges opened (kernel/patches/oneios-hosted/README.md, "0085") |
| Fitness's first screen is black for about 80-90 s with no network | SpringBoard `scene content state changed: ready` (a first frame), Fitness `Waiting to show onboarding until initial queries complete`; fitcored's Fitness+ queries through AppleMediaServices fail slowly with no network and no storefront (`queryActiveWorkoutPlan ended in 82.3 s`, `fetchServiceSubscription ended in 93.3 s`, `AMSErrorDomain Code=205`), then `is presenting onboarding: 1`. Its failed lookups (amsengagementd, itunescloudd's in-app messages, fairplayd: groups base and hardware) end at once (`error = 3`) | the app looks dead at first launch | Not a render or policy fault. `0085` takes the CPU part out (fitcored and healthd at default and utility QoS were on the E vCPUs); with Wi-Fi the bag loads can answer (not tested) |

### 11.1 LaunchServices' first-boot seeding on a slow phone (Xiaomi Mi A3, 2026-12-01)

Inputs: `out/logs/treble-mia3-0320` (not in git): the Mi A3's Treble standalone session of 2026-11-30 19:33 (24B156,
2.3 h), its `xnuhost.log` and iOS's log (219733 entries), and the earlier `treble-slotb-*` and `laurel*` pulls.

- **What looked like a loop is the first registration, never finished.** lsd ran at 100-155% for the whole session.
  No session on the Mi A3 has ever saved a LaunchServices database (every `oneios-ls-state:` line: the app protection
  store only, or `no LaunchServices database`), so each boot starts lsd's seeding from nothing (`Seeding database with
  UID: 501`): every system app and plug-in is inspected, given its data container (`container_recreate_structure`,
  `container_set_code_signing_info_for_identifier`) and registered. By 21:25 it had 347 apps and 495 extensions,
  about 6 s each; the PC's 24A446 count was 346 apps and 928 plug-ins (kernel/patches/oneios-hosted/README.md "0060"),
  so it needs about 3 h, and a session that ends sooner leaves nothing (lsd saves at the end). Once one session
  finishes, hosted `0043` and `0060` keep the database and the next boots load it.
- **`set_data_protection ... 3→(72) UNSUPPORTED` is not the cause.** It comes once per new container (843 lines for 843
  different containers), from containermanagerd's own check of the volume (`Data protection not supported for
  containers at [/private/var/mobile/Containers/Data/Application]`): the Data volume is mounted without `MNT_CPROTECT`,
  as on the S24 Ultra (the same reason as sqlite's `volume does not support data protection`). MobileInstallation logs
  it and goes on (`Registered bundle status = success`). Per-file classes are kept as an attribute by hosted `0022`
  (`owner-dataprotect`). `Failed to enable fast disk stats ... Code=45` beside it is the same kind (ENOTSUP), once per
  container. No change.
- **The lsd "crash" is a diagnostic.** The corpse at 19:40:38 follows `process lsd [124] crossed memory high watermark
  (16 MB); EXC_RESOURCE`: a report, not a death (lsd kept pid 124). `caught burning CPU` lines (lsd, and spindump
  sampling it) come from the same seeding.
- **Where it ran (the fix).** The seeding is one default-class thread: it ran on the E vCPUs (the A53s, capacity 572)
  while the A73s were 34-77% idle. Since 2026-12-01 xnuhost adds hosted `0115`'s `oneios-cpufreq-classes=0x3c8` on
  this phone only: default and user-initiated threads start on the P cluster (`docs/hardware.md` 1). Proof on the
  phone: `oneios-cpufreq: classes on the P cluster and boosted 0x3c8`, `perf: qos:` default work on cpu4-7, lsd's
  `registered app bundle` lines closer together, and in a later boot `oneios-ls-state:` naming a
  `com.apple.LaunchServices-*.csstore`. Not booted.
- **backboardd at 60% all session** was the motion stream (`docs/hardware.md` 7i): the Mi A3 row now says `sensors-hz=25`.
- Left: the seeding still has to finish once on each new Data store; keep the first session on a new store up until
  iOS's log has lsd's `Noting rebuild statistics` (or `oneios-ls-state:` shows a `.csstore`), and do not return or
  stop it before. Why each bundle costs about 6 s of a core (3 s inspect, 3 s after `Generating identifiers for
  vendor`) is not known; a stack sample of lsd during the seeding (`oneios-tool log stacks --proc lsd`) would say.

## 12. Sandbox grants for the paravirtualized services — the MACF audit (2026-12-04)

Our kernel hosts services whose user clients guest processes open (`IOServiceOpen` + a class name). Since the
grant-decides hosted patch (0033, `kernel/patches/oneios-hosted/0033-gpu-grant-decides.patch`), the sandbox's
verdict on such an open is replaced for the processes the service names in `NativeSandboxGrantProcess`: a
comma-separated list of process names, each compared in full (16 characters, `proc_selfname`; a 17th-character
name is matched by its first 16 — how `com.apple.WebKit*` matches) against the caller's. A process the list names
skips `mac_iokit_check_open` on both the service and its user client; everyone else keeps the sandbox's verdict,
where Apple's profiles still decide as on a real iPhone. A publisher that names no grant relies on the profiles
of every caller naming the class — on a guest these are the iPhone's profiles, not this hardware's, so any
legitimate caller they miss is refused (`IOUC <class> failed MACF in process pid N, <name>`) and falls back,
silently, to a slower path.

The audit (fix-120fps-latency, 2026-12-04) walked every publisher and the newest boot
(`out/session-logs/2026-12-04-owner-new/xnuhost.log`):

| Service (user client) | Publisher | Grant today | Needs / evidence | Impact if refused | Fix |
|---|---|---|---|---|---|
| `IOPMrootDomain` (`RootDomainUserClient`) | Apple's `iokit/Kernel/IOPMrootDomain.cpp` (class set in init, no grant) | **none → set by 0120** | `IORegisterForSystemPower` for every daemon and app; the boot refused the browser: `IOUC RootDomainUserClient failed MACF in process pid 803, MobileSafari`, twice `pid 823, com.apple.Safari` | the browser misses all power/thermal notices; log noise | 0120: grant `backboardd,SpringBoard,MobileSafari,com.apple.Safari` |
| `AppleVideoToolboxParavirtualizationDriver` | `external/UniXNU-droidvm/package/DroidVMVTParavirt.cpp` (`staged/codec_paravirt.rs` edit 8) | `com.apple.WebKit*,videocodecd` (3178358a) | WebKit's GPU process decodes video; `IOUC AppleVideoToolboxParavirtualizationUserClient failed MACF in process pid 810, com.apple.WebKit` — Safari decoded in software (`WebKit.GPU` 102% CPU, heat) | software H.264/HEVC on every web video | fixed on this branch, awaits boot |
| `AGXAccelerator` (Metal/GL, `AGXDeviceUserClient`) | `package/DroidVMGpu.cpp` (grant from boot argument, default `backboardd`) | yes (0033) | backboardd and the render server; iconservicesagent was refused before 0033 (no icons) | no icons / no Metal | done |
| IO80211 interface (`wifid`,`wifip2pd`) | `net/OneiOSWifi.cpp` 1107 | `wifid,wifip2pd` | granted; the `0xe00002c2` (`kIOReturnBadArgument`) answers of the same boot (`ONEIOS WIFI: wifid[48] asks the interface for a user client of type 0x0`) are a plumbing gap of the type-0 open, not MACF — the net agents' file | retry noise; owned elsewhere | wifi agent's lane |
| AWDL event service | `net/OneiOSAwdl.cpp` 1065 | yes | occupancy counted each 60 s | — | done |
| speaker/microphone (`DroidVMAudioUserClient`) | `package/DroidVMAudio.cpp` 233 | none | coreaudiod's HAL enters: `speaker running, mic idle, 3 clients (hog 115)`; no refusal ever logged | none seen; a future profile change would silence audio | watch; grant only on evidence |
| motion (`AppleSPUHIDDeviceUserClient`) | `package/DroidVMMotionHid.inc` 158 | none | `SPU channel opens 0` every 60 s — CoreMotion feeds through the HID reports instead; no refusals | none seen | watch |
| `FairPlayIOKit` (`com_apple_driver_FairPlayIOKitUserClient`) | `fairplay/OneiOSFairPlay.cpp` 926 | none | starts in software; no guest UC open yet (the recurring `bluetoothd … IOClassNameOverride … 0xe00002f0` lines are property probes, not opens) | FPS-protected playback would refuse on first use | add `mediasmd`,`mediaremoted` grant with the first refusal's line as evidence |
| display framebuffer (`IOMobileFramebufferLegacy`, GOP presenter) | `NativeLegacyDisplay.cpp` / `NativeGOPPresenter.cpp` + `display/OneiOSDisplay.cpp` | none needed | backboardd renders through Apple's adopted chain; `oneios-display-report: clients 0` counts only this archive's swap-validating clients | — | none |
| touch/pen/buttons (`IOHIDEventServiceUserClient`) | `hid/OneiOSHidInput.cpp` (adopted `IOHIDFamily`) | none needed | `oneios-hid: buttons/touch/pen: 1 user client(s) … (pid 63, backboardd)` | — | none |
| camera, haptics (`Actuator`), key store (`AppleKeyStoreUserClient`) | the bridges, `keystore/OneiOSKeyStore.cpp` | none needed | `ONEIOS CAMERA: user client opened by cameracaptured`; `ONEIOS HAPTIC: … opened by audiomxd`; keybagd's selectors answered (selector 107's `0xe00002c7` is a feature gap, not a refusal) | — | none |

Rule for every future publisher: set `NativeSandboxGrantProcess` beside `IOUserClientClass` in the same edit that
publishes the user client, name at most the processes a refusal line proves (or the profiles demonstrably miss),
and keep every name within the 16 characters `native_sandbox_grant` compares. Host-checked per patch
(`kernel/tests/host.sh`, 0120); the codec's is `tools/oneios-tool` `staged/codec_paravirt.rs` `grant_edit_shape`.
Phone-proof so far: 0120 and the codec edit are built but **not yet phone-booted**; the next boot must show no
`failed MACF` line for `RootDomainUserClient` or the video toolbox, and the codec's
`IOUC … failed MACF` absence with `videocodecd` decoding.
