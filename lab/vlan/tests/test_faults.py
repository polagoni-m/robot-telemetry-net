"""Field-diagnostics drills: inject a misconfiguration, check the symptom and
the evidence a field engineer would collect, apply the fix, check recovery."""
import json
import time

import vlanlab
from vlanlab import FAULTS, Capture, nsx, ping


def reach(src, dst):
    return ping(src, dst, count=2, interval=0.1, wait=0.5, deadline=2).ok


def recovers(src, dst):
    """After a fix, a neighbour entry left FAILED by the fault (for example
    the host's gateway) answers the first ping with "Destination Host
    Unreachable" before ARP is retried: keep pinging for up to 10 s, like an
    engineer would, and require a reply."""
    return vlanlab.wait_reachable(src, dst, timeout=10) is not None


def test_wrong_pvid(lab):
    assert reach("h10b", "10.10.0.11")
    FAULTS["wrong_pvid"].inject()
    nsx("h10b", "ip", "neigh", "flush", "dev", "eth0")
    with Capture("sw1", "tr-sw2", lab / "trunk.pcap") as cap:
        # symptom: h10b loses its own VLAN and its gateway
        assert not reach("h10b", "10.10.0.11")
        assert not reach("h10b", "10.10.0.1")
        assert not reach("h20a", "10.10.0.12")
    frames = cap.frames()
    # evidence 1: bridge vlan show has the port in VLAN 20
    assert vlanlab.bridge_vlans("sw2")["h10b"] == [{"vlan": 20, "flags": ["PVID", "Egress Untagged"]}]
    # evidence 2: the switch learned h10b's MAC in VLAN 20, not 10
    assert vlanlab.mac_vlan("sw2", "02:00:00:00:10:12") == {20}
    # evidence 3: on the trunk, h10b's ARP for its own subnet is tagged VLAN 20
    arps = [f for f in frames if f.get("arp", {}).get("spa") == "10.10.0.12"]
    assert arps and {f["vlans"][0]["vid"] for f in arps} == {20}
    FAULTS["wrong_pvid"].fix()
    assert recovers("h10b", "10.10.0.11") and recovers("h10b", "10.20.0.11")


def test_vlan_missing_from_trunk(lab):
    FAULTS["trunk_missing_vlan"].inject()
    with Capture("sw1", "tr-sw2", lab / "trunk.pcap") as cap:
        assert not reach("h20b", "10.20.0.11")       # VLAN 20 across the trunk: broken
        assert not reach("h20a", "10.20.0.12")       # (both directions)
        assert not reach("h20b", "10.20.0.1")        # and its gateway is behind sw1
        assert reach("h10b", "10.10.0.11")           # VLAN 10 on the same trunk: fine
        assert reach("h30b", "10.30.0.11")
    frames = cap.frames()
    vids = {f["vlans"][0]["vid"] for f in frames}
    assert 20 in vids                                # sw1 still sends VLAN 20 ...
    from_sw2 = {f["vlans"][0]["vid"] for f in frames if f["src"].endswith(":12")}
    assert from_sw2 == {10, 30}                      # ... but nothing in VLAN 20 comes back
    assert [v["vlan"] for v in vlanlab.bridge_vlans("sw2")["tr-sw1"]] == [10, 30]
    FAULTS["trunk_missing_vlan"].fix()
    assert recovers("h20b", "10.20.0.11") and recovers("h20b", "10.10.0.11")


def test_router_subinterface_down(lab):
    FAULTS["subif_down"].inject()
    r = ping("h10a", "10.20.0.11", count=1, wait=1)
    # symptom: routing to VLAN 20 fails, with ICMP net unreachable from the gateway
    assert not r.ok and "From 10.10.0.1" in r.text and "Unreachable" in r.text
    assert not reach("h20a", "10.20.0.1")
    assert reach("h20a", "10.20.0.12")               # layer 2 inside VLAN 20 is untouched
    assert reach("h10a", "10.10.0.12")
    # evidence: the sub-interface is DOWN and its connected route is gone
    links = {l["ifname"]: l for l in json.loads(nsx("r1", "ip", "-j", "link").stdout)}
    assert "UP" not in links["eth0.20"]["flags"]
    assert "10.20.0.0/24" not in nsx("r1", "ip", "route").stdout
    FAULTS["subif_down"].fix()
    assert recovers("h10a", "10.20.0.11")


def test_mtu_mismatch(lab):
    FAULTS["mtu_mismatch"].inject()
    # small packets and anything up to the 1500 path MTU still work...
    assert ping("h10a", "10.10.0.12", count=2, interval=0.1).ok
    assert ping("h10a", "10.10.0.12", count=2, interval=0.1, size=1472, df=True).ok
    # ...Linux bridge/veth forwarding tolerates MTU + 14 + 4 bytes (room for one
    # VLAN tag), so 1476 B of ICMP payload (1504 B IP) still passes...
    assert ping("h10a", "10.10.0.12", count=2, interval=0.1, size=1476, df=True).ok
    # ...one byte more and the bridge drops it at the 1500-byte port with no
    # ICMP error and no error message: a silent black hole inside the VLAN.
    for size in (1477, 2000, 8972):
        r = ping("h10a", "10.10.0.12", count=2, interval=0.2, wait=1, size=size, df=True)
        assert r.rx == 0 and "too long" not in r.text and "Frag" not in r.text, r.text
    # Across the router a packet that slips through the bridge's 4-byte slack
    # (1501 B IP) reaches r1, an IP hop: it cannot forward it out of eth0.20
    # (MTU 1500) with DF set and sends "fragmentation needed"; h10a caches
    # path MTU 1500 and ping reports it. Bigger packets never reach r1.
    routed = ping("h10a", "10.20.0.11", count=3, interval=0.2, wait=1, size=1473, df=True)
    assert routed.rx == 0 and "mtu=1500" in routed.text, routed.text
    mtus = {l["ifname"]: l["mtu"] for l in json.loads(nsx("sw1", "ip", "-j", "link").stdout)}
    assert mtus["h10a"] == 9000 and mtus["tr-sw2"] == 1500
    FAULTS["mtu_mismatch"].fix()
    nsx("h10a", "ip", "route", "flush", "cache")
    assert ping("h10a", "10.10.0.12", count=2, interval=0.1, size=1472, df=True).ok


def test_duplicate_ip(lab):
    assert reach("h20a", "10.10.0.11")               # router learns h10a's MAC first
    FAULTS["duplicate_ip"].inject()
    # symptom: once h10b talks to the router (after Linux's 1 s ARP locktime),
    # the router's entry for 10.10.0.11 moves to h10b's MAC: h10a is hijacked
    time.sleep(1.2)
    assert ping("h10b", "10.10.0.1", count=1).ok
    assert "02:00:00:00:10:12" in nsx("r1", "ip", "neigh", "show", "10.10.0.11").stdout
    # evidence 1: ARP for 10.10.0.11 from the router side gets two different MACs
    replies = vlanlab.arp_probe("r1", "eth0.10", "10.10.0.11")
    assert {r["mac"] for r in replies} == {"02:00:00:00:10:11", "02:00:00:00:10:12"}
    # evidence 2: duplicate address detection (sender 0.0.0.0, like arping -D) from h10a
    dad = vlanlab.arp_probe("h10a", "eth0", "10.10.0.11", dad=True)
    assert [r["mac"] for r in dad] == ["02:00:00:00:10:12"]
    FAULTS["duplicate_ip"].fix()
    assert vlanlab.arp_probe("h10a", "eth0", "10.10.0.11", dad=True) == []
    assert recovers("h20a", "10.10.0.11") and recovers("h20a", "10.10.0.12")
