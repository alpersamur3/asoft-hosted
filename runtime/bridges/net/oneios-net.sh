#!/system/bin/sh
# Routes the guest's tap through the phone's active network (IPv4 NAT). Root only; One UI's own
# rules and chains are not edited: everything added is in chains and rules named here and removed
# by `down`, and every delete names our selector so a rule of netd's with another purpose stays.
# Used by xnuhost's `wifi=tap` (the raw route) and `wifi=cell` (a made-up joined network over it,
# so iOS's data runs on the phone's uplink, mobile data included). Run on the SM-S938B since
# 2026-11-30 (`oneios-net: up: oneios0 192.168.77.1/24 -> wlan0 (table 1044)`; docs/s25.md).
#   oneios-net.sh up [TAP]      address, forwarding, policy rules and NAT for TAP (default oneios0)
#   oneios-net.sh down [TAP]    removes all of it
#   oneios-net.sh status [TAP]  what is there
#   oneios-net.sh follow [TAP]  `up` again when the default network is not the one our rule routes to (xnuhost runs
#                               it each minute: Wi-Fi gone -> mobile data, or back); silent when it is
# `up` ends with `oneios-net: gateway: A.B.C.D` (or `none`): xnuhost's DNS relay asks that server first.
# The tap itself is made by xnuhost (br_net_open_tap); run `up` once it exists.
set -u
TAP=${2:-oneios0}
# The two roots the script reads and writes (a test's stand-in phone; the defaults are the phone's).
SYS=${ONEIOS_NET_SYS:-/sys}
PROC=${ONEIOS_NET_PROC:-/proc}
HOST=192.168.77.1
NET=192.168.77.0/24
PRIO_OUT=16010      # guest -> uplink: before netd's own rules (they start at 10000 for VPNs; none run in a session)
PRIO_BACK=16020     # uplink -> guest: the tap's connected route is in main, which netd's rules do not consult.
                    # Not 16000: netd owns that priority (fwmark 0x10063/0x1ffff iif lo lookup local_network)
CHAIN=oneios_fwd
# No state file: the table our rule routes to is the state (0.1.53-s25u.19: the file's folder is not in xnuhost's
# mount namespace, so every `follow` found none and ran `up` again each minute).

say() { echo "oneios-net: $*"; }

uplink() {
  # The interface of the default network: what a root socket without a mark would use. ONEIOS_NET_UPLINK (xnuhost, when
  # One UI had no Wi-Fi but mobile data at the switch) names it instead: netd's default route may still name wlan0.
  if [ -n "${ONEIOS_NET_UPLINK:-}" ]; then echo "$ONEIOS_NET_UPLINK"; return; fi
  ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* dev \([^ ]*\).*/\1/p' | head -n 1
}

up() {
  [ -d "$SYS/class/net/$TAP" ] || { say "no interface $TAP (xnuhost makes it)"; exit 1; }
  UP=$(uplink)
  [ -n "$UP" ] && [ "$UP" != "$TAP" ] || { say "no uplink: the phone has no default network"; exit 1; }
  TABLE=$((1000 + $(cat "$SYS/class/net/$UP/ifindex")))        # netd's table of an interface
  ip addr replace "$HOST/24" dev "$TAP" || exit 1
  ip link set "$TAP" up || exit 1
  echo 1 > "$PROC/sys/net/ipv4/ip_forward"
  # Only the rules this script adds: a delete by priority alone would take netd's rule of that priority with it.
  # The guest's rule by its tap and priority, whatever table it named: an `up` after the uplink changed replaces it.
  ip rule del from all iif "$TAP" priority $PRIO_OUT 2>/dev/null
  ip rule del to "$NET" lookup main priority $PRIO_BACK 2>/dev/null
  ip rule add from all iif "$TAP" lookup "$TABLE" priority $PRIO_OUT || exit 1
  ip rule add to "$NET" lookup main priority $PRIO_BACK || exit 1
  iptables -w -N $CHAIN 2>/dev/null || iptables -w -F $CHAIN
  iptables -w -A $CHAIN -i "$TAP" -o "$UP" -j ACCEPT
  iptables -w -A $CHAIN -i "$UP" -o "$TAP" -m state --state RELATED,ESTABLISHED -j ACCEPT
  iptables -w -C FORWARD -j $CHAIN 2>/dev/null || iptables -w -I FORWARD 1 -j $CHAIN
  iptables -w -t nat -N $CHAIN 2>/dev/null || iptables -w -t nat -F $CHAIN
  iptables -w -t nat -A $CHAIN -s "$NET" -o "$UP" -j MASQUERADE
  iptables -w -t nat -C POSTROUTING -j $CHAIN 2>/dev/null || iptables -w -t nat -I POSTROUTING 1 -j $CHAIN
  say "up: $TAP $HOST/24 -> $UP (table $TABLE)"
  check
}

check() {
  # What the kernel does with the guest's first packet out (its DNS server), as it would forward it: the route the
  # rules give, or the error (an "unreachable" here is what iOS's frames meet). One line, at every `up`.
  GUEST=${HOST%.*}.2
  ROUTE=$(ip -4 route get 8.8.8.8 from "$GUEST" iif "$TAP" 2>&1 | head -n 1)
  say "route check: 8.8.8.8 from $GUEST iif $TAP: ${ROUTE:-no answer}"
  say "forwarding $(cat "$PROC/sys/net/ipv4/ip_forward" 2>/dev/null), rp_filter of $TAP $(cat "$PROC/sys/net/ipv4/conf/$TAP/rp_filter" 2>/dev/null)"
  GW=$(ip -4 route show table "$TABLE" 2>/dev/null | sed -n 's/^default via \([0-9.]*\).*/\1/p' | head -n 1)
  say "gateway: ${GW:-none}"
}

follow() {
  [ -d "$SYS/class/net/$TAP" ] || exit 0
  NOW=$(uplink)
  [ -n "$NOW" ] && [ "$NOW" != "$TAP" ] && [ -r "$SYS/class/net/$NOW/ifindex" ] || exit 0
  WANT=$((1000 + $(cat "$SYS/class/net/$NOW/ifindex")))
  # Our rule's table as `ip rule` prints it: a number, or the interface's name where netd named the table.
  WAS=$(ip rule show 2>/dev/null | sed -n "s/^$PRIO_OUT:.* iif $TAP lookup \([^ ]*\).*/\1/p" | head -n 1)
  if [ "$WAS" = "$WANT" ] || [ "$WAS" = "$NOW" ]; then
    exit 0
  fi
  say "the default network changed: ${WAS:-no rule} -> $NOW (table $WANT)"
  up
}

down() {
  # By selector, for the same reason as in up: netd's own rules are never touched.
  ip rule del from all iif "$TAP" priority $PRIO_OUT 2>/dev/null
  ip rule del to "$NET" lookup main priority $PRIO_BACK 2>/dev/null
  iptables -w -D FORWARD -j $CHAIN 2>/dev/null
  iptables -w -F $CHAIN 2>/dev/null; iptables -w -X $CHAIN 2>/dev/null
  iptables -w -t nat -D POSTROUTING -j $CHAIN 2>/dev/null
  iptables -w -t nat -F $CHAIN 2>/dev/null; iptables -w -t nat -X $CHAIN 2>/dev/null
  [ -d "$SYS/class/net/$TAP" ] && ip addr flush dev "$TAP" 2>/dev/null
  say "down: $TAP"
}

status() {
  say "uplink: $(uplink)"
  ip -4 addr show dev "$TAP" 2>&1 | sed 's/^/  /'
  ip rule show | grep -E "^($PRIO_OUT|$PRIO_BACK):" | sed 's/^/  /'
  iptables -w -S $CHAIN 2>/dev/null | sed 's/^/  /'
  iptables -w -t nat -S $CHAIN 2>/dev/null | sed 's/^/  /'
}

case "${1:-}" in
  up) up ;;
  down) down ;;
  status) status ;;
  follow) follow ;;
  *) echo "usage: oneios-net.sh up|down|status|follow [TAP]"; exit 2 ;;
esac
