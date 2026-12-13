#!/usr/bin/env bash
# Network impairment experiments with Linux tc netem.
#
# Topology (all on one host, created and removed by this script):
#
#   netns rtn-srv                          netns rtn-cli
#   telemetry_server 10.77.0.1  <-- veth -->  10.77.0.2 telemetry_client, rtn_loadgen
#            rtnv0 [netem egress]          [netem egress] rtnv1
#
# The same netem qdisc is applied to the egress of both veth ends, so delay
# applies in each direction (RTT = 2 x delay) and loss/reorder/duplication hit
# requests and replies, commands and telemetry alike.
#
# For every scenario it records:
#   - UDP telemetry (500 Hz) loss / reorder / duplicates / one-way delay,
#     and command RTT, from telemetry_client --json
#   - TCP ping-pong RTT (1 client, 64 B) and bulk throughput (4 clients,
#     16 KiB, 16 in flight) from rtn_loadgen
#
# usage: sudo is needed for ip netns / tc.
#   scripts/netem_experiments.sh            full run -> results/netem/
#   scripts/netem_experiments.sh --quick    2 short scenarios -> results/netem-quick/ (CI)
# Environment overrides, to run beside another copy of the experiment:
#   NETEM_PREFIX (rtn: namespaces <p>-srv/<p>-cli, veths <p>v0/<p>v1),
#   NETEM_SUBNET (10.77.0), NETEM_PORT (47300; UDP uses +1), NETEM_MCAST_PORT (47710),
#   NETEM_OUT (output directory)
# Exits 0 with a "SKIP" message if netns/netem are not available.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD:-$ROOT/build-release}"
OUT="$ROOT/results/netem"
QUICK=0
[ "${1:-}" = "--quick" ] && { QUICK=1; OUT="$ROOT/results/netem-quick"; }
OUT="${NETEM_OUT:-$OUT}"

P="${NETEM_PREFIX:-rtn}"
SUBNET="${NETEM_SUBNET:-10.77.0}"
NS_S="$P-srv"
NS_C="$P-cli"
IF_S="${P}v0"
IF_C="${P}v1"
IP_S="$SUBNET.1"
IP_C="$SUBNET.2"
PORT="${NETEM_PORT:-47300}"
UDP_PORT=$((PORT + 1))
MCAST_PORT="${NETEM_MCAST_PORT:-47710}"

SUDO="sudo -n"
skip() { echo "SKIP: $*"; exit 0; }

$SUDO true 2>/dev/null || skip "passwordless sudo not available"
command -v tc >/dev/null || skip "tc (iproute2) not installed"
$SUDO modprobe sch_netem 2>/dev/null || true

# sudo does not reliably relay SIGTERM through "ip netns exec" + "sudo -u", so
# signal the server process itself (matched by its unique address and port).
stop_server() {
  pkill -TERM -u "$(id -un)" -f "telemetry_server --bind $IP_S --port $PORT" 2>/dev/null
  [ -n "${SRV_PID:-}" ] && wait "$SRV_PID" 2>/dev/null
  SRV_PID=""
}

cleanup() {
  stop_server
  $SUDO ip netns del "$NS_S" 2>/dev/null
  $SUDO ip netns del "$NS_C" 2>/dev/null
  true
}
trap cleanup EXIT
cleanup

$SUDO ip netns add "$NS_S" || skip "cannot create network namespaces"
$SUDO ip netns add "$NS_C"
$SUDO ip link add "$IF_S" netns "$NS_S" type veth peer name "$IF_C" netns "$NS_C"
$SUDO ip -n "$NS_S" addr add "$IP_S/24" dev "$IF_S"
$SUDO ip -n "$NS_C" addr add "$IP_C/24" dev "$IF_C"
for ns in "$NS_S" "$NS_C"; do $SUDO ip -n "$ns" link set lo up; done
$SUDO ip -n "$NS_S" link set "$IF_S" up
$SUDO ip -n "$NS_C" link set "$IF_C" up
$SUDO ip netns exec "$NS_S" tc qdisc add dev "$IF_S" root netem delay 0ms 2>/dev/null ||
  skip "tc netem not supported by this kernel"
$SUDO ip netns exec "$NS_S" tc qdisc del dev "$IF_S" root

cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DRTN_BUILD_TESTS=OFF >/dev/null
cmake --build "$BUILD" >/dev/null
SERVER="$BUILD/tools/telemetry_server"
CLIENT="$BUILD/tools/telemetry_client"
LOADGEN="$BUILD/tools/rtn_loadgen"
RAW="$OUT/raw"
mkdir -p "$RAW"
rm -f "$RAW"/* "$OUT"/netem_tcp.csv

# name | netem arguments ("" = no qdisc)
if [ "$QUICK" = 1 ]; then
  SCENARIOS=("baseline|" "delay10_loss2|delay 10ms loss 2%")
  T_UDP=3; T_TCP=2
else
  SCENARIOS=(
    "baseline|"
    "delay10ms|delay 10ms"
    "delay10ms_jitter3ms|delay 10ms 3ms distribution normal"
    "loss1pct|loss 1%"
    "loss5pct|loss 5%"
    "reorder25pct|delay 10ms reorder 25% 50%"
    "duplicate2pct|duplicate 2%"
    "wan_mix|delay 20ms 5ms distribution normal loss 2% duplicate 1%"
  )
  T_UDP=15; T_TCP=8
fi

# Run tools inside a namespace but as the invoking user, so result files are not root-owned.
ME="$(id -un)"
in_s() { $SUDO ip netns exec "$NS_S" sudo -n -u "$ME" "$@"; }
in_c() { $SUDO ip netns exec "$NS_C" sudo -n -u "$ME" "$@"; }

{
  echo "date: $(date -Iseconds)"
  echo "kernel: $(uname -r)"
  grep -qi microsoft /proc/version && echo "environment: WSL2; veth pair between two network namespaces on one kernel"
  echo "netem applied to egress of both veth ends (delay is per direction)"
  echo "udp telemetry: 500 Hz for ${T_UDP}s; tcp runs: ${T_TCP}s + 1s warmup"
  echo "load average at start: $(cut -d' ' -f1-3 /proc/loadavg)"
} > "$OUT/conditions.txt"

# Discovery across the link (multicast out of rtnv0, received in rtn-cli).
in_s "$SERVER" --bind "$IP_S" --port "$PORT" --rate 0 --announce --mcast-iface "$IP_S" \
  --mcast-port "$MCAST_PORT" --stats-ms 0 --duration 6 2>/dev/null &
SRV_PID=$!
sleep 0.3
if in_c "$CLIENT" --discover --mcast-iface "$IP_C" --mcast-port "$MCAST_PORT" --discover-timeout-ms 4000 \
  --duration 1 --cmd-rate 0 --stats-ms 0 >"$RAW/discovery.json" 2>"$RAW/discovery.log"; then
  echo "discovery across veth: OK ($(grep found "$RAW/discovery.log"))" | tee -a "$OUT/conditions.txt"
else
  echo "discovery across veth: FAILED" | tee -a "$OUT/conditions.txt"
fi
stop_server

for entry in "${SCENARIOS[@]}"; do
  name="${entry%%|*}"
  args="${entry#*|}"
  echo "== $name: ${args:-no impairment}"
  for pair in "$NS_S:$IF_S" "$NS_C:$IF_C"; do
    ns="${pair%%:*}"; dev="${pair#*:}"
    $SUDO ip netns exec "$ns" tc qdisc del dev "$dev" root 2>/dev/null
    # shellcheck disable=SC2086
    [ -n "$args" ] && $SUDO ip netns exec "$ns" tc qdisc add dev "$dev" root netem $args limit 10000
  done
  in_s tc qdisc show dev "$IF_S" > "$RAW/${name}_qdisc.txt"

  in_s "$SERVER" --bind "$IP_S" --port "$PORT" --rate 500 --stats-ms 0 --idle-timeout-ms 5000 \
    --json "$RAW/${name}_server.json" 2>"$RAW/${name}_server.log" &
  SRV_PID=$!
  sleep 0.5

  in_c "$CLIENT" --host "$IP_S" --port "$PORT" --udp-port "$UDP_PORT" --duration "$T_UDP" --cmd-rate 20 \
    --idle-timeout-ms 5000 --stats-ms 0 --json "$RAW/${name}_client.json" >/dev/null 2>"$RAW/${name}_client.log"
  echo "   udp/commands: $(cat "$RAW/${name}_client.json")"

  in_c "$LOADGEN" --mode tcp --host "$IP_S" --port "$PORT" --clients 1 --size 64 --window 1 \
    --duration "$T_TCP" --warmup 1 --label "${name}|pingpong" --csv "$OUT/netem_tcp.csv" | sed 's/^/   /'
  in_c "$LOADGEN" --mode tcp --host "$IP_S" --port "$PORT" --clients 4 --threads 2 --size 16384 --window 16 \
    --duration "$T_TCP" --warmup 1 --label "${name}|bulk" --csv "$OUT/netem_tcp.csv" | sed 's/^/   /'

  stop_server
done

echo "load average at end: $(cut -d' ' -f1-3 /proc/loadavg)" >> "$OUT/conditions.txt"
python3 "$ROOT/scripts/netem_summary.py" "$OUT" || true
echo "done: $OUT"
