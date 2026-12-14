#!/usr/bin/env bash
# Recorder benchmarks and crash-recovery experiment.
#   throughput: rtn_shm pub streams pattern messages as fast as the recorder
#               takes them (Spsc ring: back-pressure, no loss) into rtn_recorder;
#               sustained msgs/s, MB/s and the recorder's CPU use, per message
#               size, fsync policy and target (ext4 on the WSL2 VHDX, or tmpfs)
#   fixed rate: the same at a fixed publish rate, to see CPU at a realistic load
#   crash:      rtn_recorder_crashtest: SIGKILL the recorder N times mid-write
# Results: results/recorder/*.csv, machine.txt, then scripts/plot_recorder.py.
#
# usage: scripts/bench_recorder.sh [--quick] [--reps "1 2 3"] [--only throughput,crash] [--kills 50]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD:-$ROOT/build-release}"
OUT="${OUT:-$ROOT/results/recorder}"
DISK_DIR="${DISK_DIR:-$HOME/rtn-recbench}"    # ext4 (inside the WSL2 VHDX)
TMPFS_DIR="${TMPFS_DIR:-/dev/shm/rtn-recbench}"
REPS="1 2 3"
DUR=3
KILLS=50
ONLY="throughput,crash"
QUICK=0
while [ $# -gt 0 ]; do
  case "$1" in
    --quick) QUICK=1; REPS="1"; DUR=1; KILLS=3; OUT="${OUT}-quick" ;;
    --reps) REPS="$2"; shift ;;
    --only) ONLY="$2"; shift ;;
    --kills) KILLS="$2"; shift ;;
    *) echo "unknown arg $1" >&2; exit 1 ;;
  esac
  shift
done
want() { [[ ",$ONLY," == *",$1,"* ]]; }

cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DRTN_BUILD_TESTS=OFF >/dev/null
cmake --build "$BUILD" >/dev/null
T="$BUILD/tools"
mkdir -p "$OUT"

{
  echo "date: $(date -Iseconds)"
  echo "kernel: $(uname -r)"
  grep -m1 "model name" /proc/cpuinfo | sed 's/^/cpu: /'
  echo "cpus: $(nproc), mem: $(free -g | awk '/Mem:/{print $2 " GiB"}')"
  if grep -qi microsoft /proc/version; then echo "environment: WSL2 (Hyper-V VM on a Windows laptop shared with other work)"; fi
  echo "disk target: $DISK_DIR on $(df -T "$(dirname "$DISK_DIR")" | awk 'NR==2{print $1 " " $2}') (ext4 inside the WSL2 virtual disk, a VHDX file on the Windows NTFS drive)"
  echo "tmpfs target: $TMPFS_DIR ($(df -T /dev/shm | awk 'NR==2{print $2}'))"
  echo "recorder: --chunk-kb 1024 --chunk-ms 100 --rotate-mb 64 --max-files 4 (old files deleted to bound disk use), --wait futex; max-rate runs use --backpressure"
  echo "load average at start: $(cut -d' ' -f1-3 /proc/loadavg)"
  echo "top CPU consumers at start:"
  ps -eo pcpu,comm --sort=-pcpu | head -6 | sed 's/^/  /'
} > "$OUT/machine.txt"
cat "$OUT/machine.txt"

CSV="$OUT/recorder_throughput.csv"
run_one() {  # label target size rate fsync
  local label="$1" target="$2" size="$3" rate="$4" fsync="$5"
  local dir topic json
  if [ "$target" = disk ]; then dir="$DISK_DIR"; else dir="$TMPFS_DIR"; fi
  rm -rf "$dir" && mkdir -p "$dir"
  topic="recbench_$$"
  json="$(mktemp)"
  "$T/rtn_shm" pub --topic "$topic" --kind spsc --slots 4096 --slot-size "$size" --size "$size" --rate "$rate" \
    --duration "$(awk "BEGIN{print $DUR + 2}")" --subs-timeout-ms 5000 > /dev/null &
  local pub=$!
  # Max rate: --backpressure, so the publisher is held back by the ring instead
  # of the recorder dropping; the rate measured is what the recorder sustains.
  local bp=(); [ "$rate" = 0 ] && bp=(--backpressure)
  "$T/rtn_recorder" --dir "$dir" --shm "$topic" --duration "$DUR" --chunk-kb 1024 --chunk-ms 100 --rotate-mb 64 \
    --max-files 4 --fsync "$fsync" --fsync-ms 1000 --wait futex "${bp[@]}" --json "$json" > /dev/null 2>&1
  # Everything still on disk must verify (the newest files; older ones were rotated away).
  local verify=0
  "$T/rtn_logtool" verify "$dir" > /dev/null || verify=$?
  wait "$pub" || true
  python3 - "$json" "$CSV" "$label" "$target" "$size" "$rate" "$fsync" "$verify" <<'PY'
import json, os, sys
j = json.load(open(sys.argv[1]))
csv, label, target, size, rate, fsync, verify = sys.argv[2:]
cols = ["label", "target", "size", "rate", "fsync", "verify_exit", "records", "msgs_per_s", "payload_mb_per_s",
        "file_mb_per_s", "cpu_pct", "cpu_user_s", "cpu_sys_s", "dropped", "chunks", "files", "fsyncs",
        "fsync_ms_avg", "fsync_ms_max", "write_ms_max", "max_pending", "capture_s"]
row = [label, target, size, rate, fsync, verify] + [str(j[c]) for c in cols[6:]]
fresh = not os.path.exists(csv)
with open(csv, "a") as f:
    if fresh:
        f.write(",".join(cols) + "\n")
    f.write(",".join(row) + "\n")
print(f"  {target:5} {size:>6} B rate={rate:>6} fsync={fsync:8}: {j['msgs_per_s']:>11,.0f} msg/s "
      f"{j['payload_mb_per_s']:8.1f} MB/s cpu={j['cpu_pct']:5.1f}% dropped={j['dropped']} verify={verify}")
PY
  rm -f "$json"
  rm -rf "$dir"
}

if want throughput; then
  for rep in $REPS; do
    echo "== rep $rep: load $(cut -d' ' -f1-3 /proc/loadavg)"
    for size in 64 1024 16384; do
      for fsync in none interval chunk; do run_one "rep$rep" disk "$size" 0 "$fsync"; done
      run_one "rep$rep" tmpfs "$size" 0 none
    done
    # Fixed rates: CPU at a realistic load (fsync once a second).
    run_one "rep$rep" disk 1024 10000 interval
    run_one "rep$rep" disk 64 100000 interval
    echo "   C: free $(df -h /mnt/c 2>/dev/null | awk 'NR==2{print $4}')"
  done
fi

if want crash; then
  mkdir -p "$DISK_DIR"
  for fsync in none chunk; do
    echo "== crash test: $KILLS x SIGKILL, fsync=$fsync"
    "$T/rtn_recorder_crashtest" --iters "$KILLS" --dir "$DISK_DIR/crash" --rate 20000 --size 200 --chunk-kb 64 \
      --chunk-ms 50 --rotate-mb 2 --fsync "$fsync" --min-ms 200 --max-ms 1500 --seed 7 \
      --csv "$OUT/crash_fsync_${fsync}.csv" | tail -1
  done
  rm -rf "$DISK_DIR"
fi
echo "load average at end: $(cut -d' ' -f1-3 /proc/loadavg)" >> "$OUT/machine.txt"
"$T/rtn_shm" clean > /dev/null || true
[ "$QUICK" = 0 ] && python3 "$ROOT/scripts/plot_recorder.py" "$OUT"
echo "done: $OUT"
