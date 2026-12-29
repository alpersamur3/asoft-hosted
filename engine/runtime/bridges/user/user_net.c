// SPDX-License-Identifier: MIT
// wifi=user: the guest's Wi-Fi (wifi/station.c) over one made-up access point and user-mode NAT (libslirp). devices.h says what it is
// for. The guest's driver finds one open network, joins it and sends its frames as it would to a radio; frames that are not the
// station's own messages go into libslirp (ARP, DHCP, DNS, TCP, UDP, ping), and what libslirp makes for the guest comes back as frames
// of en0.
//
// Threads. Every call into libslirp (it is not thread safe) is made with `slirp_lock`: the guest's frames (the vCPU that handled the
// virtio-net queue, with the device's lock held) and one thread of ours that polls libslirp's sockets and runs its timers. libslirp's
// send_packet only queues (`queue_lock`): the frames are given to the guest after the slirp lock is released, so the lock order is
// device -> slirp -> queue and never the other way (the guest's receive function takes the device's lock).
//
// Without libslirp (BR_NO_SLIRP: the host test of the devices, a build with no NDK prefix) br_user_prepare says so and returns NULL: the
// guest gets no network device.
#define _GNU_SOURCE
#include "bridges/devices.h"
#include "../wifi/wifi.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef BR_NO_SLIRP
bool br_user_available(void) { return false; }
br_net_open_fn br_user_prepare(const uint8_t mac[6], const br_user_config *config)
{
  (void)mac; (void)config;
  br_log(0, "wifi: user: not in this build (no libslirp: runtime/bridges/user/deps/build-deps.sh): iOS gets no network device");
  return NULL;
}
int br_user_send(br_net *n, const uint8_t *frame, size_t length) { (void)n; (void)frame; (void)length; return -ENOSYS; }
void br_user_close(void) {}
void br_user_dns_stats(uint64_t *queries, uint64_t *answers, uint64_t *negative) { *queries = *answers = *negative = 0; }
#else

#include <arpa/inet.h>
#include <fcntl.h>
#include <libslirp.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#ifdef BR_SLIRP_RESOLV_SETTER
void slirp_set_resolv_conf(const char *path);        // runtime/bridges/user/deps/patches/0001
#endif
// libslirp 4.8 names the write callback's result type; the 4.7 of a PC's libslirp-dev (the host test) has ssize_t.
#if SLIRP_MAJOR_VERSION > 4 || (SLIRP_MAJOR_VERSION == 4 && SLIRP_MINOR_VERSION >= 8)
typedef slirp_ssize_t br_slirp_ssize_t;
#else
typedef ssize_t br_slirp_ssize_t;
#endif

#define QUEUE_FRAMES 256u
#define MAX_TIMERS 4u
#define DEFAULT_SSID "ASoftware"

typedef struct { SlirpTimerId id; void *cb_opaque; int64_t at_ms; bool armed, used; } user_timer;
typedef struct { uint16_t length; uint8_t frame[BR_WIFI_FRAME]; } queued_frame;

struct br_user {
  br_wifi_station *station;
  br_net_rx_fn rx;
  void *rx_ctx;
  uint8_t mac[6];
  uint8_t ssid[32];
  uint8_t ssid_length;
  bool joined;                           // atomics
  bool closed;                           // atomics: br_user_close has run; the structure stays (a vCPU may still hold it)
  br_wifi_bss current;
  Slirp *slirp;
  pthread_mutex_t slirp_lock;
  pthread_t thread;
  bool running, thread_on;
  int wake[2];
  pthread_mutex_t queue_lock;
  queued_frame queue[QUEUE_FRAMES];
  unsigned head, count;
  bool draining;                         // atomics: a thread is giving the queue to the guest
  user_timer timers[MAX_TIMERS];
  struct pollfd *fds;                    // [0] the wake pipe, then libslirp's
  unsigned nfds, capfds;
  uint64_t from_guest, to_guest, dropped_queue, dropped_unjoined, dropped_other;
  uint64_t logged_from, logged_to;
  // DNS as the guest sees it (atomics: counted by the vCPU that sends and by the thread that delivers): queries to port 53, answers from it
  // (a negative answer, rcode != 0, counted apart), the time of the first query and of the last answer, and whether "no answer" was said
  uint64_t dns_queries, dns_answers, dns_negative, logged_dns;
  int64_t dns_first_query_ms, dns_last_answer_ms;
  bool dns_warned;
  char dns_text[100];                    // "8.8.8.8, 1.1.1.1" (and whether those are the defaults): what the NAT forwards to
};
static struct br_user *the_user;
static char resolv_path[700];

static int64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

// ---- libslirp's callbacks ------------------------------------------------------------------------
static br_slirp_ssize_t cb_send_packet(const void *pkt, size_t length, void *opaque)
{
  struct br_user *u = opaque;
  if (length > BR_WIFI_FRAME) return (br_slirp_ssize_t)length;
  pthread_mutex_lock(&u->queue_lock);
  if (u->count == QUEUE_FRAMES) { u->dropped_queue++; pthread_mutex_unlock(&u->queue_lock); return (br_slirp_ssize_t)length; }   // as a full NIC ring
  queued_frame *q = &u->queue[(u->head + u->count++) % QUEUE_FRAMES];
  q->length = (uint16_t)length;
  memcpy(q->frame, pkt, length);
  pthread_mutex_unlock(&u->queue_lock);
  return (br_slirp_ssize_t)length;
}
static void cb_guest_error(const char *msg, void *opaque) { (void)opaque; br_log(1, "wifi: user: guest error: %s", msg); }
static int64_t cb_clock_get_ns(void *opaque) { (void)opaque; return now_ns(); }
static void *cb_timer_new_opaque(SlirpTimerId id, void *cb_opaque, void *opaque)
{
  struct br_user *u = opaque;
  for (unsigned i = 0; i < MAX_TIMERS; i++)
    if (!u->timers[i].used) { u->timers[i] = (user_timer){ .id = id, .cb_opaque = cb_opaque, .used = true }; return &u->timers[i]; }
  return NULL;
}
static void cb_timer_free(void *timer, void *opaque) { (void)opaque; if (timer) ((user_timer *)timer)->used = false; }
static void cb_timer_mod(void *timer, int64_t expire_ms, void *opaque) { (void)opaque; if (timer) { ((user_timer *)timer)->at_ms = expire_ms; ((user_timer *)timer)->armed = true; } }
static void cb_register_poll_fd(int fd, void *opaque) { (void)fd; (void)opaque; }
static void cb_unregister_poll_fd(int fd, void *opaque) { (void)fd; (void)opaque; }
static void wake_thread(struct br_user *u) { if (u->wake[1] >= 0) (void)!write(u->wake[1], "", 1); }
static void cb_notify(void *opaque) { wake_thread(opaque); }

static int add_poll(int fd, int events, void *opaque)
{
  struct br_user *u = opaque;
  if (u->nfds == u->capfds) {
    unsigned cap = u->capfds ? u->capfds * 2 : 64;
    struct pollfd *grown = realloc(u->fds, cap * sizeof *grown);
    if (!grown) return -1;
    u->fds = grown;
    u->capfds = cap;
  }
  short e = 0;
  if (events & SLIRP_POLL_IN) e |= POLLIN;
  if (events & SLIRP_POLL_OUT) e |= POLLOUT;
  if (events & SLIRP_POLL_PRI) e |= POLLPRI;
  u->fds[u->nfds] = (struct pollfd){ .fd = fd, .events = e };
  return (int)u->nfds++;
}
static int get_revents(int idx, void *opaque)
{
  struct br_user *u = opaque;
  if (idx < 0 || (unsigned)idx >= u->nfds) return 0;
  short r = u->fds[idx].revents;
  int out = 0;
  if (r & POLLIN) out |= SLIRP_POLL_IN;
  if (r & POLLOUT) out |= SLIRP_POLL_OUT;
  if (r & POLLPRI) out |= SLIRP_POLL_PRI;
  if (r & POLLERR) out |= SLIRP_POLL_ERR;
  if (r & POLLHUP) out |= SLIRP_POLL_HUP;
  return out;
}

// ---- frames for the guest ------------------------------------------------------------------------
// Called with no lock held but the device's (a vCPU) or none (our thread). A DHCP answer is logged as wlan.c's bridge logs it.
static void log_dhcp(const struct br_user *u, const uint8_t *frame, size_t length, bool from_guest)
{
  br_wifi_dhcp_msg m;
  char text[200];
  static unsigned logged;
  if (logged >= 16 || !br_wifi_dhcp(frame, length, &m) || !br_wifi_dhcp_describe(&m, from_guest, u->mac, text, sizeof text)) return;
  logged++;
  br_log(1, "wifi: user: DHCP: %s", text);
}

// DNS over UDP in an IPv4 frame: a query of the guest (to port 53) or an answer to it (from port 53). Counted, so the log can tell a phone
// that is offline (queries and no answer) from a NAT that works (an answer for every query): the guest's own log says only "no data".
static void count_dns(struct br_user *u, const uint8_t *frame, size_t length, bool from_guest)
{
  if (length < 14 + 20 + 8 + 12 || frame[12] != 0x08 || frame[13] != 0x00 || (frame[14] >> 4) != 4 || frame[14 + 9] != 17) return;
  const size_t ihl = (size_t)(frame[14] & 15) * 4;
  if (ihl < 20 || length < 14 + ihl + 8 + 12) return;
  const uint8_t *udp = frame + 14 + ihl;
  const unsigned sport = (unsigned)(udp[0] << 8 | udp[1]), dport = (unsigned)(udp[2] << 8 | udp[3]);
  const uint8_t *dns = udp + 8;
  const int64_t now_ms = now_ns() / 1000000;
  if (from_guest && dport == 53 && !(dns[2] & 0x80)) {
    if (__atomic_fetch_add(&u->dns_queries, 1, __ATOMIC_RELAXED) == 0) __atomic_store_n(&u->dns_first_query_ms, now_ms, __ATOMIC_RELAXED);
  } else if (!from_guest && sport == 53 && (dns[2] & 0x80)) {
    if (dns[3] & 15) __atomic_fetch_add(&u->dns_negative, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&u->dns_answers, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&u->dns_last_answer_ms, now_ms, __ATOMIC_RELAXED);
  }
}

// ", DNS: 12 queries, 11 answers (1 negative)" while the guest has asked anything, else nothing.
static void dns_summary(const struct br_user *u, char *out, size_t size)
{
  const unsigned long long q = __atomic_load_n(&u->dns_queries, __ATOMIC_RELAXED), a = __atomic_load_n(&u->dns_answers, __ATOMIC_RELAXED),
                           n = __atomic_load_n(&u->dns_negative, __ATOMIC_RELAXED);
  if (!q) { out[0] = 0; return; }
  if (n) snprintf(out, size, ", DNS: %llu queries, %llu answers (%llu negative)", q, a, n);
  else snprintf(out, size, ", DNS: %llu queries, %llu answers", q, a);
}

// One thread at a time delivers (the frames keep their order); a thread that finds another at it leaves its frames to that one, which
// looks again after it lets go. No lock of ours is held while the guest's receive function runs (it takes the device's lock, which the
// vCPU that calls br_user_send holds already).
static void drain_to_guest(struct br_user *u)
{
  queued_frame batch[8];
  if (__atomic_exchange_n(&u->draining, true, __ATOMIC_ACQ_REL)) return;
  for (;;) {
    unsigned n = 0;
    pthread_mutex_lock(&u->queue_lock);
    while (u->count && n < 8) { batch[n++] = u->queue[u->head]; u->head = (u->head + 1) % QUEUE_FRAMES; u->count--; }
    pthread_mutex_unlock(&u->queue_lock);
    if (!n) {
      __atomic_store_n(&u->draining, false, __ATOMIC_RELEASE);
      pthread_mutex_lock(&u->queue_lock);
      const bool more = u->count != 0;                                   // one arrived between the last look and the release
      pthread_mutex_unlock(&u->queue_lock);
      if (more && !__atomic_exchange_n(&u->draining, true, __ATOMIC_ACQ_REL)) continue;
      return;
    }
    for (unsigned i = 0; i < n; i++) {
      if (!__atomic_load_n(&u->joined, __ATOMIC_ACQUIRE)) { u->dropped_unjoined++; continue; }
      log_dhcp(u, batch[i].frame, batch[i].length, false);
      count_dns(u, batch[i].frame, batch[i].length, false);
      u->to_guest++;
      if (u->rx) u->rx(u->rx_ctx, batch[i].frame, batch[i].length);
    }
  }
}

// ---- the radio: one open network, joined at once ---------------------------------------------------------
static const uint8_t ap_bssid[6] = { 0x02, 0x4f, 0x53, 0x55, 0x53, 0x01 };

static size_t make_ies(const struct br_user *u, uint8_t *out)
{
  size_t n = 0;
  out[n++] = 0; out[n++] = u->ssid_length; memcpy(out + n, u->ssid, u->ssid_length); n += u->ssid_length;
  static const uint8_t rates[] = { 1, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };     // the 5 GHz set
  memcpy(out + n, rates, sizeof rates); n += sizeof rates;
  return n;
}

static void make_bss(const struct br_user *u, struct ow_bss *bss)
{
  memset(bss, 0, sizeof *bss);
  memcpy(bss->bssid, ap_bssid, 6);
  bss->capability = 0x0401;                // an ESS, short slot time, no privacy: an open network
  bss->freq_mhz = 5180;
  bss->signal_dbm = -40;
  bss->beacon_interval = 100;
  bss->ssid_length = u->ssid_length;
  memcpy(bss->ssid, u->ssid, u->ssid_length);
}

static int user_scan(void *ctx)
{
  struct br_user *u = ctx;
  struct ow_bss bss;
  uint8_t ies[64];
  make_bss(u, &bss);
  br_wifi_scan_add(u->station, &bss, ies, make_ies(u, ies));
  br_wifi_scan_done(u->station, 0);
  return 0;
}

static int user_join(void *ctx, const struct ow_join *j, const br_wifi_bss *bss)
{
  struct br_user *u = ctx;
  const bool ours = j->ssid_length == u->ssid_length && !memcmp(j->ssid, u->ssid, u->ssid_length);
  if (!ours) { br_wifi_join_done(u->station, OW_JOIN_NO_NETWORK, 0); return 0; }
  if (bss) u->current = *bss;
  else {
    // A network iOS remembers is joined without a scan (or after one that ran later than this join's name was taken, the station keeps only
    // the last scan's list): there is no scan entry for it, so the record is made here and handed to the station.
    struct ow_bss made;
    uint8_t ies[64];
    make_bss(u, &made);
    size_t n = make_ies(u, ies);
    made.ie_length = (uint16_t)n;
    br_wifi_station_set_current(u->station, &made, ies, n);
    u->current.bss = made;
    memcpy(u->current.ies, ies, n);
  }
  __atomic_store_n(&u->joined, true, __ATOMIC_RELEASE);
  br_log(1, "wifi: user: the guest joined \"%.*s\" (open, %s key given)", u->ssid_length, u->ssid, j->key_length ? "a" : "no");
  br_wifi_join_done(u->station, OW_JOIN_OK, 0);
  return 0;
}

static int user_leave(void *ctx)
{
  struct br_user *u = ctx;
  if (__atomic_exchange_n(&u->joined, false, __ATOMIC_ACQ_REL)) br_log(1, "wifi: user: the guest left the network");
  return 0;
}

static int user_link(void *ctx, br_wifi_link *out)
{
  struct br_user *u = ctx;
  memset(out, 0, sizeof *out);
  out->reason = 3;
  if (!__atomic_load_n(&u->joined, __ATOMIC_ACQUIRE)) return 0;
  out->up = true;
  out->rssi_dbm = -40;
  out->noise_dbm = -95;
  out->tx_rate_mbps = 433;
  out->freq_mhz = 5180;
  memcpy(out->bssid, ap_bssid, 6);
  return 0;
}

static const br_wifi_radio user_radio = { user_scan, user_join, user_leave, user_link };

static void to_guest_control(void *ctx, const uint8_t *frame, size_t length)
{
  struct br_user *u = ctx;
  if (u->rx) u->rx(u->rx_ctx, frame, length);
}

// ---- the thread that polls libslirp's sockets ------------------------------------------------------
static void *loop(void *arg)
{
  struct br_user *u = arg;
  while (__atomic_load_n(&u->running, __ATOMIC_ACQUIRE)) {
    uint32_t timeout = 1000;               // ms: a look at the timers at least once a second
    pthread_mutex_lock(&u->slirp_lock);
    u->nfds = 0;
    add_poll(u->wake[0], SLIRP_POLL_IN, u);
    slirp_pollfds_fill(u->slirp, &timeout, add_poll, u);
    const int64_t now_ms = now_ns() / 1000000;
    for (unsigned i = 0; i < MAX_TIMERS; i++)
      if (u->timers[i].used && u->timers[i].armed) {
        int64_t left = u->timers[i].at_ms - now_ms;
        if (left < 0) left = 0;
        if ((uint64_t)left < timeout) timeout = (uint32_t)left;
      }
    pthread_mutex_unlock(&u->slirp_lock);
    int ready = poll(u->fds, u->nfds, timeout > 1000 ? 1000 : (int)timeout);
    if (ready > 0 && (u->fds[0].revents & POLLIN)) { char sink[64]; while (read(u->wake[0], sink, sizeof sink) > 0) {} }
    pthread_mutex_lock(&u->slirp_lock);
    slirp_pollfds_poll(u->slirp, ready < 0, get_revents, u);
    const int64_t after_ms = now_ns() / 1000000;
    for (unsigned i = 0; i < MAX_TIMERS; i++)
      if (u->timers[i].used && u->timers[i].armed && u->timers[i].at_ms <= after_ms) {
        u->timers[i].armed = false;
        slirp_handle_timer(u->slirp, u->timers[i].id, u->timers[i].cb_opaque);
      }
    pthread_mutex_unlock(&u->slirp_lock);
    drain_to_guest(u);
    // The proof of traffic in the log: the totals every 30 s while they change.
    static int64_t last_say_ms;
    const uint64_t dns_now = __atomic_load_n(&u->dns_queries, __ATOMIC_RELAXED) + __atomic_load_n(&u->dns_answers, __ATOMIC_RELAXED) +
                             __atomic_load_n(&u->dns_negative, __ATOMIC_RELAXED);
    if (after_ms - last_say_ms >= 30000 && (u->from_guest != u->logged_from || u->to_guest != u->logged_to || dns_now != u->logged_dns)) {
      char dns[96];
      last_say_ms = after_ms;
      u->logged_from = u->from_guest;
      u->logged_to = u->to_guest;
      u->logged_dns = dns_now;
      dns_summary(u, dns, sizeof dns);
      br_log(1, "wifi: user: %llu frames from the guest, %llu to it so far (%llu lost with the guest's ring full)%s", (unsigned long long)u->from_guest,
             (unsigned long long)u->to_guest, (unsigned long long)u->dropped_queue, dns);
    }
    // Names that nothing resolves: said once, with the servers the NAT forwards to (an offline phone is the usual reason)
    const int64_t first_query = __atomic_load_n(&u->dns_first_query_ms, __ATOMIC_RELAXED);
    if (!u->dns_warned && first_query && __atomic_load_n(&u->dns_answers, __ATOMIC_RELAXED) + __atomic_load_n(&u->dns_negative, __ATOMIC_RELAXED) == 0 &&
        __atomic_load_n(&u->dns_queries, __ATOMIC_RELAXED) >= 3 && after_ms - first_query >= 15000) {
      u->dns_warned = true;
      br_log(1, "wifi: user: DNS: the guest asked %llu times in %lld s and nothing answered: the servers the NAT forwards to (%s) do not reply; "
             "is the phone online?", (unsigned long long)__atomic_load_n(&u->dns_queries, __ATOMIC_RELAXED), (long long)((after_ms - first_query) / 1000),
             u->dns_text);
    }
  }
  return NULL;
}

// ---- br_net's face -------------------------------------------------------------------------------
static br_net *user_open(const br_net_config *c, br_net_rx_fn rx, void *ctx)
{
  (void)c;
  if (!the_user) return NULL;
  the_user->rx = rx;
  the_user->rx_ctx = ctx;
  return (br_net *)the_user;
}

bool br_user_available(void) { return true; }

static bool write_resolv(const br_user_config *config, const uint32_t dns[3], unsigned count)
{
  if (!config->resolv_dir) return true;                                // /etc/resolv.conf as it is
  if (snprintf(resolv_path, sizeof resolv_path, "%s/resolv.conf", config->resolv_dir) >= (int)sizeof resolv_path) return false;
  FILE *f = fopen(resolv_path, "w");
  if (!f) { br_log(0, "wifi: user: %s: %s", resolv_path, strerror(errno)); return false; }
  for (unsigned i = 0; i < count; i++) {
    struct in_addr a = { .s_addr = htonl(dns[i]) };
    fprintf(f, "nameserver %s\n", inet_ntoa(a));
  }
  fclose(f);
#ifdef BR_SLIRP_RESOLV_SETTER
  slirp_set_resolv_conf(resolv_path);
#endif
  return true;
}

br_net_open_fn br_user_prepare(const uint8_t mac[6], const br_user_config *config)
{
  if (the_user) return NULL;
  struct br_user *u = calloc(1, sizeof *u);
  if (!u) return NULL;
  u->wake[0] = u->wake[1] = -1;
  memcpy(u->mac, mac, 6);
  const char *ssid = config->ssid[0] ? config->ssid : DEFAULT_SSID;
  u->ssid_length = (uint8_t)(strlen(ssid) > 32 ? 32 : strlen(ssid));
  memcpy(u->ssid, ssid, u->ssid_length);
  pthread_mutex_init(&u->slirp_lock, NULL);
  pthread_mutex_init(&u->queue_lock, NULL);
  u->station = br_wifi_station_create(&user_radio, u, mac, "XX", to_guest_control, u);
  if (!u->station) { free(u); return NULL; }

  uint32_t dns[3] = { config->dns[0], config->dns[1], config->dns[2] };
  unsigned ndns = (dns[0] != 0) + (dns[1] != 0) + (dns[2] != 0);
  bool defaulted = false;
  if (!ndns) { dns[0] = 0x08080808; dns[1] = 0x01010101; ndns = 2; defaulted = true; }
  if (!write_resolv(config, dns, ndns)) { br_wifi_station_destroy(u->station); free(u); return NULL; }
  char servers[64] = "";
  for (unsigned i = 0; i < ndns; i++) {
    struct in_addr a = { .s_addr = htonl(dns[i]) };
    size_t at = strlen(servers);
    snprintf(servers + at, sizeof servers - at, "%s%s", i ? ", " : "", inet_ntoa(a));
  }
  snprintf(u->dns_text, sizeof u->dns_text, "%s%s", servers, defaulted ? ", the defaults: none was given" : "");

  SlirpConfig cfg = { 0 };
  cfg.version = 4;
  cfg.in_enabled = true;
  cfg.vnetwork.s_addr = htonl(0x0a000200);
  cfg.vnetmask.s_addr = htonl(0xffffff00);
  cfg.vhost.s_addr = htonl(0x0a000202);
  cfg.vdhcp_start.s_addr = htonl(0x0a00020f);
  cfg.vnameserver.s_addr = htonl(0x0a000203);
  cfg.disable_host_loopback = !config->allow_loopback;
  static const SlirpCb callbacks = {
    .send_packet = cb_send_packet, .guest_error = cb_guest_error, .clock_get_ns = cb_clock_get_ns, .timer_free = cb_timer_free,
    .timer_mod = cb_timer_mod, .register_poll_fd = cb_register_poll_fd, .unregister_poll_fd = cb_unregister_poll_fd, .notify = cb_notify,
    .timer_new_opaque = cb_timer_new_opaque,
  };
  u->slirp = slirp_new(&cfg, &callbacks, u);
  if (!u->slirp || pipe(u->wake)) {
    br_log(0, "wifi: user: libslirp could not be started: %s", u->slirp ? strerror(errno) : "slirp_new failed");
    if (u->slirp) slirp_cleanup(u->slirp);
    br_wifi_station_destroy(u->station);
    free(u);
    return NULL;
  }
  for (unsigned i = 0; i < 2; i++) { int flags = fcntl(u->wake[i], F_GETFL); (void)fcntl(u->wake[i], F_SETFL, flags | O_NONBLOCK); }
  u->running = true;
  if (pthread_create(&u->thread, NULL, loop, u)) {
    br_log(0, "wifi: user: no thread: %s", strerror(errno));
    slirp_cleanup(u->slirp);
    br_wifi_station_destroy(u->station);
    close(u->wake[0]); close(u->wake[1]);
    free(u);
    return NULL;
  }
  u->thread_on = true;
  the_user = u;
  br_log(1, "wifi: user: a made-up access point \"%s\" (open) and user-mode NAT (libslirp): the guest joins it, gets 10.0.2.15 from DHCP "
         "(router 10.0.2.2, DNS 10.0.2.3 forwarded to %s%s); no root, nothing of the phone's routing is changed", ssid, servers,
         defaulted ? ", the tap path's defaults: none was given" : "");
  return user_open;
}

int br_user_send(br_net *n, const uint8_t *frame, size_t length)
{
  struct br_user *u = (struct br_user *)n;
  if (!u) return -EINVAL;
  // A vCPU may still be sending when the stop path closes the network (the vCPU threads are not joined first): after the close every
  // frame is refused, and libslirp is only entered with its lock held and while it is there. The structure is never freed (the process
  // exits right after the close), so this pointer stays good.
  if (__atomic_load_n(&u->closed, __ATOMIC_ACQUIRE)) return -ESHUTDOWN;
  if (br_wifi_ethertype(frame, length) == BR_WIFI_CONTROL_TYPE) { br_wifi_station_message(u->station, frame, length); return 0; }
  if (!__atomic_load_n(&u->joined, __ATOMIC_ACQUIRE)) { u->dropped_unjoined++; return 0; }     // not on the network: the driver sends nothing then
  if (!br_wifi_to_radio(frame, length, u->mac)) { u->dropped_other++; return 0; }
  u->from_guest++;
  log_dhcp(u, frame, length, true);
  count_dns(u, frame, length, true);
  pthread_mutex_lock(&u->slirp_lock);
  if (!u->slirp) { pthread_mutex_unlock(&u->slirp_lock); return -ESHUTDOWN; }
  slirp_input(u->slirp, frame, (int)length);
  pthread_mutex_unlock(&u->slirp_lock);
  wake_thread(u);                                                        // a new socket may be in libslirp's set now
  drain_to_guest(u);                                                     // ARP and DHCP answers are already queued
  return 0;
}

// What the guest's DNS got so far (the tests; the log says the same in words): queries to port 53, answers from it, negative answers.
void br_user_dns_stats(uint64_t *queries, uint64_t *answers, uint64_t *negative)
{
  const struct br_user *u = the_user;
  *queries = u ? __atomic_load_n(&u->dns_queries, __ATOMIC_RELAXED) : 0;
  *answers = u ? __atomic_load_n(&u->dns_answers, __ATOMIC_RELAXED) : 0;
  *negative = u ? __atomic_load_n(&u->dns_negative, __ATOMIC_RELAXED) : 0;
}

// The stop: the thread ends, libslirp's sockets close. Nothing the other threads may still point at is freed or closed (the structure, the
// station, the wake pipe): a vCPU in br_user_send finds `closed` or a NULL libslirp and leaves. The process ends right after.
void br_user_close(void)
{
  struct br_user *u = the_user;
  if (!u) return;
  __atomic_store_n(&u->closed, true, __ATOMIC_RELEASE);
  __atomic_store_n(&u->running, false, __ATOMIC_RELEASE);
  wake_thread(u);
  if (u->thread_on) pthread_join(u->thread, NULL);
  u->thread_on = false;
  char dns[96];
  dns_summary(u, dns, sizeof dns);
  br_log(1, "wifi: user: closed: %llu frames from the guest, %llu to it (%llu not on the network, %llu refused, %llu lost with the guest's ring full)%s",
         (unsigned long long)u->from_guest, (unsigned long long)u->to_guest, (unsigned long long)u->dropped_unjoined,
         (unsigned long long)u->dropped_other, (unsigned long long)u->dropped_queue, dns);
  pthread_mutex_lock(&u->slirp_lock);
  if (u->slirp) slirp_cleanup(u->slirp);
  u->slirp = NULL;
  pthread_mutex_unlock(&u->slirp_lock);
  the_user = NULL;
}
#endif
