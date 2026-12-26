# Cellular: mobile data, SIM, SMS, calls and eSIM for iOS (feasibility and plan, 2026-12-05)

The owner, 2026-12: "see if we can enable SIM control and eSIMs and SIM data and whatnot". This file holds what the
phone and iOS 27 have, what of it is feasible on the hosted design, in what order, and what was built. Marks: **[F]**
read on the phone or in a file with the command given; **[I]** inference; **[U]** unknown until a phone session;
**[E]** an effort estimate (a guess, in working days of one agent with phone access).

**Status (2026-12-06).** iOS still has no Apple baseband node in the device tree, so CommCenter runs as
`CommCenter-noncellular` ([userland.md](userland.md) section 4). What is now built and host-tested for the S24 Ultra:
1. **Stage 1 (`phone sim` + `xnuhost` `cell:` line):** `onecell-parse` (`runtime/bridges/cell/parse/`) is wired into
   `oneios-tool phone sim [status|esim|probe]` (privacy-safe SIM1/SIM2 + active/stored eSIM counts + `wifi=cell`
   verdict; strips all ICCID/IMSI/EID/phone numbers/cell IDs) and into `xnuhost` (`runtime/xnuhost/src/session/bridges.rs`)
   so `wifi=cell` logs a lasting `cell:` summary & uplink verdict at session start (safe with zygote stopped).
2. **Stage 2 (Direct Android Stable AIDL `IRadio*` v2 host client):** `runtime/bridges/cell/` (`onecell` + `cellctl`)
   implements a static AIDL client over `onebridges::hal::{aidl, binder}` for Samsung `rild`'s
   `android.hardware.radio.{modem,sim,network,data}.IRadio*/slot1` & `/slot2` (version 2, exact SHA-1 hashes verified
   read-only against live SM-S928B `rild` on 2026-12-06), covering `setResponseFunctions`, `getBasebandVersion`,
   `getIccCardStatus` (SIM + eUICC `has_eid`/`slotMap`/`supportedMepMode`), `getOperator`, `getDataRegistrationState`,
   `getSignalStrength`, `getDataCallList`, `setupDataCall`, `deactivateDataCall`, unsolicited `IRadio*Indication` /
   `IRadio*Response`, `*_ACK_EXP` wakelock acknowledgements, and clean detach (`setResponseFunctions(null, null)`) on
   shutdown. Opt-in in `xnuhost` via `ONEIOS_CELL_IRADIO=1` (no S24 Ultra default flipped unbooted).
3. **Stage 3 (iOS 27.2.1 `24B156` selector audit):** verified against the `24B156` dyld shared cache index
   (`out/dsc-index`): `STTelephonyStateProvider`'s key ObjC readers (`subscriptionInfoForSlot:`,
   `isSIMPresentForSlot:`, `isDualSIMEnabled`, `carrierBundleInfoForSlot:`, `signalStrengthChanged:info:`, etc.) remain
   present in `24B156` (section 2).

**Why cellular and eSIM do not work in iOS on the owner's phone (traced 2026-12-06, read-only, beside a running
session) [F]:**
1. **No line to carry data.** `oneios-tool phone sim` in the session: `SIM1 absent; SIM2 absent (dsds)` from
   `gsm.sim.state`, the same as beside One UI on 2026-12-05 (section 1: 6 eSIM profiles stored, **none enabled**).
   With no SIM and no enabled eSIM profile the modem has nothing to register, so no path (ours or Android's) has mobile
   data. Fix on the phone, not in code: enable a SIM or an eSIM profile and Mobile data in One UI before the switch.
2. **The S24 Ultra never took the mobile-data uplink.** The session runs `wifi=auto` (the Wi-Fi chip). The fallback to
   `wifi=cell` when One UI has mobile data and no Wi-Fi existed only behind `ONEIOS_WIFI_CELL_IF_NO_WIFI=1`, an
   environment variable set by the S25 Ultra's host row: no `xnuhost.conf` key, so on this phone a switch made on mobile
   data left iOS with no network and no line saying why. **Fixed:** `wifi-cell-if-no-wifi=0|1` and `cell-iradio=0|1`
   are `xnuhost.conf` keys (`phone conf set`, no image staging; over the environment), and `wifi=auto` with a mobile
   address and no Wi-Fi one now logs `wifi: One UI had no Wi-Fi connection but mobile data on rmnet_dataN: iOS gets the
   Wi-Fi chip ...` when the key is off. The default stays off (no unbooted S24 Ultra default flip).
3. **The IRadio client asked the wrong slot.** `ONEIOS_CELL_IRADIO=1` opened slot 1 unless `ONEIOS_CELL_SLOT=2`; on this
   dual-SIM phone the active line (an eSIM, `persist.radio.esim.slotswitch=tsds2`) can be slot 2. **Fixed:** xnuhost
   opens the slot whose SIM is READY in `gsm.sim.state` (`Snapshot::data_slot`), `ONEIOS_CELL_SLOT` over it.
4. **`phone sim` claimed `0 active eSIM / 0 stored` in a session**, where `dumpsys isub` is gone with zygote and the
   counts are unknown. **Fixed:** it says `eSIM profile counts unknown (no dumpsys isub ...)` (`Subs::known`), and its
   hint names `wifi-cell-if-no-wifi=1`.
5. **SIM/eSIM state in iOS: by design not yet.** iOS's log (`out/boot15f/ioslog.txt`, 24B156) shows the
   `CommCenter-noncellular` of section 2 as expected: `Could not find SubscriberSimInterface for getSIMStatus`,
   `Baseband not booted in correct state for kOnline; waiting`, `ddb.mgr no active personality!`. Without an Apple
   baseband CommCenter has no SIM to show, and the eSIM pane (`CellularPlanDaemon.xpc`) is not loaded: on-iOS eSIM is
   not feasible (section 6); a status-bar SIM/operator/bars display is stage 4 (not built).

**Phone vs host status:** Samsung `rild`'s live AIDL v2 versions and interface hashes were read-only verified on the
owner's SM-S928B (2026-12-06); `wifi=cell`, `phone sim`, `cellctl`, and the `IRadio*` client are host-tested only
(**not booted** in a cellular `wifi=cell` session yet).

## 1. The phone's telephony (SM-S928B, S928BXXS6EZJ1, Android 17 / SDK 37, vendor SDK 34) [F, 2026-12-05]

Read with adb beside One UI, nothing changed (`adb -s <serial> shell ...`; `su -c` where marked):

| Fact | Value | Command |
|---|---|---|
| SIMs | both slots `ABSENT`; radio on (`mRadioPowerState=1`), both slots out of service; mobile data off | `getprop gsm.sim.state`, `dumpsys telephony.registry`, `settings get global mobile_data` (0) |
| Multi-SIM | `dsds` (dual SIM, dual standby: one data SIM at a time; `mMaxActiveDataSubscriptions=2`) | `getprop persist.radio.multisim.config` |
| eSIM | an eUICC (`Euicc enabled=true`); 16 stored subscriptions of which 6 are eSIM profiles, **none active**; LPA `com.samsung.euicc.service.EuiccServiceImpl` (Samsung's), Google's `com.google.android.euicc` also runs; `persist.radio.esim.slotswitch=tsds2` | `dumpsys isub` (counts only: it prints ICCIDs and numbers), `dumpsys econtroller`, `ps -A` |
| Baseband | `S928BXXS6EZJ1`, `gsm.version.ril-impl` = `Samsung RIL Preload` | `getprop` |
| The RIL | **Samsung's own `rild`** (`/vendor/bin/hw/rild`, init service `ril-daemon`, user `radio`, domain `u:r:rild:s0`, caps NET_ADMIN NET_RAW). Qualcomm's `qcrild`, `netmgrd` and `dataqti` are replaced by dummies (`vendor.samsung.rilchip.qcom.rc`: "Avoid running ril-daemon services on qualcomm model") | `su -c 'cat /vendor/etc/init/vendor.samsung.rild.rc /vendor/etc/init/vendor.samsung.rilchip.qcom.rc'`, `ps -A -o PID,USER,LABEL,NAME` |
| Radio HALs (AIDL, served by rild) | `android.hardware.radio.{data,messaging,modem,network,sim,voice}.IRadio*/slot1` and `/slot2`, `radio.config.IRadioConfig/default`, `radio.sap.ISap/slot1,2`; all at **version 2** in the vendor manifest; live `GET_VERSION` (2) and `GET_HASH` verified read-only on SM-S928B (2026-12-06): `modem`=`09927560afccc75a063944fbbab3af48099261ca`, `sim`=`4f348cc7aca716cc41c09ea95895c4b261231035`, `network`=`1b6608f238bd0b1c642df315621a7b605eafc883`, `data`=`cb458326b02e0e87143f24118543e8cc7d6a9e8e`, `config`=`0be135cf3de9586d6aab5b8cb6af0ba425431743` (exact match to AOSP frozen `aidl_api/.../2/`). Samsung's extensions `vendor.samsung.hardware.radio.{bridge,data,messaging,network,sim}.ISehRadio*/slot1,2` and `ISehRadioChannel/{imsd,imsd2,epdgd,epdgd2}` | `service list`, `su -c 'service call <svc> 16777215'`, `su -c 'service call <svc> 16777214'` |
| Root can find them | `service check android.hardware.radio.data.IRadioData/slot1`: found (as `u:r:ksu:s0`, Enforcing) | `su -c 'id -Z; service check ...'` |
| Other modem daemons (init) | `imsd` (IMS), `multiclientd`, `cass`, `qms`, `tlpd`, `adpl`, `ipacm` (+`ipacm-diag`), `shsusrd`, `diag-router`, `rmt_storage`, `tftp_server`, `pd-mapper` | `ps -A` |
| Telephony in zygote's world | `com.android.phone` (the framework's RIL client, DataNetworkController), `com.samsung.android.app.telephonyui`, `com.sec.epdg`, `com.sec.imsservice`, `.qtidataservices`, both LPAs | `ps -A` |
| Data interfaces | `rmnet_ipa0` (up) with `rmnet_data0..13` on it, all down now; `ril.data.intfprefix=rmnet_data` | `su -c 'ip -br link'`, `getprop` |
| Routing | netd's per-network table is 1000 + ifindex, named after the interface (`1044 wlan0`; wlan0's ifindex 44): what `oneios-net.sh` assumes. Default now: `1.1.1.1 via 192.168.1.1 dev wlan0 table wlan0` | `su -c 'cat /data/misc/net/rt_tables; ip -4 route get 1.1.1.1'` |
| tun | `/dev/tun` and `/dev/net/tun` exist | `ls` |
| QRTR | the kernel has `AF_QIPCRTR` (`/proc/net/protocols`); the modem's QMI services are on it (`glink_modem`) [F for the socket family; I that rild is their client] | `cat /proc/net/protocols` |

## 2. What iOS 27 needs (`24A446` & `24B156`) [F unless marked]

Read in the `24A446` image (`oneios-tool image apfs-ls|apfs-copy`) and verified in the `24B156` (iOS 27.2.1) dyld
shared cache index (`out/dsc-index/78b55cff20f43a3981afb6530b7e9789/names.bin`, 2026-12-06):

- `com.apple.CommCenter.plist` loads only with a device-tree `baseband` node (`_LimitLoadToDeviceTree`);
  `com.apple.CommCenter-noncellular.plist` (same label, same binary
  `/System/Library/Frameworks/CoreTelephony.framework/Support/CommCenter`, 40 MB) only without one. Our device tree
  leaves `baseband` out (`userland/config/device-iphone18,2.toml` `[adt.absent]`), so the non-cellular one runs. The
  cellular plist adds the Mach services `com.apple.CellularPlanDaemon.xpc` (eSIM plans) and `commcenter.carrierspace`.
- The cellular CommCenter wants a real Apple baseband: IOKit `AppleBaseband*` and `IOAppleConvergedIPCBBUserClient`
  (Apple's PCIe IPC to the modem), `AppleIPAppender` (the data path), `libQMIParserDynamic.dylib` (QMI),
  `libARI.dylib` (Apple's ARI protocol), `libBBUpdaterDynamic.dylib` (boots and personalises the baseband firmware),
  and makes `pdp_ip0..pdp_ip9` itself.
- **24B156 SpringBoard & CoreTelephony symbol audit [F, 2026-12-06]:** concise selector summary from `24B156`:
  - `STTelephonyStateProvider` (SystemStatusServer / SpringBoard status bar): **still present and intact** in `24B156`
    with `subscriptionInfoForSlot:`, `isSIMPresentForSlot:`, `isDualSIMEnabled`, `isCellularRadioCapabilityActive`,
    `isRadioModuleDead`, `carrierBundleInfoForSlot:`, `mobileEquipmentInfoForSlot:`, `signalStrengthChanged:info:`,
    `operatorNameChanged:name:`, `simStatusDidChange:status:`, `dataStatus:dataStatusInfo:`, `servingNetworkChanged:`,
    `currentDataSimChanged:`, and `subscriptionInfoDidChange`.
  - `STTelephonyStatusDomainDataProvider` (`_updateDataForSlot:`), `STTelephonyStatusDomainData`,
    `STTelephonyStatusDomainSIMInfo`, and `STTelephonySubscriptionInfo` remain present in `24B156` — confirming that a
    SpringBoard/SystemStatus hook feeding live `IRadio*` slot state (bars, operator, RAT, SIM/No SIM) is viable on
    iOS 27.2.1 without emulating Apple's baseband stack.
  - `CoreTelephonyClient` (`getSubscriptionInfo:`, `getSubscriptionInfoWithError:`) and `CTCellularPlanManager`
    (`addNewPlanWithCardData:...`, `didSelectPlanItem:isEnable:`, `didSelectPlanForData:`,
    `activatePlanPendingTransfer:completion:`) all route over XPC to cellular `CommCenter` / `CellularPlanDaemon.xpc`
    and Apple's carrier/eSIM activation servers — confirming on-iOS eSIM LPA installation remains outside this design.

## 3. What a session does to Android's telephony [F: plan-ios-first-session.md 1, oneos/interface.md 4]

Every session (hosted and takeover) stops zygote: **`com.android.phone` and system_server die**, so nothing on the
Android side is a client of rild any more, nothing keeps a data call up, answers the modem's SIM or SMS
indications, or keeps IMS (VoLTE) registered (`com.sec.imsservice`, `com.sec.epdg` are zygote apps). rild, imsd and
the other modem daemons are init services and keep running; plan-ios-first-session.md classes them "not classified: do
not stop before a restart test beside One UI". At the return zygote starts `com.android.phone` again; it calls
`setResponseFunctions` on every IRadio HAL and reads the state anew [I: AOSP's RIL client does this on start].

[U] what Samsung's rild does with a data call when its client dies: keeps it (the rmnet route and netd's table stay,
since netd keeps running and nothing tells it otherwise), or deactivates it. This decides stage 1 below.

## 4. Item 1: mobile data for iOS

| Option | What | Verdict |
|---|---|---|
| (a) `pdp_ip0` through CommCenter | an Apple-style cellular interface | **No**: needs the cellular CommCenter and so the Apple baseband stack of section 2 [I: months, no reference] |
| (b) `wifi=cell` (exists) | iOS's en0 is a made-up joined open network "OneiOS uplink"; its frames go to a tap; `oneios-net.sh` NATs the tap to the phone's default network, rmnet included | **First.** Built, host-tested, never run on the phone. Cost: in that mode iOS has no real Wi-Fi (the Wi-Fi bridge does not run), and iOS believes it is on Wi-Fi (no cellular icon, no data-saving logic) |
| (c) a second plain Ethernet `en1` | a second virtio-net device without the 802.11 subclass (UniXNU-droidvm's `DroidVMVirtioEthernet`), backed by the same tap + NAT, beside the real Wi-Fi on en0 | **Second.** configd takes an Ethernet service with DHCP from the bridge; [U] its service order against en0 (iOS ranks Ethernet above Wi-Fi [I]): the bridge would hold en1's link down while en0 is joined. Needs a guest kernel archive change and a device-tree node [E 3-5] |

What (b) needs on the Android side, in order of risk:
1. A data call up at the switch: mobile data on in One UI and the SIM's network the default (no Wi-Fi joined), so
   `ip -4 route get 1.1.1.1` names `rmnet_dataN`. `onecell` says so in one line before the switch (section 9).
2. **The call surviving zygote's stop** [U]. If rild tears it down, the fix is our own IRadio client (stage 3): the
   same static AIDL client the Wi-Fi bridge uses for the supplicant (`runtime/bridges/hal/aidl.rs`, `binder.rs`;
   callbacks from a vendor HAL into our `ksu` process are proven by the Wi-Fi join of 2026-11-12,
   [hardware.md](hardware.md) 3) calling `IRadioData.setupDataCall` with the APN One UI used, then giving the
   interface the address and routes from `SetupDataCallResult` (the framework's job on Android).
3. `oneios-net.sh up` with the rmnet uplink: the rules use netd's table of the uplink, `iptables` MASQUERADE. rmnet
   is raw IP (no Ethernet header) [F: `ip -br link` shows no address]; NAT does not care.
4. IPv6-only carriers (464XLAT, `v4-rmnet_data*` clat): netd's clatd is started by the framework, which is gone [I];
   the IPv4 NAT then has no IPv4 uplink. [U] on the owner's carrier; `onecell` treats `v4-rmnet*` as cellular.

## 5. Item 2: SIM status, SIM control, SMS, calls

- **A QMI proxy to iOS's CommCenter: no.** CommCenter speaks Apple QMUX over its own PCIe IPC plus ARI and the
  BBUpdater boot (section 2); Samsung's rild already owns the modem's QMI clients, and a second raw QMI client would
  fight it. [E: months; not planned]
- **Android's IRadio AIDL as the source: yes, feasible.** In a session nobody else is rild's client, so a bridge in
  xnuhost (or a helper) can `setResponseFunctions` on `IRadioSim`, `IRadioNetwork`, `IRadioModem` slot1/2 and read:
  card status (`getIccCardStatus`), registration and operator (`getDataRegistrationState`, `getOperator`), signal
  (`getSignalStrength`), with unsolicited indications for changes. [I] Samsung's `ISehRadio*` are not needed for this.
- **iOS side for the status:** the SpringBoard hook route of section 2 (bars, operator, No SIM / Locked / No
  Service), fed by a small guest device or sysctl as iOSPlus10's `kern.laurel_cell_state`. Settings' Cellular pane
  reads CommCenter's XPC and stays empty [I]. [E 5-8 for status bar + host tests, after the 24A446 selector check]
- **SIM PIN unlock / SIM on-off:** `IRadioSim.supplyIccPinForApp`, `setUiccSubscription` exist; an iOS UI for them
  does not (CommCenter's). Feasible only as an `oneios-tool`/app action, not in iOS's Settings. [E 2 after status]
- **SMS:** `IRadioMessaging` gives received PDUs (`newSms`, which must be acknowledged with
  `acknowledgeLastIncomingGsmSms` or the network re-sends) and `sendSms`. Showing them in iOS's Messages needs IMCore
  /CommCenter: not feasible. Realistic: the bridge acknowledges and stores SMS during a session so none is lost, and
  One UI's Messages gets them at the return [I: needs writing to telephony's provider; E 4-6]. **Risk today:** an
  SMS that arrives during a session is not acknowledged by anyone [I]; whether the network re-delivers it after the
  return is [U].
- **Calls:** voice needs IMS (VoLTE/VoNR, `imsd` + `com.sec.imsservice`, gone in a session) or CS fallback,
  plus the modem's audio path (AudioReach voice graph) and CallKit-less iOS UI. **Not feasible** in this design.
  Incoming calls during a session are missed [I]; One UI shows them after the return only if the network leaves a
  missed-call notice.

## 6. Item 3: eSIM

- Android: `EuiccManager` (system_server) + the LPA (`com.samsung.euicc`) talk to the eUICC through the framework's
  `UiccController` over `IRadioSim` APDU channels. All of it is in zygote's world: in a session there is no LPA.
- iOS: eSIM plans live in the cellular CommCenter (`CellularPlanDaemon.xpc`) and Apple's carrier/entitlement
  servers (activation, carrier bundles). **Not feasible**: no baseband path to the eUICC, and Apple's activation and
  entitlements are Apple's and the carrier's.
- **Realistic:** manage eSIM profiles in One UI before the switch (enable the profile; it becomes `READY` in a
  slot), and let iOS see the active line through the status of section 5. `onecell` counts stored and active eSIM
  profiles (never their ICCIDs) so `phone sim` can say "6 eSIM profiles stored, none active" before a switch.

## 7. Item 4: the IMEI in iOS

Another helper adds the config keys and `oneios-tool phone identity imei --from-phone` (the device identity,
[userland.md](userland.md)). Nothing cellular depends on it; iOS shows it in About without a baseband [I].

## 8. The staged plan (smallest useful first)

| Stage | What | Status / Needs | [E] |
|---|---|---|---|
| 0 | `onecell-parse`: SIM / registration / data / uplink line and `wifi=cell` verdict from Android's text | **done** (host-tested) | done |
| 1 | `oneios-tool phone sim [status\|esim\|probe]` + `xnuhost` `wifi=cell` `cell:` startup line (`Snapshot::parse_session`, safe with zygote stopped) | **built & host-tested** (needs first phone session with a SIM/eSIM, mobile data on, Wi-Fi off, `wifi=cell`: proof lines `cell: ... wifi=cell: over mobile data (rmnet_dataN, SIM1 ...)`, `oneios-net: up: oneios0 192.168.77.1/24 -> rmnet_dataN`) | done (code) |
| 2 | Direct static AIDL `IRadio{Modem,Sim,Network,Data}` v2 host client (`runtime/bridges/cell/src/{iradio,client}.rs`) + `cellctl` binary + opt-in `ONEIOS_CELL_IRADIO=1` xnuhost hook (with `setupDataCall`/`deactivateDataCall` and clean `setResponseFunctions(null, null)` detach on shutdown) | **built & host-tested** (hashes/versions verified read-only on live SM-S928B `rild`; needs first session boot to check whether `rild` keeps One UI's call alive or requires `setupDataCall` + rmnet route setup) | done (client) |
| 3 | `en1` plain Ethernet (`DroidVMVirtioEthernet`) beside real Wi-Fi on `en0`, link held down while `en0` is joined | next: hosted kernel archive change + device-tree node | 3-5 |
| 4 | SpringBoard `STTelephonyStateProvider` status-bar hook (bars, operator, RAT, No SIM) fed by Stage 2's `IRadio*` client via a guest bridge/sysctl | next (`24B156` selectors confirmed intact in section 2) | 5-8 |
| 5 | SMS preservation during a session (`IRadioMessaging` acknowledge + store, hand to One UI at return) | future (builds on Stage 2's `IRadio*` client) | 4-6 |
| Architectural limits (not feasible in this design) | Apple's proprietary `AppleBaseband*` / `IOAppleConvergedIPCBBUserClient` / QMUX / ARI / `libBBUpdaterDynamic.dylib` stack, on-iOS eSIM LPA installation (`CellularPlanDaemon.xpc` + carrier/Apple activation), VoLTE/VoNR IMS calls (`com.sec.imsservice` + AudioReach voice graph), iOS Messages SMS | Apple baseband + carrier/IMS stack | - |

## 9. What is built: `runtime/bridges/cell` (`onecell`, `onecell-parse`, `cellctl`)

Split cleanly into two workspace members in `runtime/Cargo.toml`:
- **`runtime/bridges/cell/parse` (`onecell-parse`):** pure Rust, zero dependencies, no I/O — shared by both
  `onecell` (`runtime/`) and `oneios-phone` (`tools/oneios-tool/`). Inputs are Android's own text; ICCID, IMSI, EID,
  phone numbers, cell identities and emergency numbers are never kept (verified by privacy regression tests).
- **`runtime/bridges/cell` (`onecell` + `cellctl` binary):** re-exports `onecell-parse`, and adds the static Android
  Stable AIDL v2 client over `onebridges::hal::{aidl, binder}` (`src/iradio.rs`, `src/client.rs`, `src/bin/cellctl.rs`).

| Module / Command | What it covers | Keeps / Guarantees |
|---|---|---|
| `onecell-parse::props` | `getprop` | SIM state per slot, baseband, multi-SIM mode, `ril.data.intfprefix`, `gsm.network.type`, `gsm.operator.alpha`, `persist.radio.esim.slotswitch`, `gsm.version.ril-impl`, airplane mode |
| `onecell-parse::registry` | `dumpsys telephony.registry` (state block only) | per slot: voice/data registration, data connection, data RAT, operator short name, mobile data switch, in a call; `mActiveDataSubId`, `mRadioPowerState` |
| `onecell-parse::isub` | `dumpsys isub` | modem count, active subscriptions (slot, eSIM or not), stored and eSIM counts, data sub ids, `Euicc enabled` |
| `onecell-parse::uplink` | `ip -4 route get 1.1.1.1` | default network interface and table; Wi-Fi, cellular (`rmnet*`, `v4-rmnet*`, `ccmni*`, `v4-ccmni*`, `seth_*`, prefix property) or other |
| `onecell-parse::Snapshot` | all four (or `parse_session` with `getprop` + route alone) | `summary()` (one `cell:` line), `detail_lines()`, `cell_uplink()` verdict |
| `onecell::iradio` | Frozen AOSP v2 AIDL codecs for `IRadio{Modem,Sim,Network,Data}` | Verified S24U v2 hashes, exact method codes, `CardStatus` (strips ICCID/EID to `has_iccid`/`has_eid`), `RegStateResult` (skips `CellIdentity` union), `SignalStrength` (`best_dbm()`/`bars()`), `DataProfileInfo`, `SetupDataCallResult`, `setupDataCall`, `deactivateDataCall` |
| `onecell::client` | Static `/dev/binder` client (`probe_slot`, `probe_config`, `RadioClient`) | Read-only probe safe beside One UI; active session client with 8 callback objects, `Condvar` reply waiting (no polling), automatic `*_ACK_EXP` `responseAcknowledgement()`, and clean shutdown (`deactivateDataCall` for owned CIDs + `setResponseFunctions(null, null)`) |
| `cellctl` | `cellctl probe \| snapshot \| status` | `probe` is read-only beside One UI; `status` refuses while `com.android.phone` is running unless `--force` |
| `oneios-tool phone sim` | `phone sim [status\|esim\|probe]` | Batched read-only root collection over adb (skips `dumpsys` gracefully during an open session), privacy-safe summary + eSIM readiness + `cellctl` probe wrapper |

Host tests (2026-12-06):
- (2026-12-06, the cellular fixes) `cargo test --manifest-path runtime/Cargo.toml -p onecell -p onecell-parse -p oneios-switches -p xnuhost`
  (`session_detail_says_esim_counts_unknown`, `iradio_slot_is_the_ready_sims`, `conf_key_over_env`, the config keys) and
  `cargo test --manifest-path tools/oneios-tool/Cargo.toml -p oneios-phone sim`
- `cargo test --manifest-path runtime/Cargo.toml -p onecell -p onecell-parse` (snapshot, session-mode, privacy, AIDL v2
  wire round-trips, callback dispatcher lifecycle, ACK_EXP handling, malformed parcel rejection)
- `cargo test --manifest-path runtime/Cargo.toml -p xnuhost` (includes `cell_startup_line` test in `session/bridges.rs`)
- `cargo test --manifest-path tools/oneios-tool/Cargo.toml -p oneios-phone` (includes `phone sim` section/privacy/CLI tests)

Phone proof commands (when ready for a cellular session on SM-S928B):
- Beside One UI (read-only): `oneios-tool phone sim` / `oneios-tool phone sim esim` / `oneios-tool phone sim probe --binary <path-to-cellctl>`
- The first mobile-data session (not booted yet): in One UI enable a SIM or eSIM profile and Mobile data, turn Wi-Fi
  off, `oneios-tool phone conf set wifi-cell-if-no-wifi=1` (and `cell-iradio=1` for the IRadio lines), then switch.
  Proof lines in `xnuhost.log`: `net: the phone's IPv4 interfaces at the start: ... rmnet_dataN ...`, `wifi: One UI had
  no Wi-Fi connection and mobile data on rmnet_dataN: iOS gets the made-up network over it (wifi=cell;
  wifi-cell-if-no-wifi=1)`, `cell: SIMn ready, ... wifi=cell: over mobile data (rmnet_dataN, SIMn ...)`, `oneios-net: up:
  oneios0 192.168.77.1/24 -> rmnet_dataN`, and with `cell-iradio=1` `cell: iradio SIMn: ...` on the READY slot. Take
  the keys out again with `phone conf unset` if the session shows a fault.

## 10. Risks and rules

- **The way back to One UI.** Nothing here stops, restarts or reconfigures rild, imsd or the modem; no raw QMI. A
  future IRadio client calls only what `com.android.phone` itself calls, deactivates its own data calls at SIGTERM,
  and after a SIGKILL `com.android.phone`'s restart takes the HALs back (`setResponseFunctions` replaces ours [I]).
  `oneios-net.sh down` removes only its own rules (by selector) and must run at the return as today.
- **A modem crash.** On this SoC a modem subsystem restart is the kernel's and rild's to handle; it does not take
  Wi-Fi down here (WCN785x is a separate chip) [I]. A wrong IRadio call could still drop service until rild recovers.
- **SELinux** stays Enforcing, no policy change: root's lookups of the radio HALs work [F]; rild's callbacks into
  `ksu` [I: proven for the supplicant's]. If they are refused the IRadio client logs a line naming SELinux, as the
  supplicant client does.
- **The side keys rule** is untouched: nothing here reads input. No realtime thread, no `/sys/power`, no reboot.
- **Private data.** `dumpsys isub` and `telephony.registry` hold ICCIDs, IMSIs, numbers and cell identities: tools
  print counts and states only; no such dump goes into the repo or a log.
- **Doc to correct:** [hardware.md](hardware.md) 3 "Mobile data (rmnet) as the uplink: not with this design (no NAT);
  not planned" predates `wifi=cell` (which does exactly that through NAT); it should point here.

## Experimental native radio: Galaxy S24 Ultra and S25 Ultra (24A446 and 24B156)

The ASoftware backport is separate from the existing IRadio and `wifi=cell` paths. It adds a guest IOKit baseband driver, a host QMUX-to-QRTR adapter for CommCenter, raw IP for the corresponding Android rmnet data interfaces, SMS handling and Android call-audio routing. The native backend has bounded input, discards callbacks from retired sessions, and explicitly clears the call route on return. It does not change Android rmnet link flags, offloads, or sysctls. If the vendor stack has not already brought up the assigned link, the native data connection is not available. Other devices and default network behavior are unchanged.

This is a hardware-validation candidate, not a supported phone replacement. Takeover enables native cellular by default on a physically matched Galaxy S24 Ultra (SM-S928B / e3q / SM8650) or Galaxy S25 Ultra (SM-S938 / pa3q / SM8750) on Android 17, an exclusive takeover session, and an iPhone18,2 iOS 27.0.1 (24A446) or 27.2.1 (24B156) image with a freshly rebuilt matching baseband kernel. Older kernels, other devices, Hosted mode, and an explicit `wifi=cell` keep existing networking. Set `native-cellular=0` to disable the automatic path; `native-cellular=1` is a strict request that reports unmet prerequisites instead of falling back. Use a separate test Data store so the guest's temporary enabled Messages jobs and migration preference do not change a daily-use profile. Do not use it for emergency or otherwise critical calls. There is no support for in-guest eSIM management, SIM PIN changes, modem firmware operations, carrier profile edits, or diagnostics.

The S24 Ultra candidate shares the Qualcomm bridge; its rmnet data link mapping, Samsung call-audio route and live SMS/calls are not validated. 24B156 is a test candidate using the same hosted kernel archive and bridge. The Messages migration helper reads the build from SystemVersion.plist rather than hard-coding 24A446. The guest baseband ABI was traced on 24A446; the 24B156 CoreTelephony status-bar symbol audit above does not verify its baseband selectors, CommCenter registration or Messages banners. Test 24B156 on a fresh test Data store and report those separately from 24A446.

Validate with a known working ordinary SIM: compare registration and data after disabling Wi-Fi, send and receive a text (including the incoming banner), then use a consenting test handset for incoming and outgoing calls and check audio in both directions. Hang up, return to One UI, and repeat a data request and ordinary call there. Test a session restart and an early exit as separate cases. Record device and build, not SIM or phone identifiers. A green host test proves neither carrier compatibility nor voice/audio on a phone.

Reference: [ASoftware v0.1.8](https://github.com/alpersamur3/asoft-ios-android/releases/tag/v0.1.8) reports calls, SMS and mobile data on one rooted S25 Ultra; its report describes sound only as partial. The source brought over is the [asoft-hosted snapshot](https://github.com/alpersamur3/asoft-hosted/tree/f3af69576aff59c8b54058586c95236e7c290244). The private binary from their release is not used.

### What a 24B156 boot with native cellular showed (2026-12-10, reported)

Two separate things blocked the native radio on iOS 27.2.1 (24B156); neither is fixed here, and both are recorded so the next boot can be read against them.

1. **The guest's model string (fixed on 2026-12-10, not yet A/B booted).** With the default `camera-model=OneiOSAP` (`runtime/loader/src/machine.rs` `CAMERA_MODEL`, written to `/product unique-model`), `CommCenter` failed at startup: `stripLongPrefix: received string parameter with no suffix (non-numeric) characters` -> `TelephonyUtilParseHardwareModel: aborting` -> `No CommandDriver dylib was loaded` -> `unrecognized machine/model` -> `NoBBRadioModule`, and `AppleBaseband` was never opened. The pulled ioslog of that boot names the source: `Failed to set hardware model info based on hardware model string '<private>'` and `Treating device as unknown Telephony product due error determining hardware model info from MobileGestalt query`, right after `Node baseband found`. So the parsed string is a **MobileGestalt answer**, which on this guest is `/product unique-model` (the same value MobileGestalt's `HWModelDescriptionFor{Camera,Analytics,Audio,PowerPerf,AutomatedTesting}` return). `camera-model=V54AP` gets past `TelephonyUtilParseHardwareModel` (the status bar switches to "Searching..."), but `V54AP` is the iPhone18,2's own name: AVGestalt answers its webcam key and VirtualAudio never starts (no speaker, no haptics).
   The parser's rule, read from 24B156's `libTelephonyUtilDynamic` (`TelephonyUtilParseHardwareModel`, with `stripLongPrefix` inlined): the string is read **from the end**; every trailing non-digit goes into the suffix, then the digit run, then exactly one more character, which must be a letter; everything before that letter is dropped. At least one digit is required (`OneiOSAP` has none), the digit run must not start the string, the whole value must be ASCII and at most 31 characters, and the suffix decides the release type (`AP` = 2, `DEV` = 1, `SIM` = 3, `FPGA` = 4, `Mac` or anything else = 5). The default is therefore `ONEIOSV54AP`: CommCenter parses it to exactly what the working `V54AP` boot gave (`V`, 54, `AP`, 2), while the name the two gestalt tables look up is the upper-cased value less `AP`, `ONEIOSV54`, which is in neither of their 41 rows. All upper case, so `FigCaptureGetModelSpecificName`'s `uppercaseString` is a no-op and the folder hosted 0088 links (`CMCapture.framework/ONEIOSV54`) is the one CMCapture opens. It satisfies xnuhost's rule (3 to 15 letters and digits ending in `AP`) and 0088's size and alphabet rules. **This default is not A/B booted yet** and must not reach a tagged release before a phone boot compares `frame:`, `touch:` and `thermal:` lines and the camera and audio behaviour; until then a candidate can be tried without a release: `oneios-tool phone conf set camera-model=<NAME>` (the session config, outside the image). What a boot must show: the four `stripLongPrefix` / `TelephonyUtilParseHardwareModel` / `Failed to set hardware model info` / `Treating device as unknown Telephony product` lines gone, `Successfully set the hardware model info` in their place, and xnuhost's `camera: unique-model ONEIOSV54AP (camera-model=): CMCapture's tables through the kernel's link to V54, AVGestalt has no entry (VirtualAudio builds no webcam subport)`.
2. **`CommCenter` does not open `QMUX1` on 24B156.** The kernel logged `host state: link 0, stage 0` throughout, which means the guest never sent an accepted `OB_BB_OPEN` for `qmux1` or `qmux2`, or the host's pipe failed (`runtime/bridges/baseband/backend.rs`, `kernel/patches/oneios-hosted/baseband/OneiOSBaseband.cpp`). That boot's xnuhost log shows how far the guest side got: `control: bootstage property now 3`, `oneios-baseband-abi-v1: 14 operating interfaces published`, `data interfaces: pdp_ip0 .. pdp_ip9, 10 made`, and `locationd opens AppleBaseband (user client type 0)`; no `opens interface` line for any process, so `CommCenter` matched none of the fourteen. The guest ABI that would have to match (the matching dictionary, the selectors, `ABPInterfaceUnit`, `bootstage`) was traced on **24A446** and is marked as guessed in places; the 24B156 selectors are unverified, as this file and the v0.1.72 notes say. The lines that tell which step failed are in the kernel log: `oneios-baseband-abi-v1: N operating interfaces published` (the interfaces were published), `off: no matching host channel` / `off: a class ... exists already` / `off: the baseband classes did not register` (they were not), and `<proc> opens interface qmux1 (user client type N)` (CommCenter matched one).
   What the 24B156 cache says about the matching side (read 2026-12-10, `out/dsc-24B156`): `libIOABP.dylib` holds the strings `AppleBasebandPCIInterface`, `ABPInterfaceProtocol` and `AppleBasebandPCIControl`, and `IOABPClass::start_nl` builds its matching dictionary from the first of them; **`ABPInterfaceUnit` is not a C string anywhere in that cache**, so 24B156's libIOABP does not put it in the dictionary. Our driver publishes both properties and compares them in `AppleBasebandPCIInterface::matchPropertyTable`; `IOService::compareProperty` answers true for a key the caller's dictionary does not carry, so a 24B156 lookup without `ABPInterfaceUnit` still matches by protocol, and nothing in the driver blocks it. `IOUserClientClass` is not a string of libIOABP either, so it opens through `newUserClient` as on 24A446. The kernel's own `oneios-iokit` diagnostic logged no `match`, `property`, `path` or `open` from `CommCenter` in that boot, which fits the model failure: `CommCenter` fell back to `NoBBRadioModule` before it looked for an interface. So this item is expected to fall with item 1; what a boot with the parsed model must show is `CommCenter opens interface qmux1 (user client type N)` and then `host state: link 1, stage 3`.


### Read-only native eUICC discovery (Takeover)

With this runtime staged and iOS already running in exclusive Takeover on a supported S24/S25 Ultra, run
`oneios-tool phone sim profiles --slot 1` (or `--slot 2` to query that physical modem slot).
This sends only GSMA ES10c GetProfilesInfo through a private QMI UIM logical channel over QRTR and closes the channel
on success or error. It does not use Android Settings, show identifiers, select a line, provision, enable, or delete
anything. The runtime helper prints enabled/disabled/unknown counts only. An empty list is distinct from failure.
The query is deliberately not exposed to guest applications as raw SIM/APDU access. Native settings UI and profile
mutations are separate work. Host tests are not proof that the Samsung firmware accepts this query in Takeover.

References: [GSMA SGP.22](https://www.gsma.com/solutions-and-impact/technologies/esim/esim-specification/),
[libqmi UIM wire schema](https://github.com/linux-mobile-broadband/libqmi/blob/main/data/qmi-service-uim.json),
[lpac ES10c interoperability reference](https://github.com/estkme-group/lpac/blob/main/euicc/es10c.c).
