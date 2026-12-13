#!/usr/bin/env bash
# Build and run the test suites; logs go to results/tests/.
#   scripts/check.sh            default build (RelWithDebInfo)
#   scripts/check.sh asan       AddressSanitizer + UndefinedBehaviorSanitizer (Debug)
#   scripts/check.sh tsan       ThreadSanitizer
#   scripts/check.sh all        all three
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LOGS="$ROOT/results/tests"
mkdir -p "$LOGS"

run() {  # name build_dir cmake_args...
  local name="$1" dir="$2"; shift 2
  cmake -S "$ROOT" -B "$dir" -G Ninja "$@" >/dev/null
  cmake --build "$dir"
  local prefix=()
  if [ "$name" = tsan ]; then
    # TSan's shadow memory layout does not fit the high mmap ASLR entropy of
    # recent kernels (vm.mmap_rnd_bits > 28): run without ASLR.
    prefix=(setarch "$(uname -m)" -R)
  fi
  (cd "$dir" && "${prefix[@]}" ctest --output-on-failure -j4 --timeout 180) 2>&1 | tee "$LOGS/ctest_$name.txt"
  return "${PIPESTATUS[0]}"
}

what="${1:-default}"
case "$what" in
  default) run default "$ROOT/build" -DCMAKE_BUILD_TYPE=RelWithDebInfo ;;
  asan) run asan "$ROOT/build-asan" -DCMAKE_BUILD_TYPE=Debug -DRTN_SANITIZE=address,undefined ;;
  tsan) run tsan "$ROOT/build-tsan" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DRTN_SANITIZE=thread ;;
  all)
    "$0" default
    "$0" asan
    "$0" tsan
    ;;
  *) echo "usage: $0 [default|asan|tsan|all]" >&2; exit 1 ;;
esac
