// SPDX-License-Identifier: MIT
// rtnetlink for a data call's interface, with no shelling out (netcfg.c): the rmnet mux id, link up/down and MTU, an IPv4
// address, a default route in a table of our own and a rule that sends one interface's own traffic (SO_BINDTODEVICE, ping -I) there.
#ifndef ASOFT_BRIDGES_NETCFG_H
#define ASOFT_BRIDGES_NETCFG_H
#include <stddef.h>
#include <stdint.h>

// Pure: the rmnet mux id (IFLA_RMNET_MUX_ID inside IFLA_LINKINFO / IFLA_INFO_DATA) of an RTM_NEWLINK message; -1 when absent.
int nc_parse_mux_id(const void *msg, size_t length);
int nc_mux_id(const char *ifname);                       // the link's mux id, or -errno / -1
int nc_ifindex(const char *ifname);
int nc_link_set(int ifindex, int up, int mtu);           // mtu 0: unchanged
int nc_addr4(int ifindex, int add, uint32_t addr_host_order, int prefix);
int nc_route4_default(int ifindex, int add, uint32_t gateway_host_order, int table);   // gateway 0: on-link
int nc_rule_oif(const char *ifname, int add, int table, int priority);
#endif
