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
#include <linux/virtio_net.h>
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
  bool vnet;                      // each packet behind a struct virtio_net_hdr (PACKET_VNET_HDR), both ways
  time_t tried;                   // the last failed open
  bool said_big, said_csum, said_split_tcp, said_split_udp, said_unreadable;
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
// than a message of the bridge; the IPA coalesces anyway, see br_cd_split). SOCK_RAW: rmnet has no link header, so the
// packets are the same as SOCK_DGRAM's, and only SOCK_RAW takes PACKET_VNET_HDR, which gives the size of the packets a
// coalesced one was made of (gso_size).
static int open_netdev(br_celldata *c, unsigned unit, int *ifindex, bool *vnet)
{
  char name[IFNAMSIZ], path[96];
  snprintf(name, sizeof name, "rmnet_data%u", c->cfg.first_netdev + unit);
  int idx = (int)if_nametoindex(name);
  if (!idx) { LOG(c, "pdp_ip%u: no netdev %s", unit, name); return -1; }
  snprintf(path, sizeof path, "/proc/sys/net/ipv6/conf/%s/disable_ipv6", name);
  int s = open(path, O_WRONLY | O_CLOEXEC);
  bool v6_off = false;
  if (s >= 0) { v6_off = write(s, "1", 1) == 1; close(s); }
  int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, htons(ETH_P_ALL));
  if (fd < 0) { LOG(c, "pdp_ip%u: no packet socket (errno %d)", unit, errno); return -1; }
  int one = 1;
  *vnet = !setsockopt(fd, SOL_PACKET, PACKET_VNET_HDR, &one, sizeof one);
  if (!*vnet) LOG(c, "pdp_ip%u: no PACKET_VNET_HDR (errno %d): coalesced TCP cut to the MTU, coalesced UDP passed whole", unit, errno);
  struct sockaddr_ll ll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = idx };
  if (bind(fd, (struct sockaddr *)&ll, sizeof ll)) { LOG(c, "pdp_ip%u: bind to %s failed (errno %d)", unit, name, errno); close(fd); return -1; }
  bool quiet = !setsockopt(fd, SOL_PACKET, PACKET_IGNORE_OUTGOING, &one, sizeof one);
  // Each packet's checksum state (tpacket_auxdata.tp_status): the reader completes what Linux took unchecked.
  if (setsockopt(fd, SOL_PACKET, PACKET_AUXDATA, &one, sizeof one))
    LOG(c, "pdp_ip%u: no PACKET_AUXDATA (errno %d): checksums pass as they come", unit, errno);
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
  LOG(c, "pdp_ip%u: %s (ifindex %d) open: link %s, the phone's IPv6 %s, receive offload %s, coalesced packets' sizes %s%s", unit, name, idx,
      up ? "up" : "DOWN", v6_off ? "off" : "left on", gro_off ? "off" : "left on", *vnet ? "from the kernel" : "unknown",
      quiet ? "" : ", own packets filtered here");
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
  bool vnet = false;
  int fd = c->cfg.open_unit ? c->cfg.open_unit(c->cfg.open_ctx, unit) : open_netdev(c, unit, &idx, &vnet);
  if (fd < 0) { u->tried = now ? now : 1; return -1; }
  if (c->cfg.open_unit) (void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);      // the reader drains it
  u->fd = fd;
  u->ifindex = idx;
  u->vnet = vnet;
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
  bool vnet = c->unit[unit].vnet;
  pthread_mutex_unlock(&c->lock);
  ssize_t rc = -1;
  if (fd >= 0 && idx) {
    struct sockaddr_ll ll = { .sll_family = AF_PACKET, .sll_protocol = htons((packet[0] >> 4) == 6 ? ETH_P_IPV6 : ETH_P_IP), .sll_ifindex = idx };
    struct virtio_net_hdr vh;                 // no offload asked: the guest's checksums are made
    memset(&vh, 0, sizeof vh);
    struct iovec iov[2] = { { &vh, sizeof vh }, { (void *)packet, length } };
    struct msghdr mh = { .msg_name = &ll, .msg_namelen = sizeof ll, .msg_iov = vnet ? iov : iov + 1, .msg_iovlen = vnet ? 2 : 1 };
    rc = sendmsg(fd, &mh, 0);
    if (vnet && rc >= (ssize_t)sizeof vh) rc -= (ssize_t)sizeof vh;
  } else if (fd >= 0) rc = send(fd, packet, length, 0);
  __atomic_add_fetch(rc == (ssize_t)length ? &c->stats.to_modem : &c->stats.dropped_to_modem, 1, __ATOMIC_RELAXED);
}

// The modem link hands Linux packets whose TCP or UDP checksum nobody checked: Qualcomm's rmnet driver marks what the IPA
// (the modem's data path) verified, and rewrites the checksum field of the packets it takes apart to the pseudo-header sum
// alone (CHECKSUM_PARTIAL, the form of a packet still to be sent), which Linux accepts without looking. The guest's stack
// checks every packet and drops these. On the S25 Ultra every DNS answer on rmnet_data7 came with its pseudo-header sum
// (0x1c2b where the modem's frame on rmnet_ipa0 had the right 0xf28c) and iOS's mDNSResponder got none of its 1000-2000
// answers a session, so nothing reached the internet (2026-11-18). The packet socket says which packets these are
// (TP_STATUS_CSUMNOTREADY, TP_STATUS_CSUM_VALID); their checksum is computed here.
static uint32_t sum16(const uint8_t *p, size_t n, uint32_t s)
{
  for (; n > 1; p += 2, n -= 2) s += (uint32_t)p[0] << 8 | p[1];
  if (n) s += (uint32_t)p[0] << 8;
  return s;
}

int br_cd_complete_checksum(uint8_t *p, size_t length)
{
  size_t l4, l4len;
  unsigned proto;
  uint32_t s;
  if (length >= 20 && p[0] >> 4 == 4) {
    size_t ihl = (size_t)(p[0] & 15) * 4, total = (size_t)p[2] << 8 | p[3];
    if (ihl < 20 || total < ihl || total > length) return 0;
    if (((unsigned)p[6] << 8 | p[7]) & 0x3fff) return 0;        // a fragment: the checksum covers the whole datagram
    proto = p[9];
    l4 = ihl;
    l4len = total - ihl;
    s = sum16(p + 12, 8, 0);                                    // source and destination
  } else if (length >= 40 && p[0] >> 4 == 6) {
    size_t payload = (size_t)p[4] << 8 | p[5];
    if (40 + payload > length) return 0;
    proto = p[6];                                               // an extension header in between: not done here
    l4 = 40;
    l4len = payload;
    s = sum16(p + 8, 32, 0);
  } else {
    return 0;
  }
  size_t at;
  if (proto == 6 && l4len >= 20) at = l4 + 16;
  else if (proto == 17 && l4len >= 8) at = l4 + 6;
  else return 0;
  s += proto + (uint32_t)(l4len >> 16) + (uint32_t)(l4len & 0xffff);
  p[at] = p[at + 1] = 0;
  s = sum16(p + l4, l4len, s);
  while (s >> 16) s = (s & 0xffff) + (s >> 16);
  uint16_t sum = (uint16_t)~s;
  if (proto == 17 && sum == 0) sum = 0xffff;                    // UDP's 0 means "no checksum"
  p[at] = (uint8_t)(sum >> 8);
  p[at + 1] = (uint8_t)sum;
  return 1;
}

// The IPA also coalesces a flow's packets into one (receive side coalescing in the modem's data path, whatever the netdev's
// GRO says), handed to Linux as a GSO packet: on the S25 Ultra 1219 of 1592 TCP packets in 30 s on rmnet_data7 were 2 to 6
// segments of 1388 bytes in one, up to 8380 bytes (2026-11-18 12:03), and QUIC's datagrams (UDP 443) came 2 to 5 of 1280
// in one, up to 6428 bytes (12:31). Those above a bridge message (4084) were dropped, the others reached a guest whose link
// MTU is 1500, and a UDP one as one datagram QUIC cannot read. They are cut back here, as Linux's GSO would before sending.
unsigned br_cd_split(const uint8_t *p, size_t length, size_t mtu, size_t gso_size, br_cd_segment_fn emit, void *ctx)
{
  size_t l3, total;
  unsigned proto;
  bool v4;
  if (length >= 20 && p[0] >> 4 == 4) {
    v4 = true;
    l3 = (size_t)(p[0] & 15) * 4;
    total = (size_t)p[2] << 8 | p[3];
    proto = p[9];
    if (l3 < 20 || total < l3 || total > length) return 0;
    if (((unsigned)p[6] << 8 | p[7]) & 0x3fff) return 0;
  } else if (length >= 40 && p[0] >> 4 == 6) {
    v4 = false;
    l3 = 40;
    total = 40 + ((size_t)p[4] << 8 | p[5]);
    proto = p[6];
    if (total > length) return 0;
  } else {
    return 0;
  }
  if (mtu > BR_CD_MAX_PACKET) return 0;
  size_t hdr, chunk;
  uint8_t flags = 0;
  if (proto == 6) {
    if (total - l3 < 20) return 0;
    hdr = l3 + (size_t)(p[l3 + 12] >> 4) * 4;
    flags = p[l3 + 13];
    if (hdr < l3 + 20 || hdr > total || mtu <= hdr || (flags & 0x20)) return 0;      // URG: its pointer is not moved here
    if (gso_size && hdr + gso_size <= mtu && total - hdr > gso_size) {
      chunk = gso_size;
    } else if (total > mtu) {
      // The fewest pieces, of even size: the IPA's 2-6 segments of 1388 under 1448 a piece come back as they were sent.
      const size_t most = mtu - hdr, pieces = (total - hdr + most - 1) / most;
      chunk = (total - hdr + pieces - 1) / pieces;
    } else {
      return 0;
    }
  } else if (proto == 17) {
    if (!gso_size || total - l3 < 8) return 0;
    hdr = l3 + 8;
    if (total - hdr <= gso_size || hdr + gso_size > BR_CD_MAX_PACKET) return 0;
    chunk = gso_size;
  } else {
    return 0;
  }
  const size_t payload = total - hdr;
  const uint32_t seq = proto == 6 ? (uint32_t)p[l3 + 4] << 24 | (uint32_t)p[l3 + 5] << 16 | (uint32_t)p[l3 + 6] << 8 | p[l3 + 7] : 0;
  const unsigned id = v4 ? (unsigned)p[4] << 8 | p[5] : 0;
  uint8_t seg[BR_CD_MAX_PACKET];
  unsigned n = 0;
  for (size_t off = 0; off < payload; off += chunk, n++) {
    const size_t take = payload - off < chunk ? payload - off : chunk, len = hdr + take;
    const bool last = off + take == payload;
    memcpy(seg, p, hdr);
    memcpy(seg + hdr, p + hdr + off, take);
    if (v4) {
      seg[2] = (uint8_t)(len >> 8);
      seg[3] = (uint8_t)len;
      seg[4] = (uint8_t)((id + n) >> 8);
      seg[5] = (uint8_t)(id + n);
      seg[10] = seg[11] = 0;
      uint32_t s = sum16(seg, l3, 0);
      while (s >> 16) s = (s & 0xffff) + (s >> 16);
      seg[10] = (uint8_t)(~s >> 8);
      seg[11] = (uint8_t)~s;
    } else {
      seg[4] = (uint8_t)((len - 40) >> 8);
      seg[5] = (uint8_t)(len - 40);
    }
    if (proto == 6) {
      const uint32_t s = seq + (uint32_t)off;
      seg[l3 + 4] = (uint8_t)(s >> 24);
      seg[l3 + 5] = (uint8_t)(s >> 16);
      seg[l3 + 6] = (uint8_t)(s >> 8);
      seg[l3 + 7] = (uint8_t)s;
      uint8_t f = flags;
      if (!last) f &= (uint8_t)~0x09;         // FIN, PSH
      if (n) f &= (uint8_t)~0x80;             // CWR
      seg[l3 + 13] = f;
    } else {
      seg[l3 + 4] = (uint8_t)((8 + take) >> 8);
      seg[l3 + 5] = (uint8_t)(8 + take);
    }
    (void)br_cd_complete_checksum(seg, len);
    emit(ctx, seg, len);
  }
  return n;
}

struct to_guest { br_celldata *c; unsigned unit; };
static void segment_to_guest(void *ctx, const uint8_t *segment, size_t length)
{
  struct to_guest *t = ctx;
  __atomic_add_fetch(&t->c->stats.to_guest, 1, __ATOMIC_RELAXED);
  t->c->send(t->c->ctx, t->unit, segment, length);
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
        memset(&from, 0, sizeof from);
        union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(struct tpacket_auxdata))]; } ctl;
        struct virtio_net_hdr vh;
        memset(&vh, 0, sizeof vh);
        struct iovec iov[2] = { { &vh, sizeof vh }, { buf, sizeof buf } };
        struct msghdr mh = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = u->vnet ? iov : iov + 1,
                             .msg_iovlen = u->vnet ? 2 : 1, .msg_control = &ctl, .msg_controllen = sizeof ctl };
        ssize_t got = recvmsg(pf[i].fd, &mh, 0);
        if (got < 0 && errno == EINVAL && u->vnet) {
          // The kernel had no virtio_net_hdr for it (a GSO type virtio has no name for): the packet is gone.
          __atomic_add_fetch(&c->stats.unreadable, 1, __ATOMIC_RELAXED);
          if (!u->said_unreadable) { u->said_unreadable = true; LOG(c, "pdp_ip%u: a packet the kernel could not describe (EINVAL): lost (said once)", which[i]); }
          continue;
        }
        if (got <= 0) break;
        if (u->vnet) {
          if (got < (ssize_t)sizeof vh) continue;
          got -= (ssize_t)sizeof vh;
        }
        if (u->ifindex && from.sll_pkttype == PACKET_OUTGOING) continue;
        uint32_t status = 0;
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm))
          if (cm->cmsg_level == SOL_PACKET && cm->cmsg_type == PACKET_AUXDATA && cm->cmsg_len >= CMSG_LEN(sizeof(struct tpacket_auxdata))) {
            struct tpacket_auxdata aux;
            memcpy(&aux, CMSG_DATA(cm), sizeof aux);
            status = aux.tp_status;
          }
        // Coalesced packets: cut back (the pieces get checksums of their own, so only packets Linux took unchecked).
        const size_t gso = vh.gso_type != VIRTIO_NET_HDR_GSO_NONE ? vh.gso_size : 0;
        if (status & (TP_STATUS_CSUMNOTREADY | TP_STATUS_CSUM_VALID)) {
          struct to_guest t = { c, which[i] };
          unsigned pieces = br_cd_split(buf, (size_t)got, BR_CD_GUEST_MTU, gso, segment_to_guest, &t);
          if (pieces) {
            __atomic_add_fetch(&c->stats.split, 1, __ATOMIC_RELAXED);
            const bool v4 = buf[0] >> 4 == 4, udp = (v4 ? buf[9] : buf[6]) == 17;
            bool *said = udp ? &u->said_split_udp : &u->said_split_tcp;
            if (!*said) {
              *said = true;
              LOG(c, "pdp_ip%u: the modem link coalesces %s (a packet of %zd bytes, %s %zu): cut into %u for the guest (said once)", which[i],
                  udp ? "UDP datagrams" : "TCP segments", got, gso ? "the kernel's segment size" : "no segment size given, at most", gso ? gso : (size_t)BR_CD_GUEST_MTU,
                  pieces);
            }
            continue;
          }
        }
        if ((size_t)got > BR_CD_MAX_PACKET) {
          __atomic_add_fetch(&c->stats.dropped_to_guest, 1, __ATOMIC_RELAXED);
          if (!u->said_big) { u->said_big = true; LOG(c, "pdp_ip%u: a packet of %zd bytes from the modem link is larger than a bridge message: dropped (said once)", which[i], got); }
          continue;
        }
        if ((status & (TP_STATUS_CSUMNOTREADY | TP_STATUS_CSUM_VALID)) && br_cd_complete_checksum(buf, (size_t)got)) {
          __atomic_add_fetch(&c->stats.checksums_completed, 1, __ATOMIC_RELAXED);
          if (!u->said_csum) {
            u->said_csum = true;
            LOG(c, "pdp_ip%u: the modem link hands packets with their checksum %s: completed here for the guest (said once)", which[i],
                status & TP_STATUS_CSUMNOTREADY ? "left to the receiver (CHECKSUM_PARTIAL)" : "unchecked by Linux (verified by the modem)");
          }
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
  LOG(c, "closed: %llu packets to the modem link, %llu to the guest (%llu with their checksum completed here, %llu coalesced packets cut), dropped %llu / %llu, %llu unreadable",
      (unsigned long long)c->stats.to_modem, (unsigned long long)c->stats.to_guest, (unsigned long long)c->stats.checksums_completed,
      (unsigned long long)c->stats.split,
      (unsigned long long)c->stats.dropped_to_modem, (unsigned long long)c->stats.dropped_to_guest, (unsigned long long)c->stats.unreadable);
  for (unsigned u = 0; u < BR_CD_UNITS; u++) if (c->unit[u].fd >= 0) close(c->unit[u].fd);
  close(c->wake[0]);
  close(c->wake[1]);
  pthread_mutex_destroy(&c->lock);
  free(c);
}
