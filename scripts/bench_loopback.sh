#!/usr/bin/env bash
# Loopback benchmarks: TCP round-trip latency and throughput vs message size,
# client count and offered rate; Nagle on/off; UDP packet rate.
# Results go to results/bench/*.csv plus results/bench/machine.txt.
#
# usage: scripts/bench_loopback.sh [--quick] [--reps N] [--only SECTIONS]
#   --quick   short runs (for smoke testing the script, numbers not kept)
#   --only    comma-separated subset of: size,clients,openloop,nagle,udp,crc
#             (re-runs just those sections; other CSVs are kept)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD:-$ROOT/build-release}"
OUT="${OUT:-$ROOT/results/bench}"
PORT="${PORT:-47200}"
REPS=3
DUR=5
WARM=1
QUICK=0
ONLY="size,clients,openloop,nagle,udp,crc"
while [ $# -gt 0 ]; do
  case "$1" in
    --quick) QUICK=1; REPS=1; DUR=1; WARM=0.3; OUT="${OUT}-quick" ;;
    --reps) REPS="$2"; shift ;;
    --only) ONLY="$2"; shift ;;
    *) echo "unknown arg $1" >&2; exit 1 ;;
  esac
  shift
done

cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DRTN_BUILD_TESTS=OFF >/dev/null
cmake --build "$BUILD" >/dev/null
SERVER="$BUILD/tools/telemetry_server"
LOADGEN="$BUILD/tools/rtn_loadgen"
mkdir -p "$OUT"
want() { [[ ",$ONLY," == *",$1,"* ]]; }
want size && rm -f "$OUT/tcp_latency_vs_size.csv" "$OUT/tcp_throughput_vs_size.csv"
want clients && rm -f "$OUT/tcp_vs_clients.csv"
want openloop && rm -f "$OUT/tcp_open_loop.csv"
want nagle && rm -f "$OUT/tcp_nagle.csv"
want udp && rm -f "$OUT/udp_rate.csv"
want crc && rm -f "$OUT/crc.csv"

NCPU=$(nproc)
# Pin the server to CPU 0 and the load generator to the other CPUs, so the
# two do not fight over a core and runs are more repeatable.
SRV_CPU="0"
GEN_CPU="1-$((NCPU - 1))"
if [ "$NCPU" -lt 2 ]; then SRV_CPU="0"; GEN_CPU="0"; fi

{
  echo "date: $(date -Iseconds)"
  echo "kernel: $(uname -r)"
  grep -m1 "model name" /proc/cpuinfo | sed 's/^/cpu: /'
  echo "cpus: $NCPU"
  echo "mem: $(free -g | awk '/Mem:/{print $2 " GiB"}')"
  if grep -qi microsoft /proc/version; then echo "environment: WSL2 (Hyper-V VM; loopback only, no physical NIC involved)"; fi
  echo "load average at start: $(cut -d' ' -f1-3 /proc/loadavg)"
  echo "pinning: server CPU $SRV_CPU, loadgen CPUs $GEN_CPU"
  echo "compiler: $(c++ --version | head -1)"
  for k in net.core.rmem_max net.core.wmem_max net.ipv4.tcp_rmem net.ipv4.tcp_wmem net.core.netdev_max_backlog; do
    echo "$k = $(sysctl -n $k 2>/dev/null | tr '\t' ' ')"
  done
  echo "reps per config: $REPS, duration ${DUR}s, warmup ${WARM}s"
  echo "sections: $ONLY"
} > "$OUT/machine_$(echo "$ONLY" | tr ',' '_').txt"
cat "$OUT/machine_$(echo "$ONLY" | tr ',' '_').txt"

SERVER_PID=""
start_server() {  # $1 = nodelay
  stop_server
  taskset -c "$SRV_CPU" "$SERVER" --bind 127.0.0.1 --port "$PORT" --rate 0 --stats-ms 0 \
    --nodelay "$1" --idle-timeout-ms 10000 2>/dev/null &
  SERVER_PID=$!
  sleep 0.3
}
stop_server() {
  if [ -n "$SERVER_PID" ]; then
    kill -TERM "$SERVER_PID" 2>/dev/null || true
    wait "$SERVER_PID" 2>/dev/null || true
    SERVER_PID=""
  fi
}
trap stop_server EXIT

lg() {  # csv label args...
  local csv="$1" label="$2"; shift 2
  taskset -c "$GEN_CPU" "$LOADGEN" --mode tcp --port "$PORT" --duration "$DUR" --warmup "$WARM" \
    --label "$label" --csv "$OUT/$csv" "$@"
}

SIZES="16 64 256 1024 4096 16384 65536"
start_server 1

if want size; then
echo "== latency vs message size (1 client, ping-pong)"
for r in $(seq 1 "$REPS"); do for s in $SIZES; do
  lg tcp_latency_vs_size.csv "rep$r" --clients 1 --threads 1 --size "$s" --window 1
done; done

echo "== throughput vs message size (8 clients, 4 threads, 32 in flight each)"
for r in $(seq 1 "$REPS"); do for s in $SIZES; do
  lg tcp_throughput_vs_size.csv "rep$r" --clients 8 --threads 4 --size "$s" --window 32
done; done
fi

if want clients; then
echo "== latency and throughput vs client count (64 B, ping-pong)"
for r in $(seq 1 "$REPS"); do for c in 1 2 4 8 16 32 64 128 256; do
  t=$(( c < 4 ? c : 4 ))
  lg tcp_vs_clients.csv "rep$r" --clients "$c" --threads "$t" --size 64 --window 1
done; done
fi

if want openloop; then
echo "== open loop: 32 clients at a fixed rate each (64 B)"
for r in $(seq 1 "$REPS"); do for m in 100 500 1000 2000 4000; do
  lg tcp_open_loop.csv "rep$r" --clients 32 --threads 4 --size 64 --rate "$m" --window 64
done; done
fi

if want nagle; then
echo "== Nagle: TCP_NODELAY on vs off (both ends), 64 B"
for nd in 1 0; do
  start_server "$nd"
  for r in $(seq 1 "$REPS"); do for w in 1 8; do
    lg tcp_nagle.csv "rep$r" --clients 1 --threads 1 --size 64 --window "$w" --nodelay "$nd"
  done; done
done
fi
stop_server

if want udp; then
echo "== UDP packet rate (64 B datagrams, loopback, one sender + one receiver thread)"
for r in $(seq 1 "$REPS"); do for b in 1 32; do
  taskset -c "$GEN_CPU" "$LOADGEN" --mode udp --duration 3 --batch "$b" --label "rep$r" --csv "$OUT/udp_rate.csv"
done; done
for r in $(seq 1 "$REPS"); do
  taskset -c "$GEN_CPU" "$LOADGEN" --mode udp --duration 3 --batch 1 --rate 100000 --label "rep$r" --csv "$OUT/udp_rate.csv"
done
fi

if want crc; then
echo "== CRC-32 throughput on one core (the server computes it twice per echoed byte)"
for r in $(seq 1 "$REPS"); do for s in 64 1024 65536; do
  taskset -c "$SRV_CPU" "$LOADGEN" --mode crc --size "$s" --duration 2 --label "rep$r" --csv "$OUT/crc.csv"
done; done
fi

echo "load average at end: $(cut -d' ' -f1-3 /proc/loadavg)" >> "$OUT/machine_$(echo "$ONLY" | tr ',' '_').txt"
[ "$QUICK" = 0 ] && python3 "$ROOT/scripts/plot_bench.py" "$OUT"
echo "done: $OUT"
