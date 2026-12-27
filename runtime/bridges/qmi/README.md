# qmi: the modem over QMI on QRTR

A client with no Android library (static): `qmi.h` (API), `qmi_core.c` (framing, QRTR name service, the AF_QIPCRTR
transport, the client), `qmi_msgs.c` (typed GET messages, the read-only allow-list), `../tools/qmictl.c` (the phone
tool), `../tests/test_qmi.c` (`make test`, 97 checks, ASan/UBSan, a fake QRTR endpoint on a socketpair), `qmi_sim.c` (ICCID, IMSI, MSISDN
from the SIM's files), `qmi_actions.c` (the action half), `sms_pdu.c` (GSM SMS PDUs, `../tests/test_sms.c`, 35 checks).

## Wire format
- QRTR: `socket(AF_QIPCRTR=42, SOCK_DGRAM)`; the name service is at node = this socket's node, port `0xfffffffe`.
  `NEW_LOOKUP` = cmd 10 (le32) + {service, 0, 0, 0}; the answer is `NEW_SERVER` = cmd 4 + {service, instance, node, port},
  one per server, ended by an all-zero entry. `instance & 0xff` is the service's major version, `instance >> 8` its instance.
- QMI service message over QRTR (no QMUX, no CTL): `type(1: 0 request, 2 response, 4 indication) txn(2) msg(2) length(2)`, then
  TLVs `id(1) length(2) value`. Result TLV 0x02 = {result u16, error u16}.
- Versions: QMI CTL does not exist over QRTR; the version of each service is the name service's entry (`qmictl lookup`).
  `Get Supported Messages` (0x1e) answers per service as a bitmask of message ids (byte i, bit j = id 8i+j; `qmictl raw nas 0x1e`).

## Sources
Message ids and TLVs: libqmi (freedesktop.org, gitlab `mobile-broadband/libqmi`) `data/qmi-service-{dms,nas,uim,wds,wms,voice}.json`,
main at commit `9d17bea94182f09a34ce5a87fdcf2fb979c26770` (2026-11-13). Not in libqmi and taken from Qualcomm's WMS interface by
memory: WMS Get SMSC Address 0x0034 (`qmi_wms_get_smsc`; the phone answered "device not ready" so its response layout is untested).
Note: the application state `READY` is 7 and the card index words are `card << 8 | application` (0xff: none).

## The modem's settings are put back (`modem_state.c`)
The guest writes the real modem's system selection preference (NAS 0x33) and operating mode (DMS 0x2e), and the modem may keep them
after the session (a report of a phone without mobile network back in Android until a reboot; that this is the cause is not proven).
`br_baseband_create` reads NAS 0x34 (both subscriptions) and DMS 0x2d before the guest runs; at the engine's stop (`br_bridge_stop`)
the proxies are halted, the modem is read again and what differs is written back, one field per Set with change duration permanent
(fields with no known Set TLV are only logged). Engine log lines start with `baseband: modem state:`; the last one of a stop is
`unchanged` or `N fields differ, M written back, K failed`. The proxy also logs every TLV of the guest's 0x33, 0x2a and 0x2e
requests (no other payload is logged). Not covered: an engine that is killed or crashes restores nothing, and the next start then
takes the changed values as its snapshot. Host tests only (`tests/test_qmux.c`); not run on a phone.

## qmictl
Subscription: every client of `status` and `watch` is bound to the subscription with a ready USIM (from UIM card status; `--sub N` forces
one) before its GETs. Bind Subscription ids, found on the modem by the lead: NAS 0x45, Voice 0x44, WMS 0x4c, PBM 0x1a (TLV 0x01 one byte,
1 = secondary), WDS 0xaf (libqmi; TLV 0x01 four bytes). DMS 0x59 answers error 0x3a (not "invalid command": that is 71; 0x3a is unnamed here): the DMS client has no bind,
so the SIM identifiers come from UIM Read Transparent / Read Record of the subscription's provisioning session (EF 2fe2 ICCID, EF 6f07
IMSI, EF 6f40 MSISDN; the path bytes are little-endian words, the other order is a fallback).
`lookup`, `status [--sub N]`, `raw SERVICE MSGID [HEX]` (refuses ids off `qmi_is_readonly` unless `--force-live`), `watch [SECONDS]`.
Identifiers (IMEI, IMSI, ICCID, phone number, SMSC, call numbers) are masked to their last 4 characters.

## Measured on the SM-S938B (One UI running, 2026-11-14)
- KernelSU root (`u:r:ksu:s0`, SELinux enforcing) may open and use AF_QIPCRTR sockets; the kernel has module `qrtr` (QIPCRTR in /proc/net/protocols).
- 156 name service entries, all node 0. The ones used: WDS 1 (port 102), DMS 2 (110), NAS 3 (89), WMS 5 (106), Voice 9 (87, version 2),
  CAT 10 (96, version 2), UIM 11 (98), PBM 12 (94), DSD 42 (109), DPM 47, DFS 48; all version 1 otherwise. Ports change per boot.
- A new client is bound to the PRIMARY subscription. The SIM that is in use is the secondary one: UIM Get Card Status says GW primary =
  none (0xffff), GW secondary = card 1, application 0 (USIM, ready). So NAS and DMS answered "not registered", "not provisioned",
  "SIM not initialized" for the primary. WDS `Bind Subscription` (0xaf, subscription 1) works and changes the profile list
  (index 7 "lte_internet" for the secondary). libsec-ril has `QMI_NAS_BIND_SUBSCRIPTION`, `QMI_DMS_`, `QMI_VOICE_`, `QMI_PBM_`, `QMI_DSD_`
  variants, but libqmi's JSON has no NAS/DMS/Voice bind and the NAS id is not 0xa2 (the modem's NAS supported-messages mask lacks 0xa0-0xa4):
  OPEN, the ids still have to be found (the QMI IDL tables of `libqmiservices.so`, or a QMI capture of rild).
- Both physical slots hold a card and are active (logical slots 1 and 2); card 1 (slot 2) has the ready USIM, ISIM and the eUICC applet.
- `watch`: registering a client for UIM events sends the current card status at once (indication 0x32), then 0x48 (slot status).

## Bound to the secondary subscription (live phone, One UI running, 2026-11-14)
- NAS: serving system still says registration 0 (it does not describe NR SA); system info: 5G available, others none (0); signal info: 5G
  rsrp about -111 dBm, snr 11 to 13 dB, rsrq -11 dB; home network 286-03 "TT Mobil"; Get Operator Name answers with no TLVs (empty strings).
- UIM files: ICCID ends 6037 (the same as UIM slot status for slot 2, so the decode and the subscription are right), IMSI 15 digits, MSISDN
  record 1 empty (the SIM stores no number).
- WMS: SMSC answers (`+90...`, layout "145" + length + digits, as decoded); List Messages needs TLV 0x11 (message tag) beside 0x01 (storage):
  tag 1 (MT not read) -> 0 messages in the SIM and in NV; tag 0 (MT read) -> error 0x2f; tags 2, 3 -> invalid argument; without the tag "missing argument".
- WDS (bound): profile list index 1 and 7 "lte_internet" for the secondary subscription (the unbound client saw 1 and 2 "lte_ims"). Get
  Current Settings answers "out of call": it describes the calls this client started. The settings mask is 0x0001ffff (libqmi's
  RequestedSettings bits 0-16); not yet checked against a call of our own.
- `watch --sub 1` for 20 s: UIM card status (0x32) and slot status (0x48) arrive at once on registering; NAS signal info indications (0x51) every few seconds.

## The action half (host tests only; never run on the phone)
`qmi_actions.c`, `sms_pdu.c`, and these `qmictl` verbs, which refuse to run while a process named `system_server` exists (`--force-live`
overrides; tested only for the refusal, on a PC with a fake process of that name):
- `sms send NUMBER TEXT`: the SMSC from WMS 0x34, `sms_encode_submit` (GSM 7-bit with the extension table; UCS-2 when a character is outside
  it, which includes the Turkish s/g/i with cedilla, breve and dot; concatenation by a UDH of 8-bit reference, 153 septets or 67 UTF-16 units a
  part, escape pairs and surrogate pairs kept whole), WMS Raw Send (0x20, TLV 0x01 = format 6 + length + PDU). Vectors: the "hellohello"
  SUBMIT of the SMS article, the 23.038 7-bit packing, and DELIVER decodes with a zone, alphanumeric sender, UCS-2, status report.
- `sms route`: WMS Set Routes (0x32) for classes 0-3 with action 2 (transfer only, to a client), storage none. This is global: it changes
  what rild receives (the measured routes today: class 2 store and notify on the SIM, the others transfer only).
- `sms listen`: registers for the Event Report (0x01 TLV 0x10), decodes TLV 0x11 (ack indicator, transaction, format, raw PDU with the SMSC
  address first) with `sms_decode_deliver`, reassembles concatenated parts, and when the ack indicator is 0 sends Send Ack (0x37: transaction,
  protocol 1 = 3GPP, success). Stored-message events (TLV 0x10) are listed, not fetched (Raw Read 0x22 would).
- `call dial | answer | end | dtmf | listen`: Voice Dial 0x20 (TLV 0x01 the number), Answer 0x22, End 0x21 (TLV 0x01 call id), Start/Stop
  Continuous DTMF 0x29/0x2a, the All Call Status indication 0x2e (call info TLV 0x01, numbers 0x10). No audio is routed here.
- `data start [PROFILE | APN] | stop HANDLE | status`: WDS Start Network 0x20 (TLV 0x31 profile index or 0x14 APN), Stop Network 0x21 (the packet
  data handle), Packet Service Status indication 0x22, Get Current Settings 0x2d (address, mask, gateway, DNS, MTU). `status` only reads.

## What makes the data path work on this phone (read only, 2026-11-14)
QMI WDS Start Network only brings the call up in the modem. The packet path to the AP is set up by other steps, and on this phone Samsung's
rild does them itself: `libsec-ril.so` contains `wda_set_data_format` (QMI WDA, service 26 on port 104: link layer protocol, QoS format,
uplink and downlink aggregation protocol, NDP signature, max datagrams and size, per endpoint: libqmi's WDA `Set Data Format` 0x0020),
`dpm_port_open` / `qmi_dpm_enabled` (QMI DPM, service 47 on port 97: `Open Port` 0x0020 lists the hardware data ports of the IPA/MHI
endpoints and the software ports to be opened), `rmnet_set_uplink_aggregation_params` and the RMNET ioctls (`RMNET_IOCTL_SET_OFFLOAD`,
`..._SET_XLAT_DEV_INFO`, `..._GET_SUPPORTED_QOS_MODES`). `libqmi.so` carries `qmi_wds_bind_mux_data_port` (WDS 0xa2: mux id and endpoint) and
`mux_id`. So a bridge that starts a call by itself needs, in this order: WDA Set Data Format on the endpoint, DPM Open Port, an rmnet link
(netlink, kind rmnet, on rmnet_ipa0, with the mux id), WDS Bind Mux Data Port, WDS Start Network, then the address from Get Current Settings
on the rmnet link. What is there now: `rmnet_data7@rmnet_ipa0` up, MTU 1500, 10.117.84.243/29, default via 10.117.84.244 in its own table
`rmnet_data7` (policy routing that netd made; in a session nobody does), and `rmnet_data8` (IPv6, MTU 1300) beside it; `rmnet_ipa0` MTU 9216;
processes `ipacm` (radio; IPA configuration, NAT, tethering offload), `qms` (root, the Qualcomm modem service: `/data/vendor/qms`), `vendor.dpmd`,
`imsd`. Devices: `/dev/ipa`, `/dev/rmnet_ctrl`, `/dev/wwan_ioctl`, `/dev/mhi_1107_00.01.00_pipe_*`, `/dev/smd*`. The mux id of rmnet_data7 is not
visible with the phone's `ip -d` (it does not decode the rmnet kind); the usual convention is rmnet_dataN = mux id N+1, not verified. Open:
whether an rmnet link can be created beside rild's (a second mux id) and whether the ipacm needs telling about it.

## IRadio (AIDL) work, kept as a fallback
Only the shared AIDL helpers exist (`wifi/aidl*`: i64, UTF-8 strings, `ab_find_service` with the lazy-service retry, 16 KiB parcels).
The V3 interface tables were read from `hardware/interfaces` radio/aidl/aidl_api/*/3 at commit
`1a56e38edc2f2f6189ef405ee1edce554e15cbc0` (android.googlesource.com, main 2025-03-26). Frozen hashes: config 1e3dcfff..., modem 8586a552...,
sim ea7be303..., network c45c1225..., data cd8913a3..., messaging 30b0bc0e..., voice 78fb79bc... (V3 `.hash` files). Every IRadio method is oneway;
the answers come on the Response callback object. Not checked against the phone's `getInterfaceHash`.

## Our own data call (session, 2026-11-14): `qmictl data up [IFACE] [--hold S]` - worked
Interface rmnet_data7 (ifindex 190). Mux id read by rtnetlink (RTM_GETLINK, IFLA_LINKINFO / IFLA_INFO_DATA / IFLA_RMNET_MUX_ID): **8**, i.e.
rmnet_dataN = mux N+1. Sequence on one WDS client (service 1, port 102), all per client:
1. Bind Subscription 0xaf, TLV 0x01 u32 = 1 (secondary; `open_service` does it)
2. Bind Mux Data Port 0xa2: TLV 0x10 = `04 00 00 00 01 00 00 00` (endpoint type 4 embedded, interface 1), TLV 0x11 = `08` -> success
3. Set IP Family 0x4d: TLV 0x01 = `04` -> success
4. Get Profile List 0x2a -> index 1 and 7 "lte_internet"; Start Network 0x20 with TLV 0x31 = `01` (profile index) -> handle, Packet Service Status indication 2 (connected)
5. Get Current Settings 0x2d, TLV 0x10 = 0x0001ffff -> APN "internet", IPv4 address/mask/gateway, DNS 195.175.39.60/.59, MTU 1500
6. netlink: link up with MTU, address/prefix, default route (RTNH_F_ONLINK, the gateway is not in the table's own routes) in table 3000+ifindex, rule
   `oif IFACE lookup table` priority 99. Releasing the client (process exit) drops the call; the tool undoes 6 (rule, route, address, link down)
   and sends Stop Network 0x21 first.
Result: `ping -c 3 -I rmnet_data7 1.1.1.1` 3/3, rtt 48-225 ms. (An earlier try without ONLINK failed with "Network unreachable" on the route.)

## SMS and voice on LTE (session, 2026-11-14)
On NR SA only, WMS Raw Send gave 0x2f and Voice Dial 0x5f. Two fixes: `sms`, `call` now bind to the SIM's subscription (they did not before), and
`qmictl nas mode set 0x1c` (NAS 0x33, TLV 0x11 mode mask, TLV 0x17 = 0: until power cycle) moved the modem to LTE in 2 s. On LTE: WMS 0x4a still
"device not ready", but Raw Send succeeded (message id 5) and Dial worked: call states seen (voice enum: 1 origination, 2 incoming, 3 conversation,
4 cc in progress, 5 alerting, 6 hold, 7 waiting, 8 disconnecting, 9 end) 4, 1, 5, 5, 3, then after our End 8 and 9. Restore: mask 0x5c, NR back in about 20 s.

## QMUX proxy for CommCenter (`qmux_proxy.c`, `../tests/test_qmux.c`, `../tools/qmuxctl.c`)
iOS's CommCenter speaks QMUX on byte channels `qmux1`/`qmux2` (`0x01 | u16 length | control flags (0x00 control point, 0x80 service) | service |
client id`, length counts everything after the marker; then the QMI SDU). `qmux_proxy` turns that into QRTR: no sockets of its own on the guest side
(`qmux_proxy_from_guest(bytes)` takes any split, `to_guest(frame)` gets whole frames). One proxy per channel; the config picks the subscription
(`bind_subscription`: 0/1, `QMUX_BIND_AUTO` = the ready USIM, `QMUX_BIND_OTHER`, `QMUX_BIND_NONE`), policy, fake services, log, hex trace.
- CTL (service 0) is answered by the proxy: Get Version Info 0x21 (CTL 1.5 + every modem service with the name service's version, minor 0, service ids
  above 255 skipped, + `fake_services`), Get Client ID 0x22 (lowest free id 1..254 per service, one QRTR socket per client; error 31 invalid
  service type when the modem lacks it, 5 client ids exhausted), Release 0x23 (7 invalid client id), Set Instance ID 0x20, Set Data Format 0x26
  (protocol echoed), Sync 0x27 (+ Sync indication), no-ops 0x24, 0x25, 0x28, 0x29, 0x2a, anything else result failure 0x5e. CTL flags: 0 request, 1 response, 2
  indication; services 0, 2, 4. Ids 0x20-0x23, 0x26, 0x27 are from libqmi's `qmi-service-ctl.json` (same commit as above). **From memory, not in libqmi:**
  0x24/0x25 (revoke / invalid client id), the power save ids 0x28-0x2a (taken from the task's brief), CTL version 1.5, the Set Instance ID link id answered
  (= the instance asked), the "no TLV" answer of Get Power Save Mode.
- Services: the SDU is forwarded unchanged (transaction id kept) on the client's socket; responses and indications come back wrapped with that
  service and client id. Pending requests are tracked; when the name service announces DEL_SERVER (cmd 5) they get result failure 3 (internal), the
  client ids stay, requests while it is gone fail at once with 3, and NEW_SERVER (cmd 4, any port) brings the client back (bind sent again).
- Bind: right after opening (and after an endpoint return) the proxy itself sends NAS 0x45, Voice 0x44, WMS 0x4c, PBM 0x1a (TLV 0x01 u8), WDS 0xaf (u32), with
  txn 0xfffe ahead of everything else on that socket; its response is swallowed. The guest's own binds are forwarded as any message.
- WMS Send Ack (0x37): Android's radio daemon is a WMS client too and acknowledges a new SMS itself at once, so the modem answers the guest's ack
  second with failure 0x54 (ack not sent). The proxy rewrites exactly that answer (WMS, msg 0x37, error 0x54) to success before it goes to the guest and
  logs it with the note `already acknowledged by the phone's radio daemon: answered as success`; without it CommCenter drops the message. Every other
  error of 0x37 is passed on unchanged.
- Policy (`qmux_rule`: service, message id range, optional "unless TLV value in mask", action allow/deny/fake/log); config rules first, then the
  built-in table, first match; no match = allow. Deny answers result 1 / error 0x5e (or the rule's); fake answers success + canned TLVs. Built-in table
  (ids from libqmi's dms/uim/nas/pdc JSON, reasons are ours), denied until the lead enables them:
  - DMS: 0x2e Set Operating Mode unless the mode is 0 (online) or 1 (low power); 0x27-0x2a UIM PIN protection/verify/unblock/change (through DMS);
    0x32/0x33 activate; 0x35/0x36 user lock; 0x38 write user data; 0x3a restore factory defaults; 0x3b validate SPC; 0x3e set firmware id; 0x41/0x42 CK;
    0x48 set firmware preference; 0x4a delete stored image; 0x4e set alt net config; 0x50 boot image download mode; 0x52 set SPC; 0x5000-0x5fff vendor.
    The brief's "0x0058-ish" is not in libqmi's DMS list, so it is not listed.
  - UIM (0x0b): 0x22/0x23 write transparent/record; 0x25-0x28 PIN protection/verify/unblock/change; 0x29 depersonalization; 0x30/0x31 power off/on;
    0x38 change provisioning session; 0x46 switch slot; 0x5d remote unlock. Logged but allowed: 0x3b Send APDU, 0x3f, 0x42 logical channels.
    Answered with success and not sent: 0x6e Map Provisioning Session To Slot (CommCenter at start and when a line is turned on or off in iOS's Settings).
  - NAS: 0x22 initiate network register, 0x23 attach/detach, 0x27 set preferred networks, 0x67 force network search (libqmi has no NAS "network reset": NAS 0x00
    Reset only resets the client, so it stays allowed). Logged: 0x2a, 0x33 (mode changes are global on this phone).
  - PDC (0x24): allowed 0x00 (client reset), 0x1e, 0x20 register, 0x22, 0x24, 0x28-0x2a (reads); every other id denied (set selected 0x23, delete 0x25, load 0x26,
    deactivate 0x2b ...). Activate 0x27 is not sent either, but answered with success and its indication (error 0, the request's token): it is CommCenter's
    "PDC refresh" after the file push below.
- Apple's BSP service (0xe2: baseband settings and the baseband's activation) exists in no modem but Apple's builds; the proxy answers it itself (`bsp_handle`,
  message and TLV layouts in its comment, read from iOS 27.0.1): it is in the CTL version list, its clients get ids without a socket, 0xb00c answers and sends the
  activation indication (activated; a slot whose card a subscription of the modem uses is "provisioned" and comes with the card's ICCID and IMSI, read over
  UIM when the proxy starts and sent as digits in reading order, which is where CommCenter takes the subscriber's own MCC and MNC from; any other slot is
  "unavailable"), 0xb001 a made-up chip id, 0xa000 takes
  the carrier bundle's baseband files segment by segment and drops them (0xa001 says "taken" after the last), 0xe00d (SetConfig) is acknowledged; every other
  id "not supported". Without it CommCenter keeps a registered line "emergency only"; with the file push refused it resets the baseband every 20 s.
- Apple's RFS service (0x2c: the baseband's file system kept on the application processor) is answered by the proxy as well (`rfs_handle`): in the CTL
  version list, client ids without a socket, 0x0800 (the "sync wanted" indication switch) acknowledged, 0x20 (sync now) answered with an error and
  TLV 0x11 = 0x1f, which ABM reads as "nothing to sync". Without it ABM's request is never sent, its 9 s "RFS sync watchdog" fires after every start
  and the baseband is reset.
- A card Android has turned off (One UI's "SIM off": the card present, its application only "detected", no provisioning session on it) is an
  empty slot to the guest (`uim_for_guest`): UIM's card status (0x2f: TLV 0x10, the extended 0x13, the hot swap bytes 0x11/0x14, the ICCID/ATR
  list 0x17), its indication (0x32: 0x10 and the extended 0x12), the slot status (0x47) and its indication (0x48: TLVs 0x10 and 0x11) are written
  again on the way to the guest. iOS took such a card for a line of its own, made it the primary and the data line, and no data connection came
  up on the other one ("kCellularPlan available: 0"). A card that waits for its PIN stays.
- The data link stays the phone's own (rmnet over IPA): WDA Set Data Format (0x20) and Set QMAP Settings (0x2b), which CommCenter sends for its
  baseband's PCIe endpoint, are answered with what was asked for and not sent (`wda_handle`); a WDS Bind Mux Data Port (0xa2) that names no
  endpoint goes to the modem with the phone's (embedded, interface 1) and its mux id moved into the range Android's calls use
  (`wds_bind_for_modem`: CommCenter's mux m, pdp_ip(m-1), is mux m + 7, rmnet_data(m+6)).
  - Everything else (WDS, WMS, Voice, PBM, the rest of DMS/UIM/NAS) is allowed. Not done: a policy *file* (only arrays), per-service-instance rules.
- Tracing: `log` gets one line per frame and decision (`qmux1 > NAS c1 req txn=0x0102 msg=0x004d len=0`, responses add the result and error), never TLV payloads;
  `trace_path` gets every QMUX frame in hex, mode 0600, payloads included.
- Robustness: bad marker, impossible length (< 5 or > 8208) = skip a byte and resynchronise; a marker with a plausible length waits for the rest (a bogus
  length under 8208 swallows up to that many bytes of the next frames); a frame with the service flag from the guest is dropped; malformed CTL/service frames are answered "malformed" (1).
- Tests: `make test` runs `build/host/test_qmux` (184 checks, ASan/UBSan/LeakSanitizer) against a fake QRTR modem thread. Tool: `qmuxctl selftest [--sub N]`
  (static; reads only: Get Version Info, Get Client ID x6, DMS mode + revision, NAS system + signal info, UIM card status, Release).
- Open: which channel is which subscription (qmux1 vs qmux2) is a config choice here, not verified against CommCenter; no data path (WDA/DPM/rmnet) is touched.
