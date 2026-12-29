// SPDX-License-Identifier: MIT
// rtnetlink for a data call's interface (netcfg.h).
#define _GNU_SOURCE
#include "netcfg.h"
#include <errno.h>
#include <string.h>
#ifdef __linux__
#include <arpa/inet.h>
#include <linux/fib_rules.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

static int nl_open(void)
{
  int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
  if (fd < 0) return -errno;
  struct sockaddr_nl sa = { .nl_family = AF_NETLINK };
  if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) { int e = errno; close(fd); return -e; }
  return fd;
}

typedef struct { uint8_t b[512]; struct nlmsghdr *h; } nlm;
static void nlm_begin(nlm *m, uint16_t type, uint16_t flags, const void *body, size_t body_len)
{
  memset(m, 0, sizeof *m);
  m->h = (struct nlmsghdr *)m->b;
  m->h->nlmsg_type = type;
  m->h->nlmsg_flags = (uint16_t)(NLM_F_REQUEST | NLM_F_ACK | flags);
  m->h->nlmsg_seq = 1;
  memcpy(m->b + NLMSG_HDRLEN, body, body_len);
  m->h->nlmsg_len = (uint32_t)(NLMSG_HDRLEN + NLMSG_ALIGN(body_len));
}
static void nlm_attr(nlm *m, uint16_t type, const void *v, size_t n)
{
  struct rtattr *a = (struct rtattr *)(m->b + m->h->nlmsg_len);
  a->rta_type = type;
  a->rta_len = (uint16_t)RTA_LENGTH(n);
  if (n) memcpy(RTA_DATA(a), v, n);
  m->h->nlmsg_len += RTA_ALIGN(a->rta_len);
}
static void nlm_u32(nlm *m, uint16_t type, uint32_t v) { nlm_attr(m, type, &v, 4); }

// Sends and waits for the ACK: 0 or -errno.
static int nl_do(nlm *m)
{
  int fd = nl_open();
  if (fd < 0) return fd;
  int rc = send(fd, m->b, m->h->nlmsg_len, 0) < 0 ? -errno : 0;
  while (!rc) {
    uint8_t buf[4096];
    ssize_t n = recv(fd, buf, sizeof buf, 0);
    if (n < 0) { rc = -errno; break; }
    for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (uint32_t)n); h = NLMSG_NEXT(h, n))
      if (h->nlmsg_type == NLMSG_ERROR) { rc = ((struct nlmsgerr *)NLMSG_DATA(h))->error; goto out; }
  }
out:
  close(fd);
  return rc;
}
#endif

// ---- pure ----
int nc_parse_mux_id(const void *msg, size_t length)
{
  const uint8_t *p = msg;
  if (length < 16 + 16) return -1;
  int mux = -1;
  // The attributes after the nlmsghdr and ifinfomsg: IFLA_LINKINFO (18) holding IFLA_INFO_DATA (2) holding IFLA_RMNET_MUX_ID (1).
  struct { size_t at, end; } st[3];
  int depth = 0;
  st[0].at = 32;
  st[0].end = length;
  while (depth >= 0) {
    if (st[depth].at + 4 > st[depth].end) { depth--; continue; }
    size_t at = st[depth].at;
    unsigned len = (unsigned)(p[at] | p[at + 1] << 8), type = (unsigned)(p[at + 2] | p[at + 3] << 8) & 0x3fffu;
    if (len < 4 || at + len > st[depth].end) { depth--; continue; }
    st[depth].at = at + ((len + 3u) & ~3u);
    if (depth == 0 && type == 18) { st[1].at = at + 4; st[1].end = at + len; depth = 1; }
    else if (depth == 1 && type == 2) { st[2].at = at + 4; st[2].end = at + len; depth = 2; }
    else if (depth == 2 && type == 1 && len >= 6) mux = p[at + 4] | p[at + 5] << 8;
  }
  return mux;
}

#ifdef __linux__
int nc_ifindex(const char *ifname) { int i = (int)if_nametoindex(ifname); return i ? i : -ENODEV; }

int nc_mux_id(const char *ifname)
{
  int fd = nl_open();
  if (fd < 0) return fd;
  struct ifinfomsg ifi = { .ifi_family = AF_UNSPEC };
  nlm m;
  nlm_begin(&m, RTM_GETLINK, 0, &ifi, sizeof ifi);
  nlm_attr(&m, IFLA_IFNAME, ifname, strlen(ifname) + 1);
  int mux = -1;
  if (send(fd, m.b, m.h->nlmsg_len, 0) >= 0) {
    uint8_t buf[8192];
    ssize_t n = recv(fd, buf, sizeof buf, 0);
    if (n > 0 && ((struct nlmsghdr *)buf)->nlmsg_type == RTM_NEWLINK) mux = nc_parse_mux_id(buf, (size_t)n);
  }
  close(fd);
  return mux;
}

int nc_link_set(int ifindex, int up, int mtu)
{
  struct ifinfomsg ifi = { .ifi_family = AF_UNSPEC, .ifi_index = ifindex, .ifi_flags = up ? IFF_UP : 0, .ifi_change = IFF_UP };
  nlm m;
  nlm_begin(&m, RTM_NEWLINK, 0, &ifi, sizeof ifi);
  if (mtu) nlm_u32(&m, IFLA_MTU, (uint32_t)mtu);
  return nl_do(&m);
}

int nc_addr4(int ifindex, int add, uint32_t a, int prefix)
{
  struct ifaddrmsg ifa = { .ifa_family = AF_INET, .ifa_prefixlen = (uint8_t)prefix, .ifa_scope = RT_SCOPE_UNIVERSE, .ifa_index = (uint32_t)ifindex };
  nlm m;
  nlm_begin(&m, add ? RTM_NEWADDR : RTM_DELADDR, add ? NLM_F_CREATE | NLM_F_EXCL : 0, &ifa, sizeof ifa);
  uint32_t n = htonl(a);
  nlm_attr(&m, IFA_LOCAL, &n, 4);
  nlm_attr(&m, IFA_ADDRESS, &n, 4);
  return nl_do(&m);
}

int nc_route4_default(int ifindex, int add, uint32_t gw, int table)
{
  struct rtmsg r = { .rtm_family = AF_INET, .rtm_table = RT_TABLE_UNSPEC, .rtm_protocol = RTPROT_STATIC, .rtm_scope = gw ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK,
                     .rtm_type = RTN_UNICAST, .rtm_flags = gw ? RTNH_F_ONLINK : 0 };
  nlm m;
  nlm_begin(&m, add ? RTM_NEWROUTE : RTM_DELROUTE, add ? NLM_F_CREATE | NLM_F_EXCL : 0, &r, sizeof r);
  nlm_u32(&m, RTA_TABLE, (uint32_t)table);
  nlm_u32(&m, RTA_OIF, (uint32_t)ifindex);
  if (gw) { uint32_t n = htonl(gw); nlm_attr(&m, RTA_GATEWAY, &n, 4); }
  return nl_do(&m);
}

int nc_rule_oif(const char *ifname, int add, int table, int priority)
{
  struct fib_rule_hdr f = { .family = AF_INET, .action = FR_ACT_TO_TBL, .table = RT_TABLE_UNSPEC };
  nlm m;
  nlm_begin(&m, add ? RTM_NEWRULE : RTM_DELRULE, add ? NLM_F_CREATE | NLM_F_EXCL : 0, &f, sizeof f);
  nlm_attr(&m, FRA_OIFNAME, ifname, strlen(ifname) + 1);
  nlm_u32(&m, FRA_PRIORITY, (uint32_t)priority);
  nlm_u32(&m, FRA_TABLE, (uint32_t)table);
  return nl_do(&m);
}
#else
int nc_ifindex(const char *n) { (void)n; return -ENOSYS; }
int nc_mux_id(const char *n) { (void)n; return -ENOSYS; }
int nc_link_set(int a, int b, int c) { (void)a; (void)b; (void)c; return -ENOSYS; }
int nc_addr4(int a, int b, uint32_t c, int d) { (void)a; (void)b; (void)c; (void)d; return -ENOSYS; }
int nc_route4_default(int a, int b, uint32_t c, int d) { (void)a; (void)b; (void)c; (void)d; return -ENOSYS; }
int nc_rule_oif(const char *n, int a, int b, int c) { (void)n; (void)a; (void)b; (void)c; return -ENOSYS; }
#endif
