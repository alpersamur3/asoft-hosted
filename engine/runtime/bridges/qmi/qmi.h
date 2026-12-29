// SPDX-License-Identifier: MIT
// A QMI client over QRTR with no Android library (xnuhost is a static binary): the phone's modem answers the standard
// Qualcomm QMI services to root on AF_QIPCRTR sockets. Layers:
//   framing   a QMI service message over QRTR: no QMUX header, just type(1) transaction(2) message(2) length(2) and TLVs
//             (id(1) length(2) value). Pure.
//   QRTR      the name service's control packets (NEW_LOOKUP out, NEW_SERVER in: the service table, as Linux's
//             net/qrtr and qrtr-lookup do), over a transport (the real AF_QIPCRTR socket, or a test's fake endpoint).
//   client    one socket per service client (as libqmi's clients: its own port, so indications reach only it): a
//             request waits for the response with its transaction id, with a timeout; indications that come meanwhile,
//             or in qmi_client_pump, go to the callback.
//   messages  typed decoders for the first GET messages (qmi_msgs.c), and the read-only allow-list.
// QMI CTL does not exist over QRTR: the service versions come from the name service's entries (instance & 0xff).
// Message ids and TLVs are from libqmi's data/qmi-service-*.json (README.md of this folder names the commit).
#ifndef ASOFT_BRIDGES_QMI_H
#define ASOFT_BRIDGES_QMI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ---- framing (pure) ----
enum { QMI_REQUEST = 0, QMI_RESPONSE = 2, QMI_INDICATION = 4 };
#define QMI_HEADER 7u
#define QMI_BUF 8192u

typedef struct { uint8_t data[QMI_BUF]; size_t size; bool overflow; } qmi_buf;

void qmi_msg_begin(qmi_buf *b, uint8_t type, uint16_t txn, uint16_t msg);
void qmi_tlv(qmi_buf *b, uint8_t id, const void *value, size_t length);
void qmi_tlv_u8(qmi_buf *b, uint8_t id, uint8_t v);
void qmi_tlv_u16(qmi_buf *b, uint8_t id, uint16_t v);
void qmi_tlv_u32(qmi_buf *b, uint8_t id, uint32_t v);
void qmi_msg_end(qmi_buf *b);                          // writes the length; the caller checks overflow

typedef struct { uint8_t type; uint16_t txn, msg; const uint8_t *tlvs; size_t length; } qmi_msg;
// false when shorter than its header or its length says more than there is.
bool qmi_parse(const void *data, size_t size, qmi_msg *m);
// The value of TLV id (NULL when absent or the TLVs are malformed); *length its size.
const uint8_t *qmi_find(const qmi_msg *m, uint8_t id, size_t *length);
// The standard result TLV (0x02): true when present. *result 0 success, 1 failure; *error the QMI error code.
bool qmi_result(const qmi_msg *m, uint16_t *result, uint16_t *error);
const char *qmi_error_name(uint16_t error);

// A cursor over a TLV's value.
typedef struct { const uint8_t *p; size_t n; bool bad; } qmi_rd;
void     qmi_rd_init(qmi_rd *r, const uint8_t *p, size_t n);
uint8_t  qmi_rd_u8(qmi_rd *r);
uint16_t qmi_rd_u16(qmi_rd *r);
uint32_t qmi_rd_u32(qmi_rd *r);
const uint8_t *qmi_rd_bytes(qmi_rd *r, size_t n);
// A string: the rest of the value, or, when its first byte is the rest's length, that many bytes (the length prefix
// some services' strings carry). Printable ASCII only ('?' else), cut to size - 1.
void     qmi_rd_string(qmi_rd *r, char *out, size_t size);

// ---- QRTR ----
#define QRTR_PORT_CTRL 0xfffffffeu
typedef struct qmi_transport qmi_transport;
struct qmi_transport {
  int  (*send)(qmi_transport *t, uint32_t node, uint32_t port, const void *data, size_t length);
  // The length of what came (from *node, *port), -ETIMEDOUT after timeout_ms, or -errno.
  int  (*recv)(qmi_transport *t, void *buf, size_t capacity, uint32_t *node, uint32_t *port, int timeout_ms);
  int  (*local)(qmi_transport *t, uint32_t *node, uint32_t *port);
  int  (*fd)(qmi_transport *t);
  void (*close)(qmi_transport *t);
};
// An AF_QIPCRTR datagram socket; NULL with errno (EAFNOSUPPORT: no QRTR in this kernel, EACCES: SELinux).
qmi_transport *qmi_qrtr_open(void);

typedef struct { uint32_t service, version, instance, node, port; } qrtr_server;
size_t qrtr_lookup_packet(uint8_t out[20], uint32_t service);                 // NEW_LOOKUP; service 0: all
// A NEW_SERVER control packet: 1 with *s (all zero: the end of the list), 0 when it is another packet.
int    qrtr_parse_server(const void *data, size_t size, qrtr_server *s);
// The name service's table (service 0: all of it): the number of entries, or -errno.
int    qrtr_lookup(qmi_transport *t, uint32_t service, qrtr_server *out, unsigned max, int timeout_ms);

// ---- client ----
typedef struct qmi_client qmi_client;
typedef void (*qmi_ind_fn)(void *ctx, unsigned service, const qmi_msg *m);
// Looks up service (waits up to wait_ms for the name service to list it), takes the first server (node 0 first) and
// the transport (closed with the client, also when this fails). NULL with *err = -errno (-ENOENT: not listed).
qmi_client *qmi_client_open(qmi_transport *t, unsigned service, unsigned wait_ms, int *err);
void        qmi_client_close(qmi_client *c);
void        qmi_client_on_indication(qmi_client *c, qmi_ind_fn fn, void *ctx);
unsigned    qmi_client_service(const qmi_client *c);
const qrtr_server *qmi_client_server(const qmi_client *c);
int         qmi_client_fd(const qmi_client *c);
// Sends the request in req (built with qmi_msg_begin ... qmi_msg_end; its transaction id is set here) and waits for
// the response: 0 with *resp parsed in rbuf (valid while rbuf is); -ETIMEDOUT; -errno. The QMI result is not looked at.
int         qmi_call(qmi_client *c, qmi_buf *req, qmi_buf *rbuf, qmi_msg *resp, int timeout_ms);
// qmi_call, and the result TLV checked: -EREMOTEIO with *qmi_err the QMI error when the modem refused.
int         qmi_call_ok(qmi_client *c, qmi_buf *req, qmi_buf *rbuf, qmi_msg *resp, int timeout_ms, uint16_t *qmi_err);
// Waits up to timeout_ms for one packet; an indication goes to the callback (returns 1), anything else is dropped (2);
// 0 on timeout, -errno.
int         qmi_client_pump(qmi_client *c, int timeout_ms);

// ---- services and typed GET messages (qmi_msgs.c) ----
enum { QMI_SVC_WDS = 1, QMI_SVC_DMS = 2, QMI_SVC_NAS = 3, QMI_SVC_WMS = 5, QMI_SVC_VOICE = 9, QMI_SVC_CAT = 10, QMI_SVC_UIM = 11, QMI_SVC_PBM = 12 };
const char *qmi_service_name(unsigned service);
// The message ids a `qmictl raw` may send without --force-live: reads, and the registrations that are per client.
bool qmi_is_readonly(unsigned service, uint16_t msg);

// Masks a digit string to its last four characters ("***1234"); short strings are all masked.
void qmi_mask(const char *in, char *out, size_t size);

// Each returns 0, -EREMOTEIO (*qmi_err), -EPROTO (a response that does not decode), -ETIMEDOUT, -errno.
typedef struct { int mode; } qmi_dms_mode;   // 0 online, 1 low power, 2 factory test, 3 offline, 4 resetting, 5 shutting down, 6 persistent low power, 7 mode-only low power
int qmi_dms_get_operating_mode(qmi_client *c, qmi_dms_mode *out, uint16_t *qmi_err);
int qmi_dms_get_revision(qmi_client *c, char *out, size_t size, uint16_t *qmi_err);
typedef struct { char imei[24], imeisv[8], meid[24], esn[16]; } qmi_dms_ids;
int qmi_dms_get_ids(qmi_client *c, qmi_dms_ids *out, uint16_t *qmi_err);
int qmi_dms_get_string(qmi_client *c, uint16_t msg, char *out, size_t size, uint16_t *qmi_err);   // MSISDN 0x24, ICCID 0x3c, IMSI 0x43

typedef struct {
  int reg_state, cs_attach, ps_attach, selected_network;    // registration 0 not registered, 1 registered, 2 searching, 3 denied, 4 unknown; attach 0 unknown, 1 attached, 2 detached
  int nifaces, ifaces[8];                                    // radio interfaces in use (QmiNasRadioInterface: 4 GSM, 5 UMTS, 8 LTE, 12 5GNR)
  bool have_plmn; unsigned mcc, mnc; char plmn_name[64];
  int roaming;                                               // -1 absent
  int lac, tac; int64_t cid;                                 // -1 absent
} qmi_nas_serving;
int qmi_nas_get_serving_system(qmi_client *c, qmi_nas_serving *out, uint16_t *qmi_err);
typedef struct { int status; bool have; } qmi_nas_rat;     // service status: 0 none, 1 limited, 2 available, 3 limited regional, 4 power save
typedef struct { qmi_nas_rat gsm, wcdma, lte, nr5g; int lte_voice, ims_voice; } qmi_nas_sysinfo;   // voice: -1 absent
int qmi_nas_get_system_info(qmi_client *c, qmi_nas_sysinfo *out, uint16_t *qmi_err);
typedef struct {
  bool have_gsm, have_wcdma, have_lte, have_nr;
  int gsm_rssi, wcdma_rssi, wcdma_ecio, lte_rssi, lte_rsrq, lte_rsrp, lte_snr, nr_rsrp, nr_snr, nr_rsrq;   // dBm, dB; SNR and ECIO in the message's tenths
  bool have_nr_rsrq;
} qmi_nas_signal;
int qmi_nas_get_signal_info(qmi_client *c, qmi_nas_signal *out, uint16_t *qmi_err);
typedef struct { char provider[64]; char name_long[64]; char name_short[64]; char plmn_string[64]; } qmi_nas_operator;
int qmi_nas_get_operator_name(qmi_client *c, qmi_nas_operator *out, uint16_t *qmi_err);
typedef struct { unsigned mcc, mnc; char name[64]; } qmi_nas_home;
int qmi_nas_get_home_network(qmi_client *c, qmi_nas_home *out, uint16_t *qmi_err);

typedef struct {
  int card_state, pin_state, error, napps;                   // card state 0 absent, 1 present, 2 error
  struct { int type, state; char aid[34]; int pin1_state, pin1_retries, puk1_retries; } apps[4];   // type 1 SIM, 2 USIM, 3 RUIM, 4 CSIM, 5 ISIM; state 1 detected, 2 PIN, 3 PUK, 4 perso, 5 PIN1 blocked, 6 illegal, 7 ready
} qmi_uim_card;
typedef struct { int gw_primary_card, gw_primary_app, gw_secondary_card, gw_secondary_app, ncards; qmi_uim_card cards[4]; } qmi_uim_status;
int qmi_uim_get_card_status(qmi_client *c, qmi_uim_status *out, uint16_t *qmi_err);
typedef struct { int nslots; struct { int card_state, slot_state, logical; char iccid[24]; } slots[4]; } qmi_uim_slots;   // physical card state 1 absent, 2 present; slot state 0 inactive, 1 active
int qmi_uim_get_slot_status(qmi_client *c, qmi_uim_slots *out, uint16_t *qmi_err);

int qmi_wds_get_packet_status(qmi_client *c, int *connection_status, uint16_t *qmi_err);   // 1 disconnected, 2 connected, 3 suspended, 4 authenticating
typedef struct { bool have_ipv4; char profile[32], apn[64]; int pdp_type; char ipv4[16], gateway[16], mask[16], dns1[16], dns2[16]; unsigned mtu; } qmi_wds_settings;
int qmi_wds_get_current_settings(qmi_client *c, qmi_wds_settings *out, uint16_t *qmi_err);
typedef struct { int n; struct { int type, index; char name[32]; } p[16]; } qmi_wds_profiles;
int qmi_wds_get_profile_list(qmi_client *c, qmi_wds_profiles *out, uint16_t *qmi_err);
int qmi_wds_bind_subscription(qmi_client *c, int subscription, uint16_t *qmi_err);        // 0 primary, 1 secondary: this client only

int qmi_wms_get_smsc(qmi_client *c, char *out, size_t size, uint16_t *qmi_err);           // 0x0034, not in libqmi's JSON: Qualcomm's WMS_GET_SMSC_ADDRESS
typedef struct { int n; struct { int type, cls, storage, action; } r[16]; } qmi_wms_routes;
int qmi_wms_get_routes(qmi_client *c, qmi_wms_routes *out, uint16_t *qmi_err);
typedef struct { int n; struct { uint32_t index; int tag; } m[64]; } qmi_wms_list;
// storage 0 UIM, 1 NV; tag 0 MT read, 1 MT not read, 2 MO sent, 3 MO not sent. The modem answers "missing argument" without the tag
// and "invalid argument" for the MO tags with no MO messages (measured); "unknown error" (0x2f) for tag 0 with nothing stored.
int qmi_wms_list_messages(qmi_client *c, int storage, int tag, qmi_wms_list *out, uint16_t *qmi_err);

typedef struct { int n; struct { int id, state, type, direction, mode; bool multiparty; char number[48]; } c[8]; } qmi_voice_calls;
int qmi_voice_get_all_call_info(qmi_client *c, qmi_voice_calls *out, uint16_t *qmi_err);

// Binds this client to a subscription (0 primary, 1 secondary) for WDS, NAS, Voice, WMS, PBM or DMS; -ENOSYS for the others.
int qmi_bind_subscription(qmi_client *c, int subscription, uint16_t *qmi_err);
// The subscription (0 or 1) whose GW application is ready in a card status, or -1.
int qmi_uim_ready_subscription(const qmi_uim_status *s);

// SIM files over UIM Read Transparent (0x20) / Read Record (0x21), read only. session_type: 0 primary GW provisioning, 2 secondary
// GW provisioning (QmiUimSessionType). path: the file path bytes (MF 3f00, ADF 7fff for the USIM), *sw the card's status words.
int qmi_uim_read_transparent(qmi_client *c, int session_type, uint16_t file_id, const uint8_t *path, size_t path_len, uint8_t *out, size_t size,
                             size_t *length, int *sw, uint16_t *qmi_err);
int qmi_uim_read_record(qmi_client *c, int session_type, uint16_t file_id, const uint8_t *path, size_t path_len, int record, uint8_t *out, size_t size,
                        size_t *length, int *sw, uint16_t *qmi_err);
void qmi_sim_decode_iccid(const uint8_t *ef, size_t n, char *out, size_t size);     // EF 2fe2
void qmi_sim_decode_imsi(const uint8_t *ef, size_t n, char *out, size_t size);      // EF 6f07
void qmi_sim_decode_msisdn(const uint8_t *rec, size_t n, char *out, size_t size);   // EF 6f40, one record

// Registers this client for the indications of its service (per client: what rild receives does not change).
int qmi_register_indications(qmi_client *c, uint16_t *qmi_err);

// ---- the action half (qmi_actions.c): changes the modem; not on the read-only list ----
// WMS. Send: the PDU as sms_pdu.h builds it (SMSC address first). A refusal by the network comes with its causes.
typedef struct { uint16_t message_id, rp_cause; uint8_t tp_cause; bool have_cause; } qmi_wms_sent;
int qmi_wms_raw_send(qmi_client *c, const uint8_t *pdu, size_t length, qmi_wms_sent *out, uint16_t *qmi_err);
// Routes: where each class of incoming message goes. message type 0 point to point; class 0..3 (4 none); storage 0 UIM, 1 NV, 0xff none;
// action 0 discard, 1 store and notify, 2 transfer only (to the client: it must ack), 3 transfer and ack (the modem acks).
typedef struct { uint8_t type, cls, storage, action; } qmi_wms_route;
int qmi_wms_set_routes(qmi_client *c, const qmi_wms_route *routes, unsigned n, uint16_t *qmi_err);
// Send Ack (0x37) for a transfer-route message whose ack indicator is 0 ("send an ack"); success false: the PDU was refused.
int qmi_wms_send_ack(qmi_client *c, uint32_t transaction, bool success, uint16_t *qmi_err);
// The Event Report indication (0x01): a stored message (storage, index) or a transferred one (raw PDU, SMSC first).
typedef struct {
  bool stored, transfer;
  uint8_t storage, ack_indicator, format, mode;     // ack indicator 0: the client must ack, 1: it must not
  uint32_t index, transaction;
  uint8_t raw[256]; size_t raw_length;
} qmi_wms_event;
int qmi_wms_decode_event(const qmi_msg *m, qmi_wms_event *e);

// Voice.
int qmi_voice_dial(qmi_client *c, const char *number, int *call_id, uint16_t *qmi_err);
int qmi_voice_answer(qmi_client *c, int call_id, uint16_t *qmi_err);
int qmi_voice_end(qmi_client *c, int call_id, uint16_t *qmi_err);
int qmi_voice_dtmf(qmi_client *c, int call_id, char digit, bool start, uint16_t *qmi_err);   // start 0x29 (call id, digit), stop 0x2a (call id)
// The calls of an All Call Status indication (0x2e) or of a Get All Call Info response.
int qmi_voice_decode_calls(const qmi_msg *m, qmi_voice_calls *out);

// WDS. profile_index > 0: the 3GPP profile of that index; apn: an APN instead; ip_family 4, 6 or 8 (unspecified), 0: not sent.
typedef struct { uint32_t handle; uint16_t end_reason, verbose_type; int verbose_reason; bool have_reason; } qmi_wds_started;
int qmi_wds_start_network(qmi_client *c, int profile_index, const char *apn, int ip_family, qmi_wds_started *out, uint16_t *qmi_err);
int qmi_wds_stop_network(qmi_client *c, uint32_t handle, uint16_t *qmi_err);
// Per client: the endpoint (type 4 = embedded, interface 1) and mux id of the rmnet link its calls use; the IP family (4 or 6).
int qmi_wds_bind_mux_data_port(qmi_client *c, uint32_t ep_type, uint32_t iface, int mux_id, uint16_t *qmi_err);
int qmi_wds_set_ip_family(qmi_client *c, int family, uint16_t *qmi_err);
// Packet Service Status indication (0x22): status 1 disconnected, 2 connected, 3 suspended, 4 authenticating.
typedef struct { int status; bool reconfiguration; uint16_t end_reason; int ip_family; } qmi_wds_status_ind;
int qmi_wds_decode_status_ind(const qmi_msg *m, qmi_wds_status_ind *s);

// NAS system selection preference. Get (0x34, read only): the mode preference mask (TLV 0x11: 0x04 GSM, 0x08 UMTS, 0x10 LTE, 0x40 5G NR) and
// the other TLVs raw. Set (0x33): TLV 0x11 and the change duration TLV 0x17 (0 power cycle, 1 permanent). Per the bound subscription.
typedef struct { bool have_mode; unsigned mode; uint8_t raw[512]; size_t raw_length; } qmi_nas_ssp;
int qmi_nas_get_ssp(qmi_client *c, qmi_nas_ssp *out, uint16_t *qmi_err);
int qmi_nas_set_mode(qmi_client *c, unsigned mask, bool permanent, uint16_t *qmi_err);
#endif
