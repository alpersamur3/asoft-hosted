// SPDX-License-Identifier: MIT
// qmictl: the phone's modem over QMI on QRTR, without xnuhost or a guest. Run as root (su). QMI is multi-client: the
// GET messages here do not disturb rild or One UI, and are safe beside both.
//   qmictl lookup                       the QRTR name service's table (service, version, instance, node, port)
//   qmictl status [--sub N]             binds this tool's clients (NAS, WDS, WMS, Voice, DMS) to subscription N (0 primary, 1 secondary; default: the one with a
//                                       ready USIM) and runs the GET messages of DMS, NAS, UIM, WDS, WMS and Voice, decoded. IMEI, IMSI, ICCID
//                                       and the phone number are masked to their last 4 characters. --sub N (0 primary,
//                                       1 secondary) binds this tool's WDS client to that subscription (its own client only).
//   qmictl raw SERVICE MSGID [HEX]      one request; HEX is the TLVs already encoded (id, 16-bit length, value ...).
//                                       Refused unless MSGID is on the built-in read-only list (qmi_is_readonly), or
//                                       --force-live is given. SERVICE is a name (dms nas uim wds wms voice ...) or a number.
//   qmictl watch [--sub N] [SECONDS]    registers this tool's own clients for NAS, WMS, Voice and UIM indications and
//                                       prints them (default 10 s). Registration is per client: rild is not affected.
// The action verbs change the modem (they are for a session, with Android's framework stopped); each refuses to run while a
// process named system_server exists, unless --force-live is given. Never run them beside One UI.
//   qmictl sms send NUMBER TEXT         SMS-SUBMIT (7-bit, UCS-2 or concatenated), sent with WMS Raw Send
//   qmictl sms route                    sets the WMS routes so that new messages are transferred to a client (and acked by it)
//   qmictl sms listen [SECONDS]         registers for WMS events, decodes incoming SMS-DELIVER, acks, reassembles
//   qmictl call dial NUMBER | answer ID | end ID | dtmf ID DIGITS | listen [SECONDS]
//   qmictl data start [PROFILE_INDEX | APN] | stop HANDLE | status     (status only reads)
//   qmictl nas mode get | mode set MASK [--permanent] | info | wait [SECONDS]   (set: guarded; duration 0 = until power cycle unless --permanent)
//   qmictl data up [IFACE] [--hold SECONDS]   a data call of our own on rmnet_dataN (default rmnet_data7), address/route/rule set by netlink, all undone on exit
// Each ends with "ok" or "failed".
#define _GNU_SOURCE
#include "../qmi/qmi.h"
#include "../qmi/sms_pdu.h"
#include "../qmi/netcfg.h"
#include <signal.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool force_live;
static int g_sub = -1;           // the subscription every client is bound to (-1: not yet chosen)
static bool sub_given;

static qmi_client *open_service(unsigned service, int *rc)
{
  qmi_transport *t = qmi_qrtr_open();
  if (!t) {
    *rc = -errno;
    printf("error: AF_QIPCRTR socket: %s%s\n", strerror(errno), errno == EACCES || errno == EPERM ? " (SELinux or not root?)" : "");
    return NULL;
  }
  qmi_client *c = qmi_client_open(t, service, 3000, rc);
  if (!c) { printf("error: %s: no client (%s)\n", qmi_service_name(service), strerror(-*rc)); return NULL; }
  if (g_sub >= 0 && service != QMI_SVC_UIM) {       // this client only: what rild and One UI see does not change
    uint16_t qerr = 0;
    int b = qmi_bind_subscription(c, g_sub, &qerr);
    if (b && b != -ENOSYS)
      printf("  (%s: bind to subscription %d: %s 0x%04x %s)\n", qmi_service_name(service), g_sub, b == -EREMOTEIO ? "refused" : strerror(-b), qerr, qmi_error_name(qerr));
  }
  return c;
}

static void fail(const char *what, int rc, uint16_t qerr)
{
  if (rc == -EREMOTEIO) printf("  %s: refused by the modem: %s (0x%04x)\n", what, qmi_error_name(qerr), qerr);
  else printf("  %s: %s\n", what, rc == -EPROTO ? "a response that does not decode" : strerror(-rc));
}
#define TRY(what, call) do { rc = (call); if (rc) fail(what, rc, qerr); } while (0)

static const char *yes(int v) { return v ? "yes" : "no"; }

static int cmd_lookup(void)
{
  qmi_transport *t = qmi_qrtr_open();
  if (!t) { printf("error: AF_QIPCRTR socket: %s\n", strerror(errno)); return 1; }
  qrtr_server s[256];
  int n = qrtr_lookup(t, 0, s, 256, 2000);
  uint32_t node = 0, port = 0;
  t->local(t, &node, &port);
  t->close(t);
  if (n < 0) { printf("error: lookup: %s\n", strerror(-n)); return 1; }
  printf("QRTR name service: %d entries (this socket: node %u port %u)\n  service name   version instance node port\n", n, node, port);
  for (int i = 0; i < n && i < 256; i++)
    printf("  %7u %-7s %5u %8u %4u %4u\n", s[i].service, qmi_service_name(s[i].service), s[i].version, s[i].instance, s[i].node, s[i].port);
  return 0;
}

static void masked(const char *label, const char *value) { char m[48]; qmi_mask(value, m, sizeof m); printf("  %s: %s\n", label, *value ? m : "(none)"); }

static void status_dms(void)
{
  int rc; uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_DMS, &rc);
  printf("DMS (device)\n");
  if (!c) return;
  qmi_dms_mode mode; char text[160]; qmi_dms_ids ids;
  TRY("operating mode", qmi_dms_get_operating_mode(c, &mode, &qerr));
  if (!rc) {
    static const char *const names[] = { "online", "low power", "factory test", "offline", "resetting", "shutting down", "persistent low power", "mode-only low power" };
    printf("  operating mode: %d (%s)\n", mode.mode, mode.mode >= 0 && mode.mode < 8 ? names[mode.mode] : "?");
  }
  TRY("revision", qmi_dms_get_revision(c, text, sizeof text, &qerr));
  if (!rc) printf("  revision: %s\n", text);
  TRY("ids", qmi_dms_get_ids(c, &ids, &qerr));
  if (!rc) { masked("IMEI", ids.imei); masked("IMEI SV", ids.imeisv); if (*ids.meid) masked("MEID", ids.meid); }
  TRY("MSISDN", qmi_dms_get_string(c, 0x24, text, sizeof text, &qerr));
  if (!rc) masked("phone number", text);
  TRY("ICCID", qmi_dms_get_string(c, 0x3c, text, sizeof text, &qerr));
  if (!rc) masked("ICCID", text);
  TRY("IMSI", qmi_dms_get_string(c, 0x43, text, sizeof text, &qerr));
  if (!rc) masked("IMSI", text);
  qmi_client_close(c);
}

static void status_nas(void)
{
  int rc; uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_NAS, &rc);
  printf("NAS (network)\n");
  if (!c) return;
  qmi_nas_serving s; qmi_nas_sysinfo si; qmi_nas_signal sg; qmi_nas_operator op; qmi_nas_home h;
  TRY("serving system", qmi_nas_get_serving_system(c, &s, &qerr));
  if (!rc) {
    printf("  serving: registration %d, CS attach %d, PS attach %d, network %d, interfaces", s.reg_state, s.cs_attach, s.ps_attach, s.selected_network);
    for (int i = 0; i < s.nifaces; i++) printf(" %d", s.ifaces[i]);
    printf("\n");
    if (s.have_plmn) printf("  current PLMN: %u-%02u \"%s\"\n", s.mcc, s.mnc, s.plmn_name);
    if (s.roaming >= 0) printf("  roaming indicator: %d\n", s.roaming);
    if (s.lac >= 0 || s.tac >= 0 || s.cid >= 0) printf("  LAC %d, TAC %d, cell id %lld\n", s.lac, s.tac, (long long)s.cid);
  }
  TRY("system info", qmi_nas_get_system_info(c, &si, &qerr));
  if (!rc) {
    printf("  system info (service status 0 none, 1 limited, 2 available):");
    if (si.gsm.have) printf(" GSM %d", si.gsm.status);
    if (si.wcdma.have) printf(" WCDMA %d", si.wcdma.status);
    if (si.lte.have) printf(" LTE %d", si.lte.status);
    if (si.nr5g.have) printf(" 5G %d", si.nr5g.status);
    if (si.lte_voice >= 0) printf(", LTE voice %s", yes(si.lte_voice));
    if (si.ims_voice >= 0) printf(", IMS voice %s", yes(si.ims_voice));
    printf("\n");
  }
  TRY("signal info", qmi_nas_get_signal_info(c, &sg, &qerr));
  if (!rc) {
    printf("  signal:");
    if (sg.have_gsm) printf(" GSM %d dBm", sg.gsm_rssi);
    if (sg.have_wcdma) printf(" WCDMA %d dBm", sg.wcdma_rssi);
    if (sg.have_lte) printf(" LTE rssi %d dBm rsrq %d dB rsrp %d dBm snr %.1f dB", sg.lte_rssi, sg.lte_rsrq, sg.lte_rsrp, sg.lte_snr / 10.0);
    if (sg.have_nr) printf(" 5G rsrp %d dBm snr %.1f dB", sg.nr_rsrp, sg.nr_snr / 10.0);
    if (sg.have_nr_rsrq) printf(" rsrq %d dB", sg.nr_rsrq);
    printf("\n");
  }
  TRY("operator name", qmi_nas_get_operator_name(c, &op, &qerr));
  if (!rc) printf("  operator: provider \"%s\", PLMN name \"%s\" / \"%s\", string \"%s\"\n", op.provider, op.name_long, op.name_short, op.plmn_string);
  TRY("home network", qmi_nas_get_home_network(c, &h, &qerr));
  if (!rc) printf("  home network: %u-%02u \"%s\"\n", h.mcc, h.mnc, h.name);
  qmi_client_close(c);
}

static void status_uim(void)
{
  int rc; uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_UIM, &rc);
  printf("UIM (SIM)\n");
  if (!c) return;
  qmi_uim_status s; qmi_uim_slots sl;
  TRY("card status", qmi_uim_get_card_status(c, &s, &qerr));
  if (!rc) {
    printf("  card status: %d card(s); GW primary = card %d app %d, GW secondary = card %d app %d\n", s.ncards, s.gw_primary_card, s.gw_primary_app,
           s.gw_secondary_card, s.gw_secondary_app);
    for (int i = 0; i < s.ncards; i++) {
      printf("  card %d: state %d (0 absent, 1 present, 2 error), PIN state %d, error %d\n", i, s.cards[i].card_state, s.cards[i].pin_state, s.cards[i].error);
      for (int a = 0; a < s.cards[i].napps; a++)
        printf("    app %d: type %d, state %d (7 ready), PIN1 state %d, retries %d/%d, AID %s\n", a, s.cards[i].apps[a].type, s.cards[i].apps[a].state,
               s.cards[i].apps[a].pin1_state, s.cards[i].apps[a].pin1_retries, s.cards[i].apps[a].puk1_retries, s.cards[i].apps[a].aid);
    }
  }
  if (g_sub >= 0) {                      // the SIM's own files of that subscription: DMS cannot be bound to one
    int session = g_sub ? 2 : 0;
    char text[48];
    uint8_t buf[64];
    size_t n;
    int sw;
    static const uint8_t mf_be[] = { 0x3f, 0x00 }, mf_le[] = { 0x00, 0x3f }, adf_be[] = { 0x3f, 0x00, 0x7f, 0xff }, adf_le[] = { 0x00, 0x3f, 0xff, 0x7f };
    // The path bytes are little-endian words in QMI (libqmi's qmicli); the other order is tried when the modem refuses the first.
    rc = qmi_uim_read_transparent(c, session, 0x2fe2, mf_le, 2, buf, sizeof buf, &n, &sw, &qerr);
    if (rc) rc = qmi_uim_read_transparent(c, session, 0x2fe2, mf_be, 2, buf, sizeof buf, &n, &sw, &qerr);
    if (rc) fail("EF ICCID", rc, qerr);
    else { qmi_sim_decode_iccid(buf, n, text, sizeof text); masked("ICCID (EF 2fe2)", text); }
    rc = qmi_uim_read_transparent(c, session, 0x6f07, adf_le, 4, buf, sizeof buf, &n, &sw, &qerr);
    if (rc) rc = qmi_uim_read_transparent(c, session, 0x6f07, adf_be, 4, buf, sizeof buf, &n, &sw, &qerr);
    if (rc) fail("EF IMSI", rc, qerr);
    else { qmi_sim_decode_imsi(buf, n, text, sizeof text); masked("IMSI (EF 6f07)", text); }
    rc = qmi_uim_read_record(c, session, 0x6f40, adf_le, 4, 1, buf, sizeof buf, &n, &sw, &qerr);
    if (rc) rc = qmi_uim_read_record(c, session, 0x6f40, adf_be, 4, 1, buf, sizeof buf, &n, &sw, &qerr);
    if (rc) fail("EF MSISDN", rc, qerr);
    else { qmi_sim_decode_msisdn(buf, n, text, sizeof text); masked("phone number (EF 6f40 record 1)", text); }
  }
  TRY("slot status", qmi_uim_get_slot_status(c, &sl, &qerr));
  if (!rc) {
    for (int i = 0; i < sl.nslots; i++) {
      char m[40];
      qmi_mask(sl.slots[i].iccid, m, sizeof m);
      printf("  physical slot %d: card state %d (1 absent, 2 present), slot state %d (1 active), logical slot %d, ICCID %s\n", i + 1, sl.slots[i].card_state, sl.slots[i].slot_state,
             sl.slots[i].logical, *sl.slots[i].iccid ? m : "(none)");
    }
  }
  qmi_client_close(c);
}

static void status_wds(int sub)
{
  int rc; uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_WDS, &rc);
  printf("WDS (data)\n");
  if (!c) return;
  if (sub >= 0) { TRY("bind subscription", qmi_wds_bind_subscription(c, sub, &qerr)); if (!rc) printf("  this client is bound to subscription %d\n", sub); }
  int st; qmi_wds_settings s; qmi_wds_profiles p;
  TRY("packet status", qmi_wds_get_packet_status(c, &st, &qerr));
  if (!rc) printf("  packet service: %d (1 disconnected, 2 connected, 3 suspended)\n", st);
  TRY("current settings", qmi_wds_get_current_settings(c, &s, &qerr));
  if (!rc) {
    printf("  settings: profile \"%s\", APN \"%s\", PDP type %d\n", s.profile, s.apn, s.pdp_type);
    if (s.have_ipv4) printf("  IPv4 %s, gateway %s, mask %s, DNS %s %s, MTU %u\n", s.ipv4, s.gateway, s.mask, s.dns1, s.dns2, s.mtu);
  }
  TRY("profile list", qmi_wds_get_profile_list(c, &p, &qerr));
  if (!rc) for (int i = 0; i < p.n; i++) printf("  profile type %d index %d \"%s\"\n", p.p[i].type, p.p[i].index, p.p[i].name);
  qmi_client_close(c);
}

static void status_wms(void)
{
  int rc; uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_WMS, &rc);
  printf("WMS (messaging)\n");
  if (!c) return;
  char smsc[48]; qmi_wms_routes r; qmi_wms_list l;
  TRY("SMSC address", qmi_wms_get_smsc(c, smsc, sizeof smsc, &qerr));
  if (!rc) masked("SMSC", smsc);
  TRY("routes", qmi_wms_get_routes(c, &r, &qerr));
  if (!rc) for (int i = 0; i < r.n; i++) printf("  route: type %d class %d storage %d action %d\n", r.r[i].type, r.r[i].cls, r.r[i].storage, r.r[i].action);
  for (int storage = 0; storage < 2; storage++) {
    for (int tag = 0; tag < 2; tag++) {
      TRY("list messages", qmi_wms_list_messages(c, storage, tag, &l, &qerr));
      if (!rc) printf("  stored %s messages in %s: %d\n", tag ? "unread" : "read", storage ? "NV" : "the SIM", l.n);
    }
  }
  qmi_client_close(c);
}

static void status_voice(void)
{
  int rc; uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_VOICE, &rc);
  printf("Voice\n");
  if (!c) return;
  qmi_voice_calls v;
  TRY("all call info", qmi_voice_get_all_call_info(c, &v, &qerr));
  if (!rc) {
    printf("  calls: %d\n", v.n);
    for (int i = 0; i < v.n; i++) {
      char m[56];
      qmi_mask(v.c[i].number, m, sizeof m);
      printf("  call %d: state %d, type %d, direction %d, number %s\n", v.c[i].id, v.c[i].state, v.c[i].type, v.c[i].direction, m);
    }
  }
  qmi_client_close(c);
}

// Without --sub: the subscription whose USIM is ready, from UIM card status (UIM has no bind: its answers are global).
static void choose_subscription(void)
{
  if (sub_given) return;
  int rc; uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_UIM, &rc);
  if (!c) return;
  qmi_uim_status s;
  rc = qmi_uim_get_card_status(c, &s, &qerr);
  qmi_client_close(c);
  if (!rc) g_sub = qmi_uim_ready_subscription(&s);
  printf("subscription with a ready USIM: %s\n", g_sub >= 0 ? (g_sub ? "1 (secondary)" : "0 (primary)") : "none found, clients stay on the default");
}

static int cmd_status(int argc, char **argv)
{
  (void)argc; (void)argv;
  cmd_lookup();
  choose_subscription();
  status_dms(); status_nas(); status_uim(); status_wds(-1); status_wms(); status_voice();
  return 0;
}

static unsigned service_by_name(const char *s)
{
  static const struct { const char *n; unsigned id; } names[] = { { "wds", 1 }, { "dms", 2 }, { "nas", 3 }, { "wms", 5 }, { "voice", 9 }, { "cat", 10 }, { "uim", 11 }, { "pbm", 12 } };
  for (unsigned i = 0; i < sizeof names / sizeof *names; i++) if (!strcasecmp(s, names[i].n)) return names[i].id;
  return (unsigned)strtoul(s, NULL, 0);
}

static void dump_tlvs(const qmi_msg *m, bool content)
{
  for (size_t i = 0; i + 3 <= m->length;) {
    size_t n = (size_t)(m->tlvs[i + 1] | m->tlvs[i + 2] << 8);
    if (n > m->length - i - 3) { printf("  (malformed TLV at %zu)\n", i); return; }
    printf("  TLV 0x%02x (%zu bytes)", m->tlvs[i], n);
    if (content) for (size_t k = 0; k < n && k < 48; k++) printf(" %02x", m->tlvs[i + 3 + k]);
    printf("\n");
    i += 3 + n;
  }
}

static int cmd_raw(int argc, char **argv)
{
  if (argc < 4) { printf("usage: qmictl raw SERVICE MSGID [HEX]\n"); return 1; }
  unsigned service = service_by_name(argv[2]);
  uint16_t msg = (uint16_t)strtoul(argv[3], NULL, 0);
  if (!qmi_is_readonly(service, msg) && !force_live) {
    printf("refused: %s message 0x%04x is not on the read-only list (a SET or ACTION message could change the live modem); --force-live overrides\n",
           qmi_service_name(service), msg);
    return 2;
  }
  qmi_buf req, rb;
  qmi_msg m;
  qmi_msg_begin(&req, QMI_REQUEST, 0, msg);
  const char *hex = argc > 4 ? argv[4] : "";
  size_t n = strlen(hex);
  if (n % 2) { printf("error: HEX has an odd number of digits\n"); return 1; }
  uint8_t tlvs[QMI_BUF];
  for (size_t i = 0; i < n / 2 && i < sizeof tlvs; i++) { unsigned v; if (sscanf(hex + 2 * i, "%2x", &v) != 1) { printf("error: bad HEX\n"); return 1; } tlvs[i] = (uint8_t)v; }
  for (size_t i = 0; i < n / 2; i++) { if (req.size >= sizeof req.data) return 1; req.data[req.size++] = tlvs[i]; }
  qmi_msg_end(&req);
  int rc;
  qmi_client *c = open_service(service, &rc);
  if (!c) return 1;
  rc = qmi_call(c, &req, &rb, &m, 5000);
  if (rc) { printf("error: %s\n", strerror(-rc)); qmi_client_close(c); return 1; }
  uint16_t result = 0, err = 0;
  bool has_result = qmi_result(&m, &result, &err);
  printf("response: %s 0x%04x, %zu bytes of TLVs; result %s%s%s\n", qmi_service_name(service), m.msg, m.length,
         has_result ? (result ? "failure " : "success") : "(none)", has_result && result ? qmi_error_name(err) : "", "");
  dump_tlvs(&m, true);
  qmi_client_close(c);
  return 0;
}

static void on_ind(void *ctx, unsigned service, const qmi_msg *m)
{
  (void)ctx;
  printf("indication: %s 0x%04x, %zu bytes\n", qmi_service_name(service), m->msg, m->length);
  dump_tlvs(m, service == QMI_SVC_NAS);                     // NAS: signal and registration values; the others: only which TLVs came
}

static int cmd_watch(int argc, char **argv)
{
  int seconds = argc > 2 ? atoi(argv[2]) : 10;
  static const unsigned services[] = { QMI_SVC_NAS, QMI_SVC_WMS, QMI_SVC_VOICE, QMI_SVC_UIM };
  choose_subscription();
  qmi_client *cl[4] = { 0 };
  struct pollfd fds[4];
  unsigned n = 0;
  for (unsigned i = 0; i < 4; i++) {
    int rc; uint16_t qerr = 0;
    qmi_client *c = open_service(services[i], &rc);
    if (!c) continue;
    qmi_client_on_indication(c, on_ind, NULL);
    rc = qmi_register_indications(c, &qerr);
    printf("registered for %s indications: %s\n", qmi_service_name(services[i]), rc ? "refused" : "ok");
    if (rc) fail("register", rc, qerr);
    cl[n] = c;
    fds[n] = (struct pollfd){ .fd = qmi_client_fd(c), .events = POLLIN };
    n++;
  }
  struct timespec t0;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  for (;;) {
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long left = seconds * 1000L - ((t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L);
    if (left <= 0 || !n) break;
    if (poll(fds, n, (int)left) <= 0) break;
    for (unsigned i = 0; i < n; i++) if (fds[i].revents & POLLIN) qmi_client_pump(cl[i], 0);
  }
  printf("watch: %d s\n", seconds);
  for (unsigned i = 0; i < n; i++) qmi_client_close(cl[i]);
  return n ? 0 : 1;
}


// ---- the action verbs ----
static bool system_server_running(void)
{
  DIR *d = opendir("/proc");
  if (!d) return false;
  bool found = false;
  struct dirent *e;
  while (!found && (e = readdir(d))) {
    if (!isdigit((unsigned char)e->d_name[0])) continue;
    char path[300], name[32] = "";
    snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
    FILE *f = fopen(path, "r");
    if (!f) continue;
    if (fgets(name, sizeof name, f)) name[strcspn(name, "\n")] = 0;
    fclose(f);
    found = !strcmp(name, "system_server");
  }
  closedir(d);
  return found;
}

// 0 when an action verb may run.
static int action_guard(void)
{
  if (force_live || !system_server_running()) return 0;
  printf("refused: system_server is running (One UI's framework is up): this verb changes the modem (and rild's) state and would cut the "
         "phone's calls, SMS or data. Run it in a session with the framework stopped; --force-live overrides\n");
  return 2;
}

static volatile int ack_failures;

static void print_sms(const uint8_t *raw, size_t n, sms_assembler *asm_, bool *report)
{
  sms_deliver d;
  char text[2048];
  if (sms_decode_deliver(raw, n, true, &d)) { printf("  (a PDU that does not decode, %zu bytes)\n", n); return; }
  if (d.status_report) { printf("  status report for message %u: status 0x%02x\n", d.mr, d.status); *report = true; return; }
  int r = sms_assembler_add(asm_, &d, text, sizeof text);
  char m[32];
  qmi_mask(d.sender, m, sizeof m);
  if (r == 1) printf("  SMS from %s at %04d-%02d-%02d %02d:%02d:%02d (%+d min): %s\n", m, d.year, d.month, d.day, d.hour, d.minute, d.second, d.tz_minutes, text);
  else if (r == 0) printf("  SMS part %u of %u from %s (ref %u): waiting for the rest\n", d.seq, d.total, m, d.ref);
}

struct sms_listen { qmi_client *c; sms_assembler as; };
static void on_wms_event(void *ctx, unsigned service, const qmi_msg *msg)
{
  struct sms_listen *l = ctx;
  qmi_wms_event e;
  (void)service;
  if (qmi_wms_decode_event(msg, &e)) return;
  if (e.stored) printf("event: message stored (storage %u, index %u)\n", e.storage, e.index);
  if (e.transfer) {
    bool report = false;
    printf("event: message transferred (%zu bytes, ack indicator %u)\n", e.raw_length, e.ack_indicator);
    print_sms(e.raw, e.raw_length, &l->as, &report);
    if (e.ack_indicator == 0) {                                      // the modem asks for an ack: the network gets its RP-ACK
      uint16_t qerr = 0;
      int rc = qmi_wms_send_ack(l->c, e.transaction, true, &qerr);
      printf("  ack %s\n", rc ? "failed" : "sent");
      if (rc) ack_failures++;
    }
  }
}

static int cmd_sms(int argc, char **argv)
{
  if (argc < 3) { printf("usage: qmictl sms send NUMBER TEXT | route | listen [SECONDS]\n"); return 1; }
  int g = action_guard();
  if (g) return g;
  int rc;
  uint16_t qerr = 0;
  choose_subscription();
  qmi_client *c = open_service(QMI_SVC_WMS, &rc);
  if (!c) return 1;
  int ret = 1;
  if (!strcmp(argv[2], "send") && argc >= 5) {
    char smsc[48] = "";
    sms_part parts[SMS_MAX_PARTS];
    bool ucs2;
    if (qmi_wms_get_smsc(c, smsc, sizeof smsc, &qerr)) smsc[0] = 0;       // none: the PDU says "default SMSC"
    int n = sms_encode_submit(smsc[0] ? smsc : NULL, argv[3], argv[4], (uint8_t)(time(NULL) & 0xff), parts, SMS_MAX_PARTS, &ucs2);
    if (n < 0) printf("error: cannot encode: %s\n", strerror(-n));
    else {
      printf("sending %d part(s), %s\n", n, ucs2 ? "UCS-2" : "GSM 7-bit");
      ret = 0;
      for (int i = 0; i < n; i++) {
        qmi_wms_sent sent;
        rc = qmi_wms_raw_send(c, parts[i].pdu, parts[i].length, &sent, &qerr);
        if (rc) { fail("raw send", rc, qerr); if (sent.have_cause) printf("  RP cause %u, TP cause %u\n", sent.rp_cause, sent.tp_cause); ret = 1; break; }
        printf("  part %d sent (message id %u)\n", i + 1, sent.message_id);
      }
    }
  } else if (!strcmp(argv[2], "route")) {
    static const qmi_wms_route routes[] = { { 0, 0, 0xff, 2 }, { 0, 1, 0xff, 2 }, { 0, 2, 0xff, 2 }, { 0, 3, 0xff, 2 } };
    rc = qmi_wms_set_routes(c, routes, 4, &qerr);
    if (rc) fail("set routes", rc, qerr); else printf("routes set: classes 0-3 are transferred to a client (transfer only), which acks\n");
    ret = rc ? 1 : 0;
  } else if (!strcmp(argv[2], "listen")) {
    struct sms_listen l = { .c = c };
    int seconds = argc > 3 ? atoi(argv[3]) : 30;
    sms_assembler_init(&l.as);
    qmi_client_on_indication(c, on_wms_event, &l);
    rc = qmi_register_indications(c, &qerr);
    if (rc) fail("register", rc, qerr);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
      clock_gettime(CLOCK_MONOTONIC, &t1);
      long left = seconds * 1000L - ((t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L);
      if (left <= 0) break;
      if (qmi_client_pump(c, (int)left) < 0) break;
    }
    sms_assembler_free(&l.as);
    ret = rc || ack_failures ? 1 : 0;
  } else printf("usage: qmictl sms send NUMBER TEXT | route | listen [SECONDS]\n");
  qmi_client_close(c);
  return ret;
}

static void on_voice_ind(void *ctx, unsigned service, const qmi_msg *msg)
{
  qmi_voice_calls v;
  (void)ctx; (void)service;
  if (qmi_voice_decode_calls(msg, &v)) return;
  printf("call status: %d call(s)\n", v.n);
  for (int i = 0; i < v.n; i++) {
    char m[56];
    qmi_mask(v.c[i].number, m, sizeof m);
    printf("  call %d: state %d (1 origination, 2 incoming, 3 conversation, 4 cc in progress, 5 alerting, 6 hold, 7 waiting, 8 disconnecting, 9 end, 10 setup), direction %d, number %s\n",
           v.c[i].id, v.c[i].state, v.c[i].direction, m);
  }
}

static int cmd_call(int argc, char **argv)
{
  if (argc < 3) { printf("usage: qmictl call dial NUMBER | answer ID | end ID | dtmf ID DIGITS | listen [SECONDS]\n"); return 1; }
  int g = action_guard();
  if (g) return g;
  int rc;
  uint16_t qerr = 0;
  choose_subscription();
  qmi_client *c = open_service(QMI_SVC_VOICE, &rc);
  if (!c) return 1;
  int ret = 1, id = 0;
  if (!strcmp(argv[2], "dial") && argc >= 4) {
    rc = qmi_voice_dial(c, argv[3], &id, &qerr);
    if (rc) fail("dial", rc, qerr); else printf("dialling: call id %d\n", id);
    ret = rc ? 1 : 0;
  } else if (!strcmp(argv[2], "answer") && argc >= 4) {
    rc = qmi_voice_answer(c, atoi(argv[3]), &qerr);
    if (rc) fail("answer", rc, qerr); else printf("answered\n");
    ret = rc ? 1 : 0;
  } else if (!strcmp(argv[2], "end") && argc >= 4) {
    rc = qmi_voice_end(c, atoi(argv[3]), &qerr);
    if (rc) fail("end", rc, qerr); else printf("ended\n");
    ret = rc ? 1 : 0;
  } else if (!strcmp(argv[2], "dtmf") && argc >= 5) {
    ret = 0;
    for (const char *p = argv[4]; *p && !ret; p++) {
      rc = qmi_voice_dtmf(c, atoi(argv[3]), *p, true, &qerr);
      if (!rc) { struct timespec t = { 0, 200000000 }; nanosleep(&t, NULL); rc = qmi_voice_dtmf(c, atoi(argv[3]), *p, false, &qerr); }
      if (rc) { fail("dtmf", rc, qerr); ret = 1; }
    }
  } else if (!strcmp(argv[2], "listen")) {
    int seconds = argc > 3 ? atoi(argv[3]) : 30;
    qmi_client_on_indication(c, on_voice_ind, NULL);
    rc = qmi_register_indications(c, &qerr);
    if (rc) fail("register", rc, qerr);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
      clock_gettime(CLOCK_MONOTONIC, &t1);
      long left = seconds * 1000L - ((t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L);
      if (left <= 0 || qmi_client_pump(c, (int)left) < 0) break;
    }
    ret = rc ? 1 : 0;
  } else printf("usage: qmictl call dial NUMBER | answer ID | end ID | dtmf ID DIGITS | listen [SECONDS]\n");
  qmi_client_close(c);
  return ret;
}

static void on_wds_ind(void *ctx, unsigned service, const qmi_msg *msg)
{
  qmi_wds_status_ind s;
  (void)ctx; (void)service;
  if (!qmi_wds_decode_status_ind(msg, &s))
    printf("packet service: %d (1 disconnected, 2 connected, 3 suspended)%s, end reason %u, IP family %d\n", s.status, s.reconfiguration ? ", reconfiguration" : "", s.end_reason, s.ip_family);
}

// ---- data up: our own data call on an rmnet link, held by this process ----
static volatile sig_atomic_t g_stop;
static void on_signal(int sig) { (void)sig; g_stop = 1; }

static int cmd_data_up(int argc, char **argv)
{
  const char *ifname = "rmnet_data7";
  int hold = 60;
  for (int i = 3; i < argc; i++) {
    if (!strcmp(argv[i], "--hold") && i + 1 < argc) hold = atoi(argv[++i]);
    else ifname = argv[i];
  }
  int g = action_guard();
  if (g) return g;
  int ifindex = nc_ifindex(ifname);
  if (ifindex < 0) { printf("error: no interface %s\n", ifname); return 1; }
  int mux = nc_mux_id(ifname);
  printf("%s: ifindex %d, rmnet mux id from netlink: %d\n", ifname, ifindex, mux);
  if (mux < 0) {                                         // the convention rmnet_dataN = mux N + 1
    mux = atoi(ifname + strlen("rmnet_data")) + 1;
    printf("  (not readable: assuming mux id %d)\n", mux);
  }
  choose_subscription();
  int rc;
  uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_WDS, &rc);      // bound to the subscription by open_service
  if (!c) return 1;
  qmi_client_on_indication(c, on_wds_ind, NULL);
  int ret = 1, table = 3000 + ifindex, prio = 99;
  bool have_call = false, link_up = false, have_addr = false, have_route = false, have_rule = false;
  uint32_t handle = 0, addr = 0, gw = 0;
  int prefix = 30;
  qmi_wds_started st;
  qmi_wds_settings s;
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  rc = qmi_wds_bind_mux_data_port(c, 4, 1, mux, &qerr);
  printf("bind mux data port (endpoint type 4, interface 1, mux %d): %s\n", mux, rc ? "failed" : "ok");
  if (rc) { fail("bind mux data port", rc, qerr); goto done; }
  rc = qmi_wds_set_ip_family(c, 4, &qerr);
  printf("set IP family 4: %s\n", rc ? "failed" : "ok");
  if (rc) fail("set IP family", rc, qerr);
  // Profile of the subscription: the first "internet" one (7 for subscription 1), else the APN.
  qmi_wds_profiles pl;
  int profile = 0;
  if (!qmi_wds_get_profile_list(c, &pl, &qerr))
    for (int i = 0; i < pl.n && !profile; i++) if (pl.p[i].type == 0 && strstr(pl.p[i].name, "internet")) profile = pl.p[i].index;
  printf("profile list: %d entries; using profile index %d\n", pl.n, profile);
  rc = qmi_wds_start_network(c, profile, NULL, 0, &st, &qerr);
  if (rc && profile) {
    fail("start network (profile)", rc, qerr);
    if (st.have_reason) printf("  end reason %u, verbose type %u reason %d\n", st.end_reason, st.verbose_type, st.verbose_reason);
    rc = qmi_wds_start_network(c, 0, "internet", 0, &st, &qerr);
  }
  if (rc) {
    fail("start network", rc, qerr);
    if (st.have_reason) printf("  end reason %u, verbose type %u reason %d\n", st.end_reason, st.verbose_type, st.verbose_reason);
    goto done;
  }
  handle = st.handle;
  have_call = true;
  printf("network started: handle 0x%08x\n", handle);
  rc = qmi_wds_get_current_settings(c, &s, &qerr);
  if (rc) { fail("current settings", rc, qerr); goto done; }
  printf("settings: APN \"%s\" profile \"%s\" pdp %d IPv4 %s mask %s gateway %s DNS %s %s MTU %u\n", s.apn, s.profile, s.pdp_type, s.ipv4, s.mask, s.gateway, s.dns1, s.dns2, s.mtu);
  if (!s.have_ipv4) goto done;
  unsigned a[4], m4[4], gws[4];
  if (sscanf(s.ipv4, "%u.%u.%u.%u", &a[0], &a[1], &a[2], &a[3]) == 4) addr = a[0] << 24 | a[1] << 16 | a[2] << 8 | a[3];
  if (sscanf(s.gateway, "%u.%u.%u.%u", &gws[0], &gws[1], &gws[2], &gws[3]) == 4) gw = gws[0] << 24 | gws[1] << 16 | gws[2] << 8 | gws[3];
  if (sscanf(s.mask, "%u.%u.%u.%u", &m4[0], &m4[1], &m4[2], &m4[3]) == 4) {
    uint32_t mk = m4[0] << 24 | m4[1] << 16 | m4[2] << 8 | m4[3];
    prefix = 0;
    while (mk & 0x80000000u) { prefix++; mk <<= 1; }
  }
  rc = nc_link_set(ifindex, 1, s.mtu ? (int)s.mtu : 0);
  printf("link up, MTU %u: %s\n", s.mtu, rc ? strerror(-rc) : "ok");
  if (rc) goto done;
  link_up = true;
  rc = nc_addr4(ifindex, 1, addr, prefix);
  printf("address %s/%d: %s\n", s.ipv4, prefix, rc ? strerror(-rc) : "ok");
  if (rc) goto done;
  have_addr = true;
  rc = nc_route4_default(ifindex, 1, gw, table);
  printf("default route via %s in table %d: %s\n", s.gateway, table, rc ? strerror(-rc) : "ok");
  if (rc) goto done;
  have_route = true;
  rc = nc_rule_oif(ifname, 1, table, prio);
  printf("rule: oif %s lookup %d priority %d: %s\n", ifname, table, prio, rc ? strerror(-rc) : "ok");
  if (rc) goto done;
  have_rule = true;
  printf("UP for %d s: from another shell, ping -c 3 -I %s 1.1.1.1\n", hold, ifname);
  ret = 0;
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  while (!g_stop) {
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long left = hold * 1000L - ((t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L);
    if (left <= 0) break;
    if (qmi_client_pump(c, left > 500 ? 500 : (int)left) < 0) break;
  }
done:
  if (have_rule) printf("remove rule: %s\n", (rc = nc_rule_oif(ifname, 0, table, prio)) ? strerror(-rc) : "ok");
  if (have_route) printf("remove route: %s\n", (rc = nc_route4_default(ifindex, 0, gw, table)) ? strerror(-rc) : "ok");
  if (have_addr) printf("remove address: %s\n", (rc = nc_addr4(ifindex, 0, addr, prefix)) ? strerror(-rc) : "ok");
  if (link_up) printf("link down: %s\n", (rc = nc_link_set(ifindex, 0, 0)) ? strerror(-rc) : "ok");
  if (have_call) {
    rc = qmi_wds_stop_network(c, handle, &qerr);
    if (rc) fail("stop network", rc, qerr); else printf("network stopped\n");
  }
  qmi_client_close(c);
  return ret;
}

static int cmd_data(int argc, char **argv)
{
  if (argc < 3) { printf("usage: qmictl data start [PROFILE_INDEX | APN] | stop HANDLE | status\n"); return 1; }
  if (!strcmp(argv[2], "up")) return cmd_data_up(argc, argv);
  bool status = !strcmp(argv[2], "status");
  int g = status ? 0 : action_guard();
  if (g) return g;
  int rc;
  uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_WDS, &rc);
  if (!c) return 1;
  int ret = 1;
  qmi_client_on_indication(c, on_wds_ind, NULL);
  if (status) {
    int st;
    qmi_wds_settings s;
    TRY("packet status", qmi_wds_get_packet_status(c, &st, &qerr));
    if (!rc) printf("packet service: %d (1 disconnected, 2 connected, 3 suspended)\n", st);
    TRY("current settings", qmi_wds_get_current_settings(c, &s, &qerr));
    if (!rc && s.have_ipv4) printf("IPv4 %s/%s gateway %s DNS %s %s MTU %u APN \"%s\"\n", s.ipv4, s.mask, s.gateway, s.dns1, s.dns2, s.mtu, s.apn);
    ret = 0;
  } else if (!strcmp(argv[2], "start")) {
    qmi_wds_started st;
    int profile = 0;
    const char *apn = NULL;
    if (argc > 3) { if (isdigit((unsigned char)argv[3][0])) profile = atoi(argv[3]); else apn = argv[3]; }
    rc = qmi_wds_start_network(c, profile, apn, 0, &st, &qerr);
    if (rc) {
      fail("start network", rc, qerr);
      if (st.have_reason) printf("  call end reason %u (verbose type %u, reason %d)\n", st.end_reason, st.verbose_type, st.verbose_reason);
    } else {
      printf("network started: packet data handle 0x%08x\n", st.handle);
      qmi_wds_settings s;
      rc = qmi_wds_get_current_settings(c, &s, &qerr);
      if (rc) fail("current settings", rc, qerr);
      else printf("IPv4 %s/%s gateway %s DNS %s %s MTU %u APN \"%s\"\n", s.ipv4, s.mask, s.gateway, s.dns1, s.dns2, s.mtu, s.apn);
      printf("(the call stays up while this client's socket is open: this tool exits and the modem ends it; the data path itself, rmnet and WDA, is not set up here)\n");
      ret = 0;
    }
  } else if (!strcmp(argv[2], "stop") && argc >= 4) {
    rc = qmi_wds_stop_network(c, (uint32_t)strtoul(argv[3], NULL, 0), &qerr);
    if (rc) fail("stop network", rc, qerr); else printf("network stopped\n");
    ret = rc ? 1 : 0;
  } else printf("usage: qmictl data start [PROFILE_INDEX | APN] | stop HANDLE | status\n");
  qmi_client_close(c);
  return ret;
}

// ---- nas mode / info / wait ----
static void print_rats(const qmi_nas_sysinfo *si)
{
  printf("system info: GSM %d WCDMA %d LTE %d 5G %d (service status 0 none, 1 limited, 2 available)", si->gsm.have ? si->gsm.status : -1,
         si->wcdma.have ? si->wcdma.status : -1, si->lte.have ? si->lte.status : -1, si->nr5g.have ? si->nr5g.status : -1);
}

static int cmd_nas(int argc, char **argv)
{
  if (argc < 3) { printf("usage: qmictl nas mode get | mode set MASK [--permanent] | info | wait [SECONDS]\n"); return 1; }
  bool is_set = argc >= 4 && !strcmp(argv[2], "mode") && !strcmp(argv[3], "set");
  if (is_set) { int g = action_guard(); if (g) return g; }
  choose_subscription();
  int rc;
  uint16_t qerr = 0;
  qmi_client *c = open_service(QMI_SVC_NAS, &rc);
  if (!c) return 1;
  int ret = 1;
  if (!strcmp(argv[2], "mode") && argc >= 4 && !strcmp(argv[3], "get")) {
    qmi_nas_ssp s;
    rc = qmi_nas_get_ssp(c, &s, &qerr);
    if (rc) fail("get system selection preference", rc, qerr);
    else {
      if (s.have_mode) printf("mode preference: 0x%04x%s%s%s%s\n", s.mode, s.mode & 4 ? " GSM" : "", s.mode & 8 ? " UMTS" : "", s.mode & 16 ? " LTE" : "", s.mode & 0x40 ? " 5GNR" : "");
      qmi_msg tmp = { .tlvs = s.raw, .length = s.raw_length };
      for (size_t i = 0; i + 3 <= tmp.length;) {
        size_t n = (size_t)(tmp.tlvs[i + 1] | tmp.tlvs[i + 2] << 8);
        if (n > tmp.length - i - 3) break;
        if (tmp.tlvs[i] != 0x11) { printf("TLV 0x%02x (%zu bytes)", tmp.tlvs[i], n); for (size_t k = 0; k < n && k < 24; k++) printf(" %02x", tmp.tlvs[i + 3 + k]); printf("\n"); }
        i += 3 + n;
      }
      ret = 0;
    }
  } else if (is_set && argc >= 5) {
    unsigned mask = (unsigned)strtoul(argv[4], NULL, 0);
    bool perm = argc >= 6 && !strcmp(argv[5], "--permanent");
    rc = qmi_nas_set_mode(c, mask, perm, &qerr);
    if (rc) fail("set system selection preference", rc, qerr); else printf("mode preference set to 0x%04x (%s)\n", mask, perm ? "permanent" : "until power cycle");
    ret = rc ? 1 : 0;
  } else if (!strcmp(argv[2], "info")) {
    qmi_nas_sysinfo si; qmi_nas_signal sg;
    TRY("system info", qmi_nas_get_system_info(c, &si, &qerr));
    if (!rc) { print_rats(&si); printf("\n"); }
    TRY("signal info", qmi_nas_get_signal_info(c, &sg, &qerr));
    if (!rc) printf("signal: LTE %s rsrp %d, 5G %s rsrp %d\n", sg.have_lte ? "yes" : "no", sg.lte_rsrp, sg.have_nr ? "yes" : "no", sg.nr_rsrp);
    ret = 0;
  } else if (!strcmp(argv[2], "wait")) {                 // until LTE, UMTS or GSM is available; or 5G with "wait5g"
    int seconds = argc > 3 ? atoi(argv[3]) : 60;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
      qmi_nas_sysinfo si;
      rc = qmi_nas_get_system_info(c, &si, &qerr);
      clock_gettime(CLOCK_MONOTONIC, &t1);
      double el = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
      if (!rc) {
        printf("[%4.1f s] ", el);
        print_rats(&si);
        printf("\n");
        if ((si.lte.have && si.lte.status == 2) || (si.wcdma.have && si.wcdma.status == 2) || (si.gsm.have && si.gsm.status == 2)) { ret = 0; break; }
      } else fail("system info", rc, qerr);
      if (el >= seconds) break;
      struct timespec nap = { 2, 0 };
      nanosleep(&nap, NULL);
    }
  } else printf("usage: qmictl nas mode get | mode set MASK [--permanent] | info | wait [SECONDS]\n");
  qmi_client_close(c);
  return ret;
}

int main(int argc, char **argv)
{
  int args = 0;
  char *keep[16];
  for (int i = 0; i < argc && args < 16; i++) {
    if (!strcmp(argv[i], "--force-live")) force_live = true;
    else if (!strcmp(argv[i], "--sub") && i + 1 < argc) { g_sub = atoi(argv[++i]); sub_given = true; }
    else keep[args++] = argv[i];
  }
  argc = args;
  argv = keep;
  int rc = 1;
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc < 2) printf("usage: qmictl lookup | status [--sub N] | raw SERVICE MSGID [HEX] | watch [--sub N] [SECONDS] | sms ... | call ... | data ...\n");
  else if (!strcmp(argv[1], "lookup")) rc = cmd_lookup();
  else if (!strcmp(argv[1], "status")) rc = cmd_status(argc, argv);
  else if (!strcmp(argv[1], "raw")) rc = cmd_raw(argc, argv);
  else if (!strcmp(argv[1], "watch")) rc = cmd_watch(argc, argv);
  else if (!strcmp(argv[1], "sms")) rc = cmd_sms(argc, argv);
  else if (!strcmp(argv[1], "call")) rc = cmd_call(argc, argv);
  else if (!strcmp(argv[1], "data")) rc = cmd_data(argc, argv);
  else if (!strcmp(argv[1], "nas")) rc = cmd_nas(argc, argv);
  else printf("unknown command %s\n", argv[1]);
  printf("%s\n", rc ? "failed" : "ok");
  return rc;
}
