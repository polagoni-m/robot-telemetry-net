"""The healthy topology: switch config, reachability policy, 802.1Q on the wire."""
import json
import subprocess
import time

import pytest

import vlanlab
from vlanlab import GATEWAYS, HOSTS, ROUTER_MAC, Capture, nsx, ping

MAC_VLAN = {mac: vlan for (vlan, _ip, _sw, mac) in HOSTS.values()}


def test_bridges_are_vlan_aware_with_access_and_trunk_ports(lab):
    for sw in ("sw1", "sw2"):
        info = json.loads(nsx(sw, "ip", "-d", "-j", "link", "show", "br0").stdout)[0]
        assert info["linkinfo"]["info_data"]["vlan_filtering"] == 1
        vlans = vlanlab.bridge_vlans(sw)
        for host, (vlan, _ip, hsw, _mac) in HOSTS.items():
            if hsw != sw:
                continue
            # access port: exactly one VLAN, PVID + egress untagged
            assert vlans[host] == [{"vlan": vlan, "flags": ["PVID", "Egress Untagged"]}]
        trunk = "tr-sw2" if sw == "sw1" else "tr-sw1"
        assert [v["vlan"] for v in vlans[trunk]] == [10, 20, 30]
        assert all("flags" not in v for v in vlans[trunk]), "trunk: tagged only, no native VLAN"
    assert [v["vlan"] for v in vlanlab.bridge_vlans("sw1")["tr-r1"]] == [10, 20]


def test_connectivity_matrix_matches_policy(lab):
    targets = [ip for (_v, ip, _s, _m) in HOSTS.values()] + list(GATEWAYS.values())
    wrong = []
    for src, (_v, src_ip, _s, _m) in HOSTS.items():
        for dst in targets:
            if dst == src_ip:
                continue
            got = ping(src, dst, count=2, interval=0.1, wait=0.5, deadline=2).ok
            want = vlanlab.expected_reachable(src, dst)
            if got != want:
                wrong.append(f"{src}->{dst}: got {got}, want {want}")
    assert not wrong, wrong


def test_routed_path_decrements_ttl_and_unrouted_vlan_has_no_route(lab):
    same = ping("h10a", "10.10.0.12", count=1)
    routed = ping("h10a", "10.20.0.12", count=1)
    assert "ttl=64" in same.text and "ttl=63" in routed.text
    # VLAN 30 has no sub-interface on r1, so r1 has no route and answers with
    # ICMP net unreachable instead of silently dropping.
    r = ping("h10a", "10.30.0.12", count=1, wait=1)
    assert not r.ok and "Unreachable" in r.text
    assert "10.30.0.0" not in nsx("r1", "ip", "route").stdout


def test_trunks_carry_8021q_tags_and_access_ports_do_not(lab):
    caps = {
        "trunk_sw": Capture("sw1", "tr-sw2", lab / "trunk_sw.pcap"),
        "trunk_r1": Capture("sw1", "tr-r1", lab / "trunk_r1.pcap"),
        "access_h10a": Capture("sw1", "h10a", lab / "access_h10a.pcap"),
        "access_h20b": Capture("sw2", "h20b", lab / "access_h20b.pcap"),
    }
    for c in caps.values():
        c.__enter__()
    try:
        assert ping("h10a", "10.10.0.12", count=2, interval=0.1).ok
        assert ping("h20a", "10.20.0.12", count=2, interval=0.1).ok
        assert ping("h30a", "10.30.0.12", count=2, interval=0.1).ok
        assert ping("h10a", "10.20.0.12", count=2, interval=0.1).ok
        # 1500-byte IP packets: 1514-byte frames untagged, 1518 with the tag
        assert ping("h10a", "10.20.0.12", count=1, size=1472, df=True).ok
    finally:
        frames = {k: c.frames() for k, c in caps.items()}

    def endpoint_vlans(f):
        return {MAC_VLAN[m] for m in (f["src"], f["dst"]) if m in MAC_VLAN}

    for name in ("trunk_sw", "trunk_r1"):
        fr = frames[name]
        assert fr, name
        assert all(len(f["vlans"]) == 1 and f["vlans"][0]["tpid"] == 0x8100 for f in fr), name
        for f in fr:  # the tag always names the VLAN of the host end of the frame
            assert endpoint_vlans(f) <= {f["vlans"][0]["vid"]}, (name, f)
    assert {f["vlans"][0]["vid"] for f in frames["trunk_sw"]} == {10, 20, 30}
    assert {f["vlans"][0]["vid"] for f in frames["trunk_r1"]} == {10, 20}
    # router-on-a-stick: the routed echo-request enters on VLAN 10 and leaves on VLAN 20
    r1_req = [f for f in frames["trunk_r1"] if f.get("ip", {}).get("icmp_type") == 8
              and f["ip"]["dst"] == "10.20.0.12"]
    assert {(f["vlans"][0]["vid"], f["ip"]["ttl"]) for f in r1_req} == {(10, 64), (20, 63)}
    assert any(f["src"] == ROUTER_MAC for f in r1_req)

    for name in ("access_h10a", "access_h20b"):
        assert frames[name] and all(not f["vlans"] for f in frames[name]), name

    big_trunk = max(f["len"] for f in frames["trunk_r1"])
    big_access = max(f["len"] for f in frames["access_h10a"])
    assert (big_access, big_trunk) == (1514, 1518)


def test_multicast_discovery_stays_inside_its_vlan(lab, tools):
    """A broadcast/multicast domain ends at the VLAN: the router does not forward it."""
    srv = subprocess.Popen(
        ["ip", "netns", "exec", "h10a", tools["telemetry_server"], "--bind", "10.10.0.11",
         "--announce", "--mcast-iface", "10.10.0.11", "--rate", "0", "--stats-ms", "0",
         "--duration", "15"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.3)

        def discover(ns, ip):
            return nsx(ns, tools["telemetry_client"], "--discover", "--mcast-iface", ip,
                       "--discover-timeout-ms", "3000", "--duration", "1", "--cmd-rate", "0",
                       "--stats-ms", "0", check=False, timeout=30)

        same = discover("h10b", "10.10.0.12")
        other = discover("h20a", "10.20.0.11")
        assert same.returncode == 0 and "found" in same.stdout, same.stdout
        assert other.returncode != 0, other.stdout
        # ...while unicast to the same server across VLANs works through the router
        direct = nsx("h20a", tools["telemetry_client"], "--host", "10.10.0.11", "--duration", "1",
                     "--cmd-rate", "10", "--stats-ms", "0", check=False, timeout=30)
        assert direct.returncode == 0, direct.stdout
    finally:
        vlanlab.stop(srv)


@pytest.mark.parametrize("pair", [("h10a", "10.10.0.12"), ("h10a", "10.20.0.11")])
def test_no_loss_on_short_flood(lab, pair):
    r = ping(pair[0], pair[1], count=200, interval=0.002, wait=1)
    assert r.rx == 200, r.text
