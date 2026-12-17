"""Python side of the VLAN lab: drive topology.sh, ping, capture, inject faults.

Everything here must run inside lab/vlan/labns.sh (root in a private user +
network + mount namespace). The test suite (lab/vlan/tests) and the
measurement script (lab/vlan/measure.py) both use it.
"""
from __future__ import annotations

import json
import os
import re
import signal
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

LAB = Path(__file__).resolve().parent
ROOT = LAB.parent.parent
TOPOLOGY = LAB / "topology.sh"
NETDIAG = LAB / "netdiag.py"

# name -> (vlan, ip, switch, mac); must match topology.sh
HOSTS = {
    "h10a": (10, "10.10.0.11", "sw1", "02:00:00:00:10:11"),
    "h20a": (20, "10.20.0.11", "sw1", "02:00:00:00:20:11"),
    "h30a": (30, "10.30.0.11", "sw1", "02:00:00:00:30:11"),
    "h10b": (10, "10.10.0.12", "sw2", "02:00:00:00:10:12"),
    "h20b": (20, "10.20.0.12", "sw2", "02:00:00:00:20:12"),
    "h30b": (30, "10.30.0.12", "sw2", "02:00:00:00:30:12"),
}
GATEWAYS = {10: "10.10.0.1", 20: "10.20.0.1"}
ROUTER_MAC = "02:00:00:00:00:01"


def in_lab() -> bool:
    return os.environ.get("RTN_LAB_INNER") == "1" and os.geteuid() == 0


def run(cmd: list[str], check: bool = True, timeout: float = 60) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, check=check, timeout=timeout, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


def nsx(ns: str, *cmd: str, check: bool = True, timeout: float = 60) -> subprocess.CompletedProcess:
    return run(["ip", "netns", "exec", ns, *cmd], check=check, timeout=timeout)


def up(mtu: int | None = None) -> None:
    env = dict(os.environ)
    if mtu:
        env["LAB_MTU"] = str(mtu)
    subprocess.run([str(TOPOLOGY), "up"], check=True, env=env)


def down() -> None:
    subprocess.run([str(TOPOLOGY), "down"], check=True)


def expected_reachable(src: str, dst_ip: str) -> bool:
    """The intended policy: same VLAN always; 10 <-> 20 via the router; 30 closed."""
    sv = HOSTS[src][0]
    dv = int(dst_ip.split(".")[1])
    if sv == dv:
        return True
    return sv in GATEWAYS and dv in GATEWAYS


@dataclass
class PingResult:
    tx: int
    rx: int
    rtt_min: float | None
    rtt_avg: float | None
    rtt_max: float | None
    text: str

    @property
    def ok(self) -> bool:
        return self.rx > 0

    @property
    def loss_pct(self) -> float:
        return 100.0 * (self.tx - self.rx) / self.tx if self.tx else 100.0


def ping(src: str, dst: str, count: int = 3, interval: float = 0.2, wait: float = 1.0,
         size: int | None = None, df: bool = False, deadline: float | None = None) -> PingResult:
    cmd = ["ping", "-n", "-c", str(count), "-i", str(interval), "-W", str(wait)]
    if size is not None:
        cmd += ["-s", str(size)]
    if df:
        cmd += ["-M", "do"]
    if deadline is not None:
        cmd += ["-w", str(deadline)]
    r = nsx(src, *cmd, dst, check=False, timeout=count * (interval + wait) + 15)
    m = re.search(r"(\d+) packets transmitted, (\d+) received", r.stdout)
    tx, rx = (int(m.group(1)), int(m.group(2))) if m else (count, 0)
    rt = re.search(r"= ([\d.]+)/([\d.]+)/([\d.]+)/", r.stdout)
    vals = [float(x) for x in rt.groups()] if rt else [None, None, None]
    return PingResult(tx, rx, vals[0], vals[1], vals[2], r.stdout)


def wait_reachable(src: str, dst: str, timeout: float = 10) -> float | None:
    """Seconds until the first echo reply, or None if none within timeout."""
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        if ping(src, dst, count=1, wait=1).ok:
            return time.monotonic() - t0
        time.sleep(0.2)
    return None


def bridge_vlans(sw: str) -> dict[str, list[dict]]:
    out = json.loads(nsx(sw, "bridge", "-j", "vlan", "show").stdout)
    return {p["ifname"]: p.get("vlans", []) for p in out}


def fdb(sw: str) -> list[dict]:
    entries = json.loads(nsx(sw, "bridge", "-j", "fdb", "show", "br", "br0").stdout)
    return [e for e in entries if "permanent" not in e.get("state", "") and e.get("vlan")]


def mac_vlan(sw: str, mac: str) -> set[int]:
    return {e["vlan"] for e in fdb(sw) if e["mac"] == mac}


class Capture:
    """Capture on an interface in a namespace with netdiag.py (pcap file)."""

    def __init__(self, ns: str, iface: str, path: str | Path):
        self.ns, self.iface, self.path = ns, iface, str(path)
        self.proc: subprocess.Popen | None = None

    def __enter__(self) -> "Capture":
        self.proc = subprocess.Popen(
            ["ip", "netns", "exec", self.ns, "python3", str(NETDIAG), "capture",
             "-i", self.iface, "-w", self.path],
            stderr=subprocess.PIPE, text=True)
        line = self.proc.stderr.readline()  # "listening on ..." once the socket is bound
        if "listening" not in line:
            raise RuntimeError(f"capture on {self.ns}:{self.iface} failed: {line}")
        return self

    def __exit__(self, *exc) -> None:
        self.stop()

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            time.sleep(0.2)  # let the last frames arrive
            self.proc.send_signal(signal.SIGINT)
            self.proc.wait(timeout=10)

    def frames(self) -> list[dict]:
        self.stop()
        import netdiag  # noqa: E402  (lab/vlan is on sys.path for tests and measure.py)
        return netdiag.read_pcap(self.path)


# ------------------------------------------------------------------ faults
# Each fault = (inject, fix). The pytest suite checks the symptom and the fix;
# measure.py records the same evidence into results/vlan/faults.md.


def _wrong_pvid_inject() -> None:  # h10b's access port configured for VLAN 20
    nsx("sw2", "bridge", "vlan", "del", "dev", "h10b", "vid", "10")
    nsx("sw2", "bridge", "vlan", "add", "dev", "h10b", "vid", "20", "pvid", "untagged")


def _wrong_pvid_fix() -> None:
    nsx("sw2", "bridge", "vlan", "del", "dev", "h10b", "vid", "20")
    nsx("sw2", "bridge", "vlan", "add", "dev", "h10b", "vid", "10", "pvid", "untagged")
    nsx("h10b", "ip", "neigh", "flush", "dev", "eth0")


def _trunk_prune_inject() -> None:  # VLAN 20 missing from the sw2 side of the trunk
    nsx("sw2", "bridge", "vlan", "del", "dev", "tr-sw1", "vid", "20")


def _trunk_prune_fix() -> None:
    nsx("sw2", "bridge", "vlan", "add", "dev", "tr-sw1", "vid", "20")


def _subif_down_inject() -> None:
    nsx("r1", "ip", "link", "set", "eth0.20", "down")


def _subif_down_fix() -> None:
    nsx("r1", "ip", "link", "set", "eth0.20", "up")


def _mtu_inject() -> None:  # jumbo frames enabled on h10a and its port only
    nsx("h10a", "ip", "link", "set", "eth0", "mtu", "9000")
    nsx("sw1", "ip", "link", "set", "h10a", "mtu", "9000")


def _mtu_fix() -> None:
    nsx("h10a", "ip", "link", "set", "eth0", "mtu", "1500")
    nsx("sw1", "ip", "link", "set", "h10a", "mtu", "1500")


def _dup_ip_inject() -> None:  # h10b mis-addressed with h10a's IP
    nsx("h10b", "ip", "addr", "del", "10.10.0.12/24", "dev", "eth0")
    nsx("h10b", "ip", "addr", "add", "10.10.0.11/24", "dev", "eth0")
    nsx("h10b", "ip", "route", "replace", "default", "via", "10.10.0.1")


def _dup_ip_fix() -> None:
    nsx("h10b", "ip", "addr", "del", "10.10.0.11/24", "dev", "eth0")
    nsx("h10b", "ip", "addr", "add", "10.10.0.12/24", "dev", "eth0")
    nsx("h10b", "ip", "route", "replace", "default", "via", "10.10.0.1")
    nsx("r1", "ip", "neigh", "flush", "dev", "eth0.10")


@dataclass
class Fault:
    name: str
    title: str
    inject: Callable[[], None]
    fix: Callable[[], None]


FAULTS = {
    f.name: f for f in [
        Fault("wrong_pvid", "Access port in the wrong VLAN (h10b port PVID 20 instead of 10)",
              _wrong_pvid_inject, _wrong_pvid_fix),
        Fault("trunk_missing_vlan", "VLAN 20 not allowed on the sw2 side of the inter-switch trunk",
              _trunk_prune_inject, _trunk_prune_fix),
        Fault("subif_down", "Router sub-interface eth0.20 down",
              _subif_down_inject, _subif_down_fix),
        Fault("mtu_mismatch", "MTU mismatch: h10a and its port at 9000, rest of the path 1500",
              _mtu_inject, _mtu_fix),
        Fault("duplicate_ip", "Duplicate IP: h10b configured with h10a's 10.10.0.11",
              _dup_ip_inject, _dup_ip_fix),
    ]
}


def arp_probe(ns: str, iface: str, ip: str, dad: bool = False) -> list[dict]:
    args = ["python3", str(NETDIAG), "arp-probe", "-i", iface, "--ip", ip]
    if dad:
        args.append("--dad")
    r = nsx(ns, *args, check=False)
    return json.loads(r.stdout.strip().splitlines()[-1])["replies"]


# ------------------------------------------------------------------ DHCP + DNS
# dnsmasq is only used if it is already installed (the CI job installs
# dnsmasq-base) or RTN_DNSMASQ names a dnsmasq binary (for example one
# unpacked with "apt-get download dnsmasq-base && dpkg -x ..."); the lab
# never installs anything itself.

DNS_RECORDS = {"robot-01.robots.lab": "10.10.0.11", "console.robots.lab": "10.20.0.11"}


def dnsmasq_path() -> str | None:
    from shutil import which
    override = os.environ.get("RTN_DNSMASQ")
    if override:
        if not os.access(override, os.X_OK):
            raise FileNotFoundError(f"RTN_DNSMASQ={override} is not an executable")
        return override
    return which("dnsmasq") or (which("dnsmasq", path="/usr/sbin:/sbin"))


def start_dnsmasq(vlan20_pool: tuple[str, str] = ("10.20.0.100", "10.20.0.149"),
                  log: str = "/run/dnsmasq-lab.log") -> subprocess.Popen:
    """DHCP + DNS for VLANs 10 and 20 on the router sub-interfaces."""
    exe = dnsmasq_path()
    if not exe:
        raise FileNotFoundError("dnsmasq")
    args = [
        exe, "--no-daemon", "--conf-file=/dev/null", "--no-resolv", "--no-hosts",
        "--bind-interfaces", "--interface=eth0.10", "--interface=eth0.20",
        "--user=root", "--group=root", "--pid-file", "--dhcp-leasefile=/run/dnsmasq-lab.leases",
        "--log-facility=-", "--log-dhcp", "--log-queries", "--dhcp-authoritative",
        # By default dnsmasq pings a candidate address before offering it and
        # answers the DISCOVER about 3 s later, after a 3 s client timeout.
        # The lab pools are empty by construction, so skip the check.
        "--no-ping",
        "--local=/robots.lab/", "--domain=robots.lab",
        "--dhcp-range=set:v10,10.10.0.100,10.10.0.149,255.255.255.0,1h",
        f"--dhcp-range=set:v20,{vlan20_pool[0]},{vlan20_pool[1]},255.255.255.0,1h",
        "--dhcp-option=tag:v10,option:router,10.10.0.1",
        "--dhcp-option=tag:v10,option:dns-server,10.10.0.1",
        "--dhcp-option=tag:v20,option:router,10.20.0.1",
        "--dhcp-option=tag:v20,option:dns-server,10.20.0.1",
    ] + [f"--host-record={n},{a}" for n, a in DNS_RECORDS.items()]
    f = open(log, "w")
    p = subprocess.Popen(["ip", "netns", "exec", "r1", *args], stdout=f, stderr=subprocess.STDOUT)
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:  # wait until it listens on UDP 67
        if p.poll() is not None:
            raise RuntimeError("dnsmasq exited: " + Path(log).read_text())
        if ":67 " in nsx("r1", "ss", "-uln", check=False).stdout:
            return p
        time.sleep(0.05)
    p.terminate()
    raise RuntimeError("dnsmasq did not start: " + Path(log).read_text())


def stop(p: subprocess.Popen | None) -> None:
    if p and p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()


def dhcp_probe(ns: str, request: bool = True, timeout: float = 3) -> dict:
    args = ["python3", str(NETDIAG), "dhcp-probe", "-i", "eth0", "--timeout", str(timeout)]
    if request:
        args.append("--request")
    r = nsx(ns, *args, check=False, timeout=timeout * 2 + 10)
    return json.loads(r.stdout.strip().splitlines()[-1])


def dns_query(ns: str, server: str, name: str) -> dict:
    r = nsx(ns, "python3", str(NETDIAG), "dns-query", "--server", server, name)
    return json.loads(r.stdout.strip().splitlines()[-1])
