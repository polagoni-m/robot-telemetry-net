#!/usr/bin/env bash
# Same-host IPC benchmarks: shared memory (futex wake vs busy-poll), TCP
# loopback, UDP loopback and ROS 2 (rclcpp, default Fast DDS), each at 64 B,
# 1 KiB, 16 KiB and 64 KiB, latency (ping-pong RTT) and throughput (one-way
# stream), without and with SCHED_FIFO + CPU pinning.
# Results: results/ipc/ipc.csv (one row per run), machine_rep*.txt, then
# scripts/plot_ipc.py writes summary.md and plots.
#
# RT_MODES=0 runs only the SCHED_OTHER group, RT_MODES=1 only SCHED_FIFO.
#
# usage: scripts/bench_ipc.sh [--quick] [--reps "1 2 3"] [--no-ros]
#   --reps  which repetitions to run (each appends its rows); run them one at
#           a time on a busy machine, e.g. --reps 1, then --reps 2, ...
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD:-$ROOT/build-release}"
BUILD_ROS="${BUILD_ROS:-$ROOT/build-ros2}"
OUT="${OUT:-$ROOT/results/ipc}"
REPS="1 2 3"
LAT_DUR=3; LAT_WARM=1; THR_DUR=2; THR_WARM=0.5
SIZES="64 1024 16384 65536"
CPU_A="${CPU_A:-4}"   # two different physical cores (SMT siblings are 2k, 2k+1 here)
CPU_B="${CPU_B:-6}"
RT_PRIO="${RT_PRIO:-80}"
RT_MODES="${RT_MODES:-0 1}"  # 0 = SCHED_OTHER, 1 = SCHED_FIFO + pinning
ROS=1
QUICK=0
while [ $# -gt 0 ]; do
  case "$1" in
    --quick) QUICK=1; REPS="1"; LAT_DUR=0.5; LAT_WARM=0.2; THR_DUR=0.5; THR_WARM=0.2; SIZES="64 16384"; OUT="${OUT}-quick" ;;
    --reps) REPS="$2"; shift ;;
    --no-ros) ROS=0 ;;
    *) echo "unknown arg $1" >&2; exit 1 ;;
  esac
  shift
done

cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DRTN_BUILD_TESTS=OFF >/dev/null
cmake --build "$BUILD" >/dev/null
BENCH="$BUILD/tools/rtn_ipc_bench"
if [ "$ROS" = 1 ]; then
  if [ -f /opt/ros/jazzy/setup.bash ]; then
    set +u; source /opt/ros/jazzy/setup.bash; set -u
    cmake -S "$ROOT/bench/ros2" -B "$BUILD_ROS" -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null
    cmake --build "$BUILD_ROS" >/dev/null
    export ROS_DOMAIN_ID="${ROS_DOMAIN_ID:-73}"
  else
    echo "ROS 2 Jazzy not found: skipping the ros2 rows"; ROS=0
  fi
fi
mkdir -p "$OUT"
CSV="$OUT/ipc.csv"

# SCHED_FIFO without running the benchmark as root: raise this shell's
# RLIMIT_RTPRIO (inherited by the benchmark processes) and allow mlockall.
RT_NOTE="not attempted"
if sudo -n prlimit --pid $$ --rtprio=99:99 --memlock=unlimited:unlimited 2>/dev/null; then
  if chrt -f "$RT_PRIO" true 2>/dev/null; then RT_NOTE="ok: chrt -f $RT_PRIO works for the benchmark user (RLIMIT_RTPRIO=$(ulimit -r))"; else RT_NOTE="FAILED: chrt -f $RT_PRIO refused"; fi
else
  RT_NOTE="FAILED: could not raise RLIMIT_RTPRIO (no passwordless sudo)"
fi

cpu_busy_pct() {  # whole-machine CPU busy % over 1 s, from /proc/stat
  read -r _ u1 n1 s1 i1 w1 q1 sq1 st1 _ < /proc/stat
  sleep 1
  read -r _ u2 n2 s2 i2 w2 q2 sq2 st2 _ < /proc/stat
  local busy=$(( (u2+n2+s2+q2+sq2+st2) - (u1+n1+s1+q1+sq1+st1) ))
  local idle=$(( (i2+w2) - (i1+w1) ))
  echo "$(( 100 * busy / (busy + idle) ))"
}

for rep in $REPS; do
  M="$OUT/machine_rep${rep}.txt"
  {
    echo "date: $(date -Iseconds)"
    echo "kernel: $(uname -r)"
    grep -m1 "model name" /proc/cpuinfo | sed 's/^/cpu: /'
    echo "cpus: $(nproc)  (SMT siblings of cpu0: $(cat /sys/devices/system/cpu/cpu0/topology/thread_siblings_list))"
    echo "mem: $(free -g | awk '/Mem:/{print $2 " GiB"}')"
    if grep -qi microsoft /proc/version; then echo "environment: WSL2 (Hyper-V VM on a Windows laptop shared with other work)"; fi
    echo "compiler: $(c++ --version | head -1)"
    [ "$ROS" = 1 ] && echo "ros: ${ROS_DISTRO:-?} rmw=${RMW_IMPLEMENTATION:-default (rmw_fastrtps_cpp)} ROS_DOMAIN_ID=$ROS_DOMAIN_ID"
    echo "sched_rt_runtime_us/period_us: $(cat /proc/sys/kernel/sched_rt_runtime_us)/$(cat /proc/sys/kernel/sched_rt_period_us)"
    echo "SCHED_FIFO: $RT_NOTE"
    echo "rt runs: SCHED_FIFO priority $RT_PRIO, mlockall, process A on CPU $CPU_A, process B on CPU $CPU_B; non-rt runs: SCHED_OTHER, not pinned"
    echo "latency: ${LAT_WARM}s warm-up + ${LAT_DUR}s (max 2M samples); throughput: ${THR_WARM}s warm-up + ${THR_DUR}s"
    echo "load average at start: $(cut -d' ' -f1-3 /proc/loadavg)"
    echo "machine CPU busy at start (1 s sample): $(cpu_busy_pct)%"
    echo "top CPU consumers at start:"
    ps -eo pcpu,comm --sort=-pcpu | head -8 | sed 's/^/  /'
  } > "$M"
  cat "$M"
  for rt in $RT_MODES; do
    if [ "$rt" = 1 ]; then RTARGS=(--cpu-a "$CPU_A" --cpu-b "$CPU_B" --rt-prio "$RT_PRIO"); else RTARGS=(); fi
    for size in $SIZES; do
      for mode in latency throughput; do
        if [ "$mode" = latency ]; then D=(--duration "$LAT_DUR" --warmup "$LAT_WARM"); else D=(--duration "$THR_DUR" --warmup "$THR_WARM"); fi
        for tr in "shm futex" "shm busypoll" "tcp" "udp"; do
          set -- $tr
          args=(--transport "$1" --mode "$mode" --size "$size" "${D[@]}" "${RTARGS[@]}" --label "rep$rep" --csv "$CSV")
          [ $# -gt 1 ] && args+=(--wait "$2")
          rc=0; timeout 120 "$BENCH" "${args[@]}" || rc=$?
          if [ "$rc" = 4 ]; then echo "  ($tr $size B: does not fit in one datagram, skipped)"; elif [ "$rc" != 0 ]; then echo "  !! $tr $mode $size exit $rc"; fi
        done
        if [ "$size" = 65536 ]; then  # large-message mode: 64 KiB in 4 KiB fragments
          timeout 120 "$BENCH" --transport shm --wait futex --slot-size 4096 --mode "$mode" --size "$size" "${D[@]}" "${RTARGS[@]}" --label "rep$rep" --csv "$CSV" || echo "  !! shm frag exit $?"
        fi
        if [ "$ROS" = 1 ]; then
          timeout 180 "$BUILD_ROS/ros2_ipc_bench" --mode "$mode" --size "$size" "${D[@]}" "${RTARGS[@]}" --label "rep$rep" --csv "$CSV" 2>/dev/null || echo "  !! ros2 $mode $size exit $?"
        fi
      done
    done
  done
  {
    echo "load average at end: $(cut -d' ' -f1-3 /proc/loadavg)"
    echo "machine CPU busy at end (1 s sample): $(cpu_busy_pct)%"
  } >> "$M"
  tail -2 "$M"
done
"$BUILD/tools/rtn_shm" clean >/dev/null || true
[ "$QUICK" = 0 ] && python3 "$ROOT/scripts/plot_ipc.py" "$OUT"
echo "done: $OUT"
