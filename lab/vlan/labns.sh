#!/usr/bin/env bash
# Run a command inside a private, throw-away lab environment:
#   a new user namespace (we are "root" only inside it), a new network
#   namespace (no route to the host's networks) and a new mount namespace
#   (a tmpfs on /run, so "ip netns add" can create /run/netns/* without
#   touching the host's /run).
# Everything the lab creates (bridges, veths, namespaces, daemons) disappears
# when the command exits. No sudo, no sysctl change, nothing on the host.
#
#   lab/vlan/labns.sh lab/vlan/topology.sh up     # (not useful alone: the lab dies with the shell)
#   lab/vlan/labns.sh bash                         # interactive lab shell
#   lab/vlan/labns.sh python3 -m pytest lab/vlan/tests
#
# If unprivileged user namespaces are blocked (for example Ubuntu's
# kernel.apparmor_restrict_unprivileged_userns=1 without a profile), it exits
# with status 77 and a message. Only if RTN_LAB_ALLOW_SUDO=1 is set (the CI
# job does this) it falls back to "sudo unshare --net --mount", which is the
# same isolation without the user namespace.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"

if [ "${RTN_LAB_INNER:-}" = 1 ]; then
  mount -t tmpfs -o mode=0755 rtn-lab-run /run
  mkdir -p /run/netns
  ip link set lo up
  [ $# -gt 0 ] || set -- bash
  exec "$@"
fi

rootless_ok() {
  # unshare can succeed while AppArmor strips the capabilities, so test an
  # operation that needs CAP_NET_ADMIN inside the namespace.
  unshare --user --map-root-user --net --mount -- \
    sh -c 'ip link add rtnprobe type bridge vlan_filtering 1 && mount -t tmpfs none /mnt' \
    >/dev/null 2>&1
}

if rootless_ok; then
  export RTN_LAB_MODE=rootless
  exec unshare --user --map-root-user --net --mount --propagation private -- \
    env RTN_LAB_INNER=1 RTN_LAB_MODE=rootless bash "$HERE/labns.sh" "$@"
fi

if [ "${RTN_LAB_ALLOW_SUDO:-}" = 1 ] && sudo -n true 2>/dev/null; then
  echo "labns: unprivileged user namespaces are blocked here; RTN_LAB_ALLOW_SUDO=1 -> sudo unshare" >&2
  exec sudo -n -E unshare --net --mount --propagation private -- \
    env RTN_LAB_INNER=1 RTN_LAB_MODE=sudo PATH="$PATH" bash "$HERE/labns.sh" "$@"
fi

echo "labns: cannot create a user+network namespace with CAP_NET_ADMIN as an unprivileged user" >&2
echo "labns: (check kernel.apparmor_restrict_unprivileged_userns / user.max_user_namespaces)" >&2
exit 77
