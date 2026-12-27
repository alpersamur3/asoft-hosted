// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "celldata.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef PACKET_IGNORE_OUTGOING
#define PACKET_IGNORE_OUTGOING 23
#endif
#define RETRY_SECONDS 5

struct unit {
  int fd;                         // -1: not open
  int ifindex;                    // 0: the test hook's socket, plain send and recv
  time_t tried;                   // the last failed open
  bool said_big;
};
struct br_celldata {
  br_celldata_config cfg;
  br_cd_send_fn send;
  void *ctx;
  pthread_mutex_t lock;
  pthread_t thr;
  bool started, stop;
  int wake[2];
  struct unit unit[BR_CD_UNITS];
  br_cd_stats stats;
};

#define LOG(c, ...) do { if ((c)->cfg.log) { fprintf((c)->cfg.log, "celldata: " __VA_ARGS__); fputc('\n', (c)->cfg.log); fflush((c)->cfg.log); } } while (0)

// The netdev's packet socket. The phone's own stack is kept off the link first: no IPv6 of its own there (it would ask for
// a router and take addresses of the guest's prefix), and no receive offload (the tap would see coalesced packets larger
// than a message of the bridge).
static int open_netdev(br_celldata *c, unsigned unit, int *ifindex)
{
  char name[IFNAMSIZ], path[96];
  snprintf(name, sizeof name, "rmnet_data%u", c->cfg.first_netdev + unit);
  int idx = (int)if_nametoindex(name);
  if (!idx) { LOG(c, "pdp_ip%u: no netdev %s", unit, name); return -1; }
  snprintf(path, sizeof path, "/proc/sys/net/ipv6/conf/%s/disable_ipv6", name);
  int s = open(path, O_WRONLY | O_CLOEXEC);
  bool v6_off = false;
  if (s >= 0) { v6_off = write(s, "1", 1) == 1; close(s); }
  int fd = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(ETH_P_ALL));
  if (fd < 0) { LOG(c, "pdp_ip%u: no packet socket (errno %d)", unit, errno); return -1; }
  struct sockaddr_ll ll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = idx };
  if (bind(fd, (struct sockaddr *)&ll, sizeof ll)) { LOG(c, "pdp_ip%u: bind to %s failed (errno %d)", unit, name, errno); close(fd); return -1; }
  int one = 1;
  bool quiet = !setsockopt(fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one, sizeof one);
  struct ifreq ifr;
  memset(&ifr, 0, sizeof ifr);
  snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", name);
  struct ethtool_value gro = { .cmd = ETHTOOL_SGRO, .data = 0 };
  ifr.ifr_data = (void *)&gro;
  bool gro_off = !ioctl(fd, SIOCETHTOOL, &ifr);
  memset(&ifr.ifr_ifru, 0, sizeof ifr.ifr_ifru);
  bool up = false;
  if (!ioctl(fd, SIOCGIFFLAGS, &ifr)) {
    up = ifr.ifr_flags & IFF_UP;
    if (!up) { ifr.ifr_flags |= IFF_UP; up = !ioctl(fd, SIOCSIFFLAGS, &ifr); }
  }
  LOG(c, "pdp_ip%u: %s (ifindex %d) open: link %s, the phone's IPv6 %s, receive offload %s%s", unit, name, idx, up ? "up" : "DOWN", v6_off ? "off" : "left on",
      gro_off ? "off" : "left on", quiet ? "" : ", own packets filtered here");
  *ifindex = idx;
  return fd;
}

// Called with the lock held. The unit's socket, or -1.
static int unit_fd(br_celldata *c, unsigned unit)
{
  struct unit *u = &c->unit[unit];
  if (u->fd >= 0) return u->fd;
  time_t now = time(NULL);
  if (u->tried && now - u->tried < RETRY_SECONDS) return -1;
  int idx = 0;
  int fd = c->cfg.open_unit ? c->cfg.open_unit(c->cfg.open_ctx, unit) : open_netdev(c, unit, &idx);
  if (fd < 0) { u->tried = now ? now : 1; return -1; }
  if (c->cfg.open_unit) (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);      // the reader drains it
  u->fd = fd;
  u->ifindex = idx;
  u->tried = 0;
  c->stats.opened++;
  char x = 'w';
  (void)!write(c->wake[1], &x, 1);          // the reader takes the new socket into its set
  return fd;
}

void br_celldata_from_guest(br_celldata *c, unsigned unit, const uint8_t *packet, size_t length)
{
  if (unit >= BR_CD_UNITS || !length) { __atomic_add_fetch(&c->stats.dropped_to_modem, 1, __ATOMIC_RELAXED); return; }
  pthread_mutex_lock(&c->lock);
  int fd = unit_fd(c, unit), idx = c->unit[unit].ifindex;
  pthread_mutex_unlock(&c->lock);
  ssize_t rc = -1;
  if (fd >= 0 && idx) {
    struct sockaddr_ll ll = { .sll_family = AF_PACKET, .sll_protocol = htons((packet[0] >> 4) == 6 ? ETH_P_IPV6 : ETH_P_IP), .sll_ifindex = idx };
    rc = sendto(fd, packet, length, 0, (struct sockaddr *)&ll, sizeof ll);
  } else if (fd >= 0) rc = send(fd, packet, length, 0);
  __atomic_add_fetch(rc == (ssize_t)length ? &c->stats.to_modem : &c->stats.dropped_to_modem, 1, __ATOMIC_RELAXED);
}

static void *reader(void *arg)
{
  br_celldata *c = arg;
  uint8_t buf[65536];
  for (;;) {
    struct pollfd pf[1 + BR_CD_UNITS];
    unsigned which[1 + BR_CD_UNITS], n = 1;
    pf[0] = (struct pollfd){ .fd = c->wake[0], .events = POLLIN };
    pthread_mutex_lock(&c->lock);
    bool stop = c->stop;
    for (unsigned u = 0; u < BR_CD_UNITS; u++) if (c->unit[u].fd >= 0) { pf[n] = (struct pollfd){ .fd = c->unit[u].fd, .events = POLLIN }; which[n++] = u; }
    pthread_mutex_unlock(&c->lock);
    if (stop) break;
    if (poll(pf, n, -1) < 0) { if (errno == EINTR) continue; break; }
    if (pf[0].revents) { char x[16]; (void)!read(c->wake[0], x, sizeof x); }
    for (unsigned i = 1; i < n; i++) {
      if (!(pf[i].revents & POLLIN)) continue;
      struct unit *u = &c->unit[which[i]];
      for (int k = 0; k < 64; k++) {
        struct sockaddr_ll from;
        socklen_t fl = sizeof from;
        memset(&from, 0, sizeof from);
        ssize_t got = recvfrom(pf[i].fd, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (got <= 0) break;
        if (u->ifindex && from.sll_pkttype == PACKET_OUTGOING) continue;
        if ((size_t)got > BR_CD_MAX_PACKET) {
          __atomic_add_fetch(&c->stats.dropped_to_guest, 1, __ATOMIC_RELAXED);
          if (!u->said_big) { u->said_big = true; LOG(c, "pdp_ip%u: a packet of %zd bytes from the modem link is larger than a bridge message: dropped (said once)", which[i], got); }
          continue;
        }
        __atomic_add_fetch(&c->stats.to_guest, 1, __ATOMIC_RELAXED);
        c->send(c->ctx, which[i], buf, (size_t)got);
      }
    }
  }
  return NULL;
}

br_celldata *br_celldata_create(const br_celldata_config *cfg, br_cd_send_fn send, void *ctx)
{
  if (!cfg || !send) return NULL;
  br_celldata *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  c->cfg = *cfg;
  c->send = send;
  c->ctx = ctx;
  for (unsigned u = 0; u < BR_CD_UNITS; u++) c->unit[u].fd = -1;
  pthread_mutex_init(&c->lock, NULL);
  if (pipe2(c->wake, O_CLOEXEC | O_NONBLOCK) || pthread_create(&c->thr, NULL, reader, c)) {
    if (c->wake[0] > 0) { close(c->wake[0]); close(c->wake[1]); }
    pthread_mutex_destroy(&c->lock);
    free(c);
    return NULL;
  }
  c->started = true;
  return c;
}

void br_celldata_stats(br_celldata *c, br_cd_stats *out)
{
  pthread_mutex_lock(&c->lock);
  *out = c->stats;
  pthread_mutex_unlock(&c->lock);
}

void br_celldata_destroy(br_celldata *c)
{
  if (!c) return;
  pthread_mutex_lock(&c->lock);
  c->stop = true;
  pthread_mutex_unlock(&c->lock);
  char x = 'q';
  (void)!write(c->wake[1], &x, 1);
  pthread_join(c->thr, NULL);
  LOG(c, "closed: %llu packets to the modem link, %llu to the guest, dropped %llu / %llu", (unsigned long long)c->stats.to_modem, (unsigned long long)c->stats.to_guest,
      (unsigned long long)c->stats.dropped_to_modem, (unsigned long long)c->stats.dropped_to_guest);
  for (unsigned u = 0; u < BR_CD_UNITS; u++) if (c->unit[u].fd >= 0) close(c->unit[u].fd);
  close(c->wake[0]);
  close(c->wake[1]);
  pthread_mutex_destroy(&c->lock);
  free(c);
}
