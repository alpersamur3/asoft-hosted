// SPDX-License-Identifier: MIT
// wifi=user on the PC: the real user_net.c and Wi-Fi station over this PC's libslirp, a guest made of frames. The guest does what OneiOS's
// Wi-Fi driver and configd do: say hello, scan, join the open network, ask DHCP, ARP, then talk UDP and TCP to servers on this PC's loopback
// (10.0.2.2 is where libslirp puts the host; the test opens that door, an app's build keeps it shut).
#define _GNU_SOURCE
#include "bridges/devices.h"
#include "../wifi/wifi.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static const uint8_t guest_mac[6] = { 0x02, 0xd7, 0x01, 0x02, 0x03, 0x04 };

// ---- what the guest receives ---------------------------------------------------------------------
typedef struct { uint16_t length; uint8_t frame[1600]; } rx_frame;
static rx_frame inbox[256];
static unsigned inbox_count, inbox_taken;
static pthread_mutex_t inbox_lock = PTHREAD_MUTEX_INITIALIZER;

static void rx_fn(void *ctx, const uint8_t *frame, size_t length)
{
  (void)ctx;
  pthread_mutex_lock(&inbox_lock);
  if (inbox_count < 256 && length <= sizeof inbox[0].frame) { inbox[inbox_count].length = (uint16_t)length; memcpy(inbox[inbox_count].frame, frame, length); inbox_count++; }
  pthread_mutex_unlock(&inbox_lock);
}

// The next frame for the guest that `match` accepts (earlier ones it refuses are skipped), waiting up to ms. NULL: none came.
static const rx_frame *wait_frame(bool (*match)(const rx_frame *, const void *), const void *arg, unsigned ms)
{
  for (unsigned waited = 0; waited <= ms; waited += 2) {
    pthread_mutex_lock(&inbox_lock);
    for (unsigned i = inbox_taken; i < inbox_count; i++)
      if (match(&inbox[i], arg)) { inbox_taken = i + 1; pthread_mutex_unlock(&inbox_lock); return &inbox[i]; }
    pthread_mutex_unlock(&inbox_lock);
    usleep(2000);
  }
  return NULL;
}
static unsigned inbox_size(void) { pthread_mutex_lock(&inbox_lock); unsigned n = inbox_count; pthread_mutex_unlock(&inbox_lock); return n; }

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v & 0xffff); }

static uint16_t csum(const uint8_t *d, size_t n, uint32_t sum)
{
  for (size_t i = 0; i + 1 < n; i += 2) sum += (uint32_t)(d[i] << 8 | d[i + 1]);
  if (n & 1) sum += (uint32_t)d[n - 1] << 8;
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  return (uint16_t)~sum;
}

// ---- frames of the Wi-Fi station -----------------------------------------------------------------
static size_t station_frame(uint8_t *out, uint16_t type, const void *payload, size_t length)
{
  struct ow_header h = { OW_MAGIC, type, (uint16_t)length };
  memcpy(out, ow_address, 6); memcpy(out + 6, guest_mac, 6);
  out[12] = OW_ETHERTYPE >> 8; out[13] = OW_ETHERTYPE & 0xff;
  memcpy(out + 14, &h, sizeof h);
  if (length) memcpy(out + 14 + sizeof h, payload, length);
  return 14 + sizeof h + length;
}
static bool is_type(const rx_frame *f, const void *arg)
{
  struct ow_header h;
  if (f->length < 14 + sizeof h || be16(f->frame + 12) != OW_ETHERTYPE) return false;
  memcpy(&h, f->frame + 14, sizeof h);
  return h.magic == OW_MAGIC && h.type == *(const uint16_t *)arg;
}
static const rx_frame *wait_station(uint16_t type, unsigned ms) { return wait_frame(is_type, &type, ms); }

// ---- IPv4 frames from the guest ------------------------------------------------------------------
static const uint8_t router_mac[6] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };
static size_t ip_frame(uint8_t *out, uint8_t proto, uint32_t src, uint32_t dst, const uint8_t *l4, size_t l4_length)
{
  memcpy(out, router_mac, 6); memcpy(out + 6, guest_mac, 6); put16(out + 12, 0x0800);
  uint8_t *ip = out + 14;
  memset(ip, 0, 20);
  ip[0] = 0x45; put16(ip + 2, (unsigned)(20 + l4_length)); ip[8] = 64; ip[9] = proto;
  put32(ip + 12, src); put32(ip + 16, dst);
  put16(ip + 10, csum(ip, 20, 0));
  memcpy(ip + 20, l4, l4_length);
  return 14 + 20 + l4_length;
}
static size_t udp_frame(uint8_t *out, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, const void *data, size_t n)
{
  uint8_t udp[1500];
  put16(udp, sport); put16(udp + 2, dport); put16(udp + 4, (unsigned)(8 + n)); put16(udp + 6, 0);
  memcpy(udp + 8, data, n);
  uint8_t pseudo[12];
  put32(pseudo, src); put32(pseudo + 4, dst); pseudo[8] = 0; pseudo[9] = 17; put16(pseudo + 10, (unsigned)(8 + n));
  uint16_t c = csum(udp, 8 + n, (uint16_t)~csum(pseudo, 12, 0));
  put16(udp + 6, c ? c : 0xffff);
  return ip_frame(out, 17, src, dst, udp, 8 + n);
}
static size_t tcp_frame(uint8_t *out, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags,
                        const void *data, size_t n, bool mss)
{
  uint8_t tcp[1500];
  size_t header = mss ? 24 : 20;
  memset(tcp, 0, header);
  put16(tcp, sport); put16(tcp + 2, dport); put32(tcp + 4, seq); put32(tcp + 8, ack);
  tcp[12] = (uint8_t)(header / 4 << 4); tcp[13] = flags; put16(tcp + 14, 65535);
  if (mss) { tcp[20] = 2; tcp[21] = 4; put16(tcp + 22, 1460); }
  if (n) memcpy(tcp + header, data, n);
  uint8_t pseudo[12];
  put32(pseudo, src); put32(pseudo + 4, dst); pseudo[8] = 0; pseudo[9] = 6; put16(pseudo + 10, (unsigned)(header + n));
  put16(tcp + 16, csum(tcp, header + n, (uint16_t)~csum(pseudo, 12, 0)));
  return ip_frame(out, 6, src, dst, tcp, header + n);
}

// ---- the DHCP client's messages ------------------------------------------------------------------
static size_t dhcp_frame(uint8_t *out, uint8_t kind, uint32_t xid, uint32_t requested, uint32_t server)
{
  uint8_t b[320];
  memset(b, 0, sizeof b);
  b[0] = 1; b[1] = 1; b[2] = 6; put32(b + 4, xid); memcpy(b + 28, guest_mac, 6);
  memcpy(b + 236, "\x63\x82\x53\x63", 4);
  unsigned n = 240;
  b[n++] = 53; b[n++] = 1; b[n++] = kind;
  if (requested) { b[n++] = 50; b[n++] = 4; put32(b + n, requested); n += 4; }
  if (server) { b[n++] = 54; b[n++] = 4; put32(b + n, server); n += 4; }
  b[n++] = 55; b[n++] = 3; b[n++] = 1; b[n++] = 3; b[n++] = 6;
  b[n++] = 255;
  uint8_t udp[400];
  put16(udp, 68); put16(udp + 2, 67); put16(udp + 4, 8 + 300); put16(udp + 6, 0);
  memcpy(udp + 8, b, 300);
  size_t total = ip_frame(out, 17, 0, 0xffffffff, udp, 8 + 300);
  memset(out, 0xff, 6);
  return total;
}
static bool is_dhcp(const rx_frame *f, const void *arg)
{
  if (f->length < 14 + 20 + 8 + 240 || be16(f->frame + 12) != 0x0800 || f->frame[14 + 9] != 17 || be16(f->frame + 14 + 20 + 2) != 68) return false;
  const uint8_t *b = f->frame + 14 + 20 + 8;
  for (unsigned i = 240; i + 2 < f->length - 42u;) {
    if (b[i] == 255) break;
    if (b[i] == 0) { i++; continue; }
    if (b[i] == 53) return b[i + 2] == *(const uint8_t *)arg;
    i += 2u + b[i + 1];
  }
  return false;
}
static uint8_t dhcp_option(const rx_frame *f, uint8_t want, uint8_t *out)
{
  const uint8_t *b = f->frame + 14 + 20 + 8;
  for (unsigned i = 240; i + 2 < f->length - 42u;) {
    if (b[i] == 255) break;
    if (b[i] == 0) { i++; continue; }
    if (b[i] == want) { memcpy(out, b + i + 2, b[i + 1]); return b[i + 1]; }
    i += 2u + b[i + 1];
  }
  return 0;
}

// ---- servers on this PC's loopback ---------------------------------------------------------------
static int udp_server, tcp_server;
static uint16_t udp_port, tcp_port;
static void *udp_echo(void *arg)
{
  (void)arg;
  uint8_t buf[512];
  struct sockaddr_in from;
  socklen_t len = sizeof from;
  ssize_t n = recvfrom(udp_server, buf, sizeof buf, 0, (struct sockaddr *)&from, &len);
  if (n > 0) (void)!sendto(udp_server, buf, (size_t)n, 0, (struct sockaddr *)&from, len);
  return NULL;
}
#ifdef BR_SLIRP_RESOLV_SETTER
// a name server that answers the query it gets with the query itself marked as a response (QR set), once
static void *dns_reply(void *arg)
{
  (void)arg;
  uint8_t buf[512];
  struct sockaddr_in from;
  socklen_t len = sizeof from;
  ssize_t n = recvfrom(udp_server, buf, sizeof buf, 0, (struct sockaddr *)&from, &len);
  if (n >= 12) { buf[2] |= 0x80; (void)!sendto(udp_server, buf, (size_t)n, 0, (struct sockaddr *)&from, len); }
  return NULL;
}
#endif
static void *tcp_echo(void *arg)
{
  (void)arg;
  int c = accept(tcp_server, NULL, NULL);
  uint8_t buf[512];
  ssize_t n;
  while (c >= 0 && (n = read(c, buf, sizeof buf)) > 0) (void)!write(c, buf, (size_t)n);
  if (c >= 0) close(c);
  return NULL;
}
static uint16_t listen_on(int *fd, int type)
{
  *fd = socket(AF_INET, type, 0);
  struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
  socklen_t len = sizeof a;
  if (bind(*fd, (struct sockaddr *)&a, sizeof a) || (type == SOCK_STREAM && listen(*fd, 1)) || getsockname(*fd, (struct sockaddr *)&a, &len)) abort();
  return ntohs(a.sin_port);
}

// ---- matchers for the rest -----------------------------------------------------------------------
typedef struct { uint8_t proto; uint16_t dport; } l4_match;
static bool is_l4(const rx_frame *f, const void *arg)
{
  const l4_match *m = arg;
  return f->length >= 14 + 20 + 8 && be16(f->frame + 12) == 0x0800 && f->frame[14 + 9] == m->proto && be16(f->frame + 14 + 20 + 2) == m->dport;
}
static bool is_arp_reply(const rx_frame *f, const void *arg) { (void)arg; return f->length >= 42 && be16(f->frame + 12) == 0x0806 && be16(f->frame + 20) == 2; }

static br_net *race_net;
static bool race_stop;
static void *sender(void *arg)
{
  const unsigned id = (unsigned)(uintptr_t)arg;
  uint8_t frame[200];
  unsigned count = 0;
  const size_t length = udp_frame(frame, 0x0a00020f, (uint16_t)(7000 + id), 0x0a000202, 9, "race", 4);
  while (!__atomic_load_n(&race_stop, __ATOMIC_ACQUIRE)) {
    (void)br_user_send(race_net, frame, length);
    if ((++count & 63) == 0) usleep(100);
  }
  return NULL;
}

int main(void)
{
  char tmp[] = "/tmp/asoft-user-XXXXXX";
  if (!mkdtemp(tmp)) return 2;
  alarm(90);                                  // a hang is a failure
  br_log_sink = NULL;
  CHECK(br_user_available());
  br_user_config config = { .ssid = "TestNet", .dns = { 0x0a000001 }, .resolv_dir = NULL, .allow_loopback = true };
#ifdef BR_SLIRP_RESOLV_SETTER
  // The NDK build of libslirp (patched: its resolver file is settable): the nameserver is the file xnuhost writes, here this PC's loopback.
  config.dns[0] = 0x7f000001;
  config.resolv_dir = tmp;
#endif
  br_net_open_fn open = br_user_prepare(guest_mac, &config);
  CHECK(open != NULL);
  br_net_config net;
  br_net_config_defaults(&net);
  br_net *n = open(&net, rx_fn, NULL);
  CHECK(n != NULL);
  CHECK(br_user_prepare(guest_mac, &config) == NULL);                       // one at a time
  uint8_t frame[1600];
  size_t length;
  const rx_frame *got;

  // before the guest has joined, a data frame goes nowhere and nothing comes back
  length = dhcp_frame(frame, 1, 0x1111, 0, 0);
  CHECK(br_user_send(n, frame, length) == 0 && wait_frame(is_dhcp, &(uint8_t){ 2 }, 100) == NULL);

  // the driver says hello: the state comes back (a radio, idle)
  struct ow_hello hello = { OW_VERSION };
  length = station_frame(frame, OW_HELLO, &hello, sizeof hello);
  CHECK(br_user_send(n, frame, length) == 0);
  got = wait_station(OW_STATE, 500);
  CHECK(got != NULL);
  if (got) {
    struct ow_state st;
    memcpy(&st, got->frame + 14 + sizeof(struct ow_header), sizeof st);
    CHECK(st.radio == OW_RADIO_OK && st.link == OW_LINK_IDLE && !memcmp(st.mac, guest_mac, 6));
  }

  // a network iOS remembers is joined with no scan before it (the station has no list of networks yet): the record is made on the spot, with
  // what a scan would have given (an open ESS on channel 36, its name and rates), and the link comes up with it
  struct ow_join remembered = { .ssid_length = 7 };
  memcpy(remembered.ssid, "TestNet", 7);
  length = station_frame(frame, OW_JOIN, &remembered, sizeof remembered);
  CHECK(br_user_send(n, frame, length) == 0);
  got = wait_station(OW_STATE, 500);
  CHECK(got != NULL);
  if (got) {
    struct ow_state st;
    memcpy(&st, got->frame + 14 + sizeof(struct ow_header), sizeof st);
    CHECK(st.link == OW_LINK_UP && st.bss.ssid_length == 7 && !memcmp(st.bss.ssid, "TestNet", 7) && st.bss.capability == 0x0401 &&
          st.bss.freq_mhz == 5180 && st.bss.ie_length > 9 && got->length == 14 + sizeof(struct ow_header) + sizeof st + st.bss.ie_length &&
          got->frame[14 + sizeof(struct ow_header) + sizeof st] == 0 && got->frame[14 + sizeof(struct ow_header) + sizeof st + 1] == 7);   // the SSID element first
  }
  got = wait_station(OW_JOIN_RESULT, 500);
  CHECK(got != NULL);
  if (got) { struct ow_join_result r; memcpy(&r, got->frame + 14 + sizeof(struct ow_header), sizeof r); CHECK(r.status == OW_JOIN_OK); }
  length = station_frame(frame, OW_LEAVE, NULL, 0);
  br_user_send(n, frame, length);
  CHECK(wait_station(OW_STATE, 500) != NULL);

  // a scan: one network, the open one, then the end
  length = station_frame(frame, OW_SCAN, NULL, 0);
  br_user_send(n, frame, length);
  got = wait_station(OW_BSS, 500);
  CHECK(got != NULL);
  if (got) {
    struct ow_bss bss;
    memcpy(&bss, got->frame + 14 + sizeof(struct ow_header), sizeof bss);
    CHECK(bss.ssid_length == 7 && !memcmp(bss.ssid, "TestNet", 7) && !(bss.capability & 0x10) && bss.freq_mhz == 5180 && bss.signal_dbm < 0);
  }
  got = wait_station(OW_SCAN_DONE, 500);
  CHECK(got != NULL);
  if (got) {
    struct ow_scan_done done;
    memcpy(&done, got->frame + 14 + sizeof(struct ow_header), sizeof done);
    CHECK(done.count == 1 && done.error == 0);
  }

  // joining a name that is not there fails; the right one works (with or without a passphrase iOS may send)
  struct ow_join join = { .ssid_length = 5 };
  memcpy(join.ssid, "Other", 5);
  length = station_frame(frame, OW_JOIN, &join, sizeof join);
  br_user_send(n, frame, length);
  got = wait_station(OW_JOIN_RESULT, 500);
  CHECK(got != NULL);
  if (got) { struct ow_join_result r; memcpy(&r, got->frame + 14 + sizeof(struct ow_header), sizeof r); CHECK(r.status == OW_JOIN_NO_NETWORK); }
  memset(&join, 0, sizeof join);
  join.ssid_length = 7;
  memcpy(join.ssid, "TestNet", 7);
  length = station_frame(frame, OW_JOIN, &join, sizeof join);
  br_user_send(n, frame, length);
  got = wait_station(OW_JOIN_RESULT, 500);
  CHECK(got != NULL);
  if (got) { struct ow_join_result r; memcpy(&r, got->frame + 14 + sizeof(struct ow_header), sizeof r); CHECK(r.status == OW_JOIN_OK); }

  // DHCP: DISCOVER -> OFFER (10.0.2.15, router, mask, DNS), REQUEST -> ACK
  length = dhcp_frame(frame, 1, 0x2222, 0, 0);
  CHECK(br_user_send(n, frame, length) == 0);
  got = wait_frame(is_dhcp, &(uint8_t){ 2 }, 1000);
  CHECK(got != NULL);
  uint8_t opt[16];
  if (got) {
    const uint8_t *b = got->frame + 14 + 20 + 8;
    CHECK(be32(b + 16) == 0x0a00020f && !memcmp(b + 28, guest_mac, 6));                // yiaddr 10.0.2.15, for this client
    CHECK(dhcp_option(got, 1, opt) == 4 && be32(opt) == 0xffffff00);                    // mask
    CHECK(dhcp_option(got, 3, opt) == 4 && be32(opt) == 0x0a000202);                    // router 10.0.2.2
    CHECK(dhcp_option(got, 6, opt) >= 4 && be32(opt) == 0x0a000203);                    // DNS 10.0.2.3 (libslirp's, forwarded to the host's)
  }
  length = dhcp_frame(frame, 3, 0x2222, 0x0a00020f, 0x0a000202);
  CHECK(br_user_send(n, frame, length) == 0);
  got = wait_frame(is_dhcp, &(uint8_t){ 5 }, 1000);
  CHECK(got != NULL && be32(got->frame + 14 + 20 + 8 + 16) == 0x0a00020f);

  // ARP: who has 10.0.2.2
  uint8_t arp[42];
  memset(arp, 0xff, 6); memcpy(arp + 6, guest_mac, 6); put16(arp + 12, 0x0806);
  put16(arp + 14, 1); put16(arp + 16, 0x0800); arp[18] = 6; arp[19] = 4; put16(arp + 20, 1);
  memcpy(arp + 22, guest_mac, 6); put32(arp + 28, 0x0a00020f); memset(arp + 32, 0, 6); put32(arp + 38, 0x0a000202);
  CHECK(br_user_send(n, arp, sizeof arp) == 0);
  got = wait_frame(is_arp_reply, NULL, 1000);
  CHECK(got != NULL && be32(got->frame + 28) == 0x0a000202);

  // UDP through the NAT to a server on the PC's loopback and back
  udp_port = listen_on(&udp_server, SOCK_DGRAM);
  pthread_t th;
  pthread_create(&th, NULL, udp_echo, NULL);
  length = udp_frame(frame, 0x0a00020f, 5555, 0x0a000202, udp_port, "ping-udp", 8);
  CHECK(br_user_send(n, frame, length) == 0);
  got = wait_frame(is_l4, &(l4_match){ 17, 5555 }, 2000);
  CHECK(got != NULL && got->length >= 14 + 20 + 8 + 8 && be16(got->frame + 14 + 2) == 20 + 8 + 8 && !memcmp(got->frame + 14 + 20 + 8, "ping-udp", 8) && be32(got->frame + 14 + 12) == 0x0a000202);
  if (!got) printf("test_user_net: no UDP answer (frames received: %u)\n", inbox_size());
  pthread_join(th, NULL);
  close(udp_server);

  // TCP: the handshake, a segment of data echoed by the server, the guest's close
  tcp_port = listen_on(&tcp_server, SOCK_STREAM);
  pthread_create(&th, NULL, tcp_echo, NULL);
  const uint32_t isn = 1000;
  length = tcp_frame(frame, 0x0a00020f, 6666, 0x0a000202, tcp_port, isn, 0, 0x02, NULL, 0, true);
  CHECK(br_user_send(n, frame, length) == 0);
  got = wait_frame(is_l4, &(l4_match){ 6, 6666 }, 2000);
  CHECK(got != NULL);
  uint32_t server_seq = 0;
  if (got) {
    const uint8_t *tcp = got->frame + 14 + 20;
    CHECK((tcp[13] & 0x12) == 0x12 && be32(tcp + 8) == isn + 1);                          // SYN|ACK of ours
    server_seq = be32(tcp + 4);
  }
  length = tcp_frame(frame, 0x0a00020f, 6666, 0x0a000202, tcp_port, isn + 1, server_seq + 1, 0x10, NULL, 0, false);
  br_user_send(n, frame, length);
  length = tcp_frame(frame, 0x0a00020f, 6666, 0x0a000202, tcp_port, isn + 1, server_seq + 1, 0x18, "hello tcp", 9, false);
  CHECK(br_user_send(n, frame, length) == 0);
  bool echoed = false;
  for (unsigned tries = 0; tries < 40 && !echoed; tries++) {
    got = wait_frame(is_l4, &(l4_match){ 6, 6666 }, 100);
    if (!got) continue;
    const uint8_t *ip = got->frame + 14;
    size_t ip_len = be16(ip + 2), header = (size_t)(ip[20 + 12] >> 4) * 4;
    if (ip_len > 20 + header && ip_len - 20 - header >= 9 && !memcmp(ip + 20 + header, "hello tcp", 9)) echoed = true;
  }
  CHECK(echoed);
  length = tcp_frame(frame, 0x0a00020f, 6666, 0x0a000202, tcp_port, isn + 10, server_seq + 10, 0x11, NULL, 0, false);   // FIN|ACK: the server's read ends
  br_user_send(n, frame, length);
  pthread_join(th, NULL);
  close(tcp_server);

#ifdef BR_SLIRP_RESOLV_SETTER
  {
    // DNS: libslirp's 10.0.2.3 forwards to the nameserver of the file xnuhost wrote (the patched path; /etc/resolv.conf is not read), here a
    // server on 127.0.0.1:53, where a test that may not bind a privileged port says so and goes on.
    char path[400], text[100] = "";
    snprintf(path, sizeof path, "%s/resolv.conf", tmp);
    FILE *rf = fopen(path, "r");
    CHECK(rf && fgets(text, sizeof text, rf) && !strcmp(text, "nameserver 127.0.0.1\n"));
    if (rf) fclose(rf);
    udp_server = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (bind(udp_server, (struct sockaddr *)&a, sizeof a) == 0) {
      static const uint8_t query[] = { 0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0, 1, 'a', 0, 0, 1, 0, 1 };     // a DNS question for "a"
      uint8_t answer[sizeof query];
      memcpy(answer, query, sizeof query);
      answer[2] |= 0x80;                                                                // the server's reply: the query marked as a response
      pthread_create(&th, NULL, dns_reply, NULL);
      length = udp_frame(frame, 0x0a00020f, 4444, 0x0a000203, 53, query, sizeof query);
      CHECK(br_user_send(n, frame, length) == 0);
      got = wait_frame(is_l4, &(l4_match){ 17, 4444 }, 3000);
      CHECK(got != NULL && got->length >= 14 + 20 + 8 + sizeof query && be16(got->frame + 14 + 2) == 20 + 8 + sizeof query && !memcmp(got->frame + 14 + 20 + 8, answer, sizeof answer) && be32(got->frame + 14 + 12) == 0x0a000203);
      pthread_join(th, NULL);
      // the counters the log's "DNS: N queries, M answers" comes from: one query, one answer; then a query nothing answers (the server has gone)
      uint64_t dq, da, dn;
      br_user_dns_stats(&dq, &da, &dn);
      CHECK(dq == 1 && da == 1 && dn == 0);
      length = udp_frame(frame, 0x0a00020f, 4445, 0x0a000203, 53, query, sizeof query);
      CHECK(br_user_send(n, frame, length) == 0);
      usleep(100000);
      br_user_dns_stats(&dq, &da, &dn);
      CHECK(dq == 2 && da == 1 && dn == 0);
    } else printf("test_user_net: the DNS forwarding check is skipped (bind 127.0.0.1:53: %s)\n", strerror(errno));
    close(udp_server);
  }
#endif

  // a frame with another source address than the guest's is refused, one of the station's own type is not data
  unsigned before = inbox_size();
  length = udp_frame(frame, 0x0a00020f, 7777, 0x0a000202, 9, "x", 1);
  frame[6] ^= 0x10;                                                                     // not the guest's address
  CHECK(br_user_send(n, frame, length) == 0);
  usleep(50000);
  CHECK(inbox_size() == before);

  // leaving the network: the link is down, and frames are no longer taken
  length = station_frame(frame, OW_LEAVE, NULL, 0);
  br_user_send(n, frame, length);
  got = wait_station(OW_STATE, 500);
  CHECK(got != NULL);
  if (got) { struct ow_state st; memcpy(&st, got->frame + 14 + sizeof(struct ow_header), sizeof st); CHECK(st.link != OW_LINK_UP); }
  before = inbox_size();
  length = dhcp_frame(frame, 1, 0x3333, 0, 0);
  CHECK(br_user_send(n, frame, length) == 0);
  usleep(100000);
  CHECK(inbox_size() == before);

  // The stop while vCPUs still send (xnuhost does not join them before it closes the network): three threads send UDP frames as fast as they can
  // while the network is closed under them. Nothing may crash or touch freed memory (the sanitizers watch), and every frame after the close is refused.
  length = station_frame(frame, OW_JOIN, &remembered, sizeof remembered);
  br_user_send(n, frame, length);
  CHECK(wait_station(OW_JOIN_RESULT, 500) != NULL);
  race_net = n;
  pthread_t senders[3];
  for (unsigned i = 0; i < 3; i++) pthread_create(&senders[i], NULL, sender, (void *)(uintptr_t)i);
  usleep(30000);
  br_user_close();
  usleep(20000);
  __atomic_store_n(&race_stop, true, __ATOMIC_RELEASE);
  for (unsigned i = 0; i < 3; i++) pthread_join(senders[i], NULL);
  length = udp_frame(frame, 0x0a00020f, 7777, 0x0a000202, 9, "late", 4);
  CHECK(br_user_send(n, frame, length) == -ESHUTDOWN);
  length = station_frame(frame, OW_SCAN, NULL, 0);
  CHECK(br_user_send(n, frame, length) == -ESHUTDOWN);                                  // the station's messages too
  br_user_close();                                                                      // a second close is nothing
  CHECK(br_user_prepare(guest_mac, &config) != NULL);                                   // closed: another can be made
  br_user_close();
  char cmd[100];
  snprintf(cmd, sizeof cmd, "rm -rf '%s'", tmp);
  (void)!system(cmd);
  printf("user net: %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
