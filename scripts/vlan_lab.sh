#!/usr/bin/env bash
# VLAN / software switch lab: two Linux bridges with vlan_filtering, access
# ports, 802.1Q trunks and a router-on-a-stick, all in network namespaces
# inside an unprivileged user namespace (no sudo, no host changes).
#
#   scripts/vlan_lab.sh test       pytest lab suite (topology, pcaps, fault drills, DHCP/DNS)
#   scripts/vlan_lab.sh measure    regenerate results/vlan/ (matrix, pcaps, perf, fault evidence)
#   scripts/vlan_lab.sh shell      interactive shell with the topology up
#                                  (ip netns exec sw1 bridge vlan show, ...)
# Exit status 77: this machine does not allow unprivileged user namespaces.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
what="${1:-test}"
shift || true
case "$what" in
  test)
    exec lab/vlan/labns.sh python3 -m pytest -p no:cacheprovider -v -rs lab/vlan/tests "$@" ;;
  measure)
    BUILD="${RTN_BUILD:-$ROOT/build-release}"
    cmake -S "$ROOT" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DRTN_BUILD_TESTS=OFF >/dev/null
    cmake --build "$BUILD" >/dev/null
    exec lab/vlan/labns.sh python3 lab/vlan/measure.py "$@" ;;
  shell)
    exec lab/vlan/labns.sh bash -c 'lab/vlan/topology.sh up && echo "lab up: namespaces $(ip netns list | cut -d" " -f1 | tr "\n" " ")" && PS1="[vlan-lab] \w# " exec bash --norc -i' ;;
  *)
    sed -n '2,12p' "$0"; exit 2 ;;
esac
