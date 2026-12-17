#!/usr/bin/env bash
# Two-switch VLAN lab built from Linux bridges in network namespaces.
# Run it inside lab/vlan/labns.sh (needs CAP_NET_ADMIN in its own namespaces).
#
#            VLAN 10 / 20 / 30 access ports (untagged, PVID = VLAN)
#   h10a h20a h30a                                   h10b h20b h30b
#     |    |    |                                     |    |    |
#   +-------------+  trunk 10,20,30 tagged         +-------------+
#   |  sw1 (br0)  |--------------------------------|  sw2 (br0)  |
#   +-------------+   sw1:tr-sw2 <-> sw2:tr-sw1    +-------------+
#          | trunk 10,20 tagged (sw1:tr-r1)
#   +-------------+
#   | r1 eth0     |  router-on-a-stick: eth0.10 10.10.0.1/24, eth0.20 10.20.0.1/24
#   +-------------+  VLAN 30 has no sub-interface: it is a closed L2 segment
#
#   VLAN 10 10.10.0.0/24  h10a .11  h10b .12  gw .1
#   VLAN 20 10.20.0.0/24  h20a .11  h20b .12  gw .1
#   VLAN 30 10.30.0.0/24  h30a .11  h30b .12  (no gateway)
#
# MAC addresses are fixed (02:00:00:00:<vlan>:<host>, router 02:00:00:00:00:01)
# so captures are reproducible and easy to read.
#
#   topology.sh up        build everything (idempotent: tears down first)
#   topology.sh down      delete every lab namespace
#   topology.sh status    bridge vlan / fdb / router addresses
#   topology.sh hosts     list host namespaces with VLAN and IP
set -euo pipefail

SWITCHES=(sw1 sw2)
# name vlan ip switch mac
HOSTS=(
  "h10a 10 10.10.0.11 sw1 02:00:00:00:10:11"
  "h20a 20 10.20.0.11 sw1 02:00:00:00:20:11"
  "h30a 30 10.30.0.11 sw1 02:00:00:00:30:11"
  "h10b 10 10.10.0.12 sw2 02:00:00:00:10:12"
  "h20b 20 10.20.0.12 sw2 02:00:00:00:20:12"
  "h30b 30 10.30.0.12 sw2 02:00:00:00:30:12"
)
ROUTER=r1
ROUTED_VLANS=(10 20)
TRUNK_SW_VLANS=(10 20 30)
LAB_MTU="${LAB_MTU:-1500}"

all_ns() { printf '%s\n' "${SWITCHES[@]}" "$ROUTER"; for h in "${HOSTS[@]}"; do set -- $h; echo "$1"; done; }

down() {
  for ns in $(all_ns); do ip netns del "$ns" 2>/dev/null || true; done
}

sx() { ip netns exec "$@"; }  # run in namespace

up() {
  [ "$(id -u)" = 0 ] || { echo "topology.sh: run inside lab/vlan/labns.sh" >&2; exit 1; }
  down
  for ns in $(all_ns); do
    ip netns add "$ns"
    # IPv4-only lab: no IPv6 link-local, RS or MLD noise in captures.
    sx "$ns" sysctl -qw net.ipv6.conf.all.disable_ipv6=1 net.ipv6.conf.default.disable_ipv6=1
    ip -n "$ns" link set lo up
  done

  # Switches: VLAN-aware bridge, no default VLAN 1 on new ports, STP off.
  for sw in "${SWITCHES[@]}"; do
    ip -n "$sw" link add br0 type bridge vlan_filtering 1 vlan_default_pvid 0 stp_state 0
    ip -n "$sw" link set br0 up
  done

  # Access ports: host eth0 <-> switch port named after the host.
  for h in "${HOSTS[@]}"; do
    set -- $h; local name=$1 vlan=$2 ip=$3 sw=$4 mac=$5
    ip link add eth0 netns "$name" type veth peer name "$name" netns "$sw"
    ip -n "$name" link set eth0 address "$mac" mtu "$LAB_MTU"
    ip -n "$name" addr add "$ip/24" dev eth0
    ip -n "$name" link set eth0 up
    ip -n "$sw" link set "$name" master br0 mtu "$LAB_MTU" up
    sx "$sw" bridge vlan add dev "$name" vid "$vlan" pvid untagged
    if [ "$vlan" != 30 ]; then
      ip -n "$name" route add default via "10.$vlan.0.1"
    fi
  done

  # Inter-switch trunk: every VLAN tagged, no native VLAN.
  ip link add tr-sw2 netns sw1 type veth peer name tr-sw1 netns sw2
  for pair in sw1:tr-sw2 sw2:tr-sw1; do
    local sw=${pair%%:*} port=${pair#*:}
    ip -n "$sw" link set "$port" master br0 mtu "$LAB_MTU" up
    for v in "${TRUNK_SW_VLANS[@]}"; do sx "$sw" bridge vlan add dev "$port" vid "$v"; done
  done

  # Router-on-a-stick: one trunk port, one 802.1Q sub-interface per routed VLAN.
  ip link add eth0 netns "$ROUTER" type veth peer name tr-r1 netns sw1
  ip -n "$ROUTER" link set eth0 address 02:00:00:00:00:01 mtu "$LAB_MTU" up
  ip -n sw1 link set tr-r1 master br0 mtu "$LAB_MTU" up
  for v in "${ROUTED_VLANS[@]}"; do
    sx sw1 bridge vlan add dev tr-r1 vid "$v"
    ip -n "$ROUTER" link add link eth0 name "eth0.$v" type vlan id "$v"
    ip -n "$ROUTER" addr add "10.$v.0.1/24" dev "eth0.$v"
    ip -n "$ROUTER" link set "eth0.$v" up
  done
  sx "$ROUTER" sysctl -qw net.ipv4.ip_forward=1
  settle
}

# A new veth only passes traffic once the kernel's link watcher has swapped
# its "noop" qdisc for the real one (up to about 1 s later); frames sent
# before that are dropped silently. Wait for it so the first ping is valid.
settle() {
  local deadline=$((SECONDS + 10)) ns
  while [ $SECONDS -lt $deadline ]; do
    local pending=0
    for ns in $(all_ns); do
      if ip -n "$ns" -o link show type veth | grep -Eq 'qdisc noop|state (DOWN|LOWERLAYERDOWN)'; then
        pending=1; break
      fi
    done
    [ $pending = 0 ] && return 0
    sleep 0.05
  done
  echo "topology.sh: links did not come up within 10 s" >&2
  return 1
}

status() {
  for sw in "${SWITCHES[@]}"; do
    echo "== $sw: bridge vlan show"; sx "$sw" bridge vlan show
    echo "== $sw: bridge fdb show (learned)"; sx "$sw" bridge fdb show br br0 | grep -v permanent || true
  done
  echo "== $ROUTER: ip -d -br link / addr / route"
  sx "$ROUTER" ip -br addr
  sx "$ROUTER" ip route
}

hosts() { printf '%s\n' "${HOSTS[@]}"; }

case "${1:-}" in
  up) up ;;
  down) down ;;
  status) status ;;
  hosts) hosts ;;
  *) sed -n '2,30p' "$0"; exit 2 ;;
esac
