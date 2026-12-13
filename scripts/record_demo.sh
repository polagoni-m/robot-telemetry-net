#!/usr/bin/env bash
# Records the README demo: a robot (telemetry_server) and an operator console
# (telemetry_client) in two network namespaces joined by a veth pair with
# tc netem (10 ms delay, 2% loss each way). The client finds the server by
# multicast, sends commands and prints RTT and UDP loss/reorder stats.
#
#   scripts/record_demo.sh            run the session in this terminal
#   scripts/record_demo.sh --record   record with asciinema and render docs/demo.gif with agg
# Needs passwordless sudo, iproute2 and, for --record, asciinema and agg on PATH.
# Same overrides as netem_experiments.sh: NETEM_PREFIX, NETEM_SUBNET, NETEM_PORT, NETEM_MCAST_PORT.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD:-$ROOT/build-release}"

if [ "${1:-}" = "--record" ]; then
  mkdir -p "$ROOT/docs"
  cast="$(mktemp --suffix .cast)"
  asciinema rec --overwrite -q --cols 100 --rows 30 -c "$0" "$cast"
  agg --font-size 14 --idle-time-limit 2 "$cast" "$ROOT/docs/demo.gif"
  rm -f "$cast"
  echo "wrote $ROOT/docs/demo.gif"
  exit 0
fi

P="${NETEM_PREFIX:-rtn}"
SUBNET="${NETEM_SUBNET:-10.77.0}"
NS_S="$P-srv"; NS_C="$P-cli"; IF_S="${P}v0"; IF_C="${P}v1"
IP_S="$SUBNET.1"; IP_C="$SUBNET.2"
PORT="${NETEM_PORT:-47300}"
MCAST_PORT="${NETEM_MCAST_PORT:-47710}"
NETEM="delay 10ms loss 2%"
SUDO="sudo -n"
ME="$(id -un)"
SUMMARY="$(mktemp)"

cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DRTN_BUILD_TESTS=OFF >/dev/null
cmake --build "$BUILD" >/dev/null

cleanup() {
  pkill -TERM -u "$ME" -f "telemetry_server --bind $IP_S --port $PORT" 2>/dev/null
  $SUDO ip netns del "$NS_S" 2>/dev/null
  $SUDO ip netns del "$NS_C" 2>/dev/null
  rm -f "$SUMMARY"
  true
}
trap cleanup EXIT
cleanup
$SUDO ip netns add "$NS_S" && $SUDO ip netns add "$NS_C" || { echo "SKIP: cannot create namespaces"; exit 0; }
$SUDO ip link add "$IF_S" netns "$NS_S" type veth peer name "$IF_C" netns "$NS_C"
$SUDO ip -n "$NS_S" addr add "$IP_S/24" dev "$IF_S"
$SUDO ip -n "$NS_C" addr add "$IP_C/24" dev "$IF_C"
for ns in "$NS_S" "$NS_C"; do $SUDO ip -n "$ns" link set lo up; done
$SUDO ip -n "$NS_S" link set "$IF_S" up
$SUDO ip -n "$NS_C" link set "$IF_C" up
$SUDO ip netns exec "$NS_S" tc qdisc add dev "$IF_S" root netem $NETEM
$SUDO ip netns exec "$NS_C" tc qdisc add dev "$IF_C" root netem $NETEM

say() { printf '\033[1;32m$\033[0m %s\n' "$*"; sleep 1; }
in_s() { $SUDO ip netns exec "$NS_S" sudo -n -u "$ME" "$@"; }
in_c() { $SUDO ip netns exec "$NS_C" sudo -n -u "$ME" "$@"; }

echo "# two network namespaces joined by a veth pair; netem on both ends:"
say "tc qdisc show dev $IF_C"
$SUDO ip netns exec "$NS_C" tc qdisc show dev "$IF_C"
echo
echo "# robot side: 200 Hz UDP telemetry, multicast discovery announcements"
say "telemetry_server --bind $IP_S --rate 200 --announce --stats-ms 0 &"
in_s "$BUILD/tools/telemetry_server" --bind "$IP_S" --port "$PORT" --rate 200 --announce \
  --mcast-iface "$IP_S" --mcast-port "$MCAST_PORT" --stats-ms 0 --duration 30 2>/dev/null &
sleep 0.5
echo
echo "# operator side: discover the robot, send 20 SetVelocity commands/s, report every second"
say "telemetry_client --discover --cmd-rate 20 --duration 6"
in_c "$BUILD/tools/telemetry_client" --discover --mcast-iface "$IP_C" --mcast-port "$MCAST_PORT" \
  --cmd-rate 20 --duration 6 --stats-ms 1000 2>&1 >"$SUMMARY"
echo
echo "# final summary from the client's JSON output"
python3 - "$SUMMARY" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
u, c = d["udp"], d["commands"]
print(f"UDP telemetry: {u['received']} received, {u['lost']} lost ({u['loss_pct']:.2f}%), "
      f"{u['reordered']} reordered, {u['duplicates']} duplicates")
r = c["rtt"]
print(f"commands: {c['sent']} sent, {c['acked']} acked; RTT p50 {r['p50_us']/1000:.1f} ms, "
      f"p99 {r['p99_us']/1000:.1f} ms, max {r['max_us']/1000:.1f} ms")
PY
sleep 3
