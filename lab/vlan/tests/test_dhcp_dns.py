"""DHCP and DNS per VLAN with dnsmasq on the router sub-interfaces.

Skipped when dnsmasq is not installed (the lab never installs packages);
the CI job installs dnsmasq-base and sets RTN_LAB_REQUIRE_DNSMASQ=1.
"""
import os

import pytest

import vlanlab
from vlanlab import nsx, ping


@pytest.fixture
def dnsmasq(lab):
    if not vlanlab.dnsmasq_path():
        if os.environ.get("RTN_LAB_REQUIRE_DNSMASQ") == "1":
            pytest.fail("dnsmasq required but not installed")
        pytest.skip("dnsmasq not installed")
    procs = []

    def start(**kw):
        p = vlanlab.start_dnsmasq(**kw)
        procs.append(p)
        return p

    yield start
    for p in procs:
        vlanlab.stop(p)


def apply_lease(ns, ack):
    nsx(ns, "ip", "addr", "flush", "dev", "eth0")
    nsx(ns, "ip", "addr", "add", f"{ack['yiaddr']}/24", "dev", "eth0")
    nsx(ns, "ip", "route", "replace", "default", "via", ack["router"])


def test_each_vlan_gets_its_own_scope_gateway_and_dns(dnsmasq):
    dnsmasq()
    for host, vlan in (("h10b", 10), ("h20b", 20)):
        res = vlanlab.dhcp_probe(host)
        ack = res.get("ack")
        assert ack and ack["type"] == "ACK", res
        assert ack["yiaddr"].startswith(f"10.{vlan}.0.1")      # .100-.149 pool
        assert ack["router"] == f"10.{vlan}.0.1"
        assert ack["dns"] == [f"10.{vlan}.0.1"]
        assert ack["netmask"] == "255.255.255.0"
        apply_lease(host, ack)
        assert ping(host, f"10.{vlan}.0.1", count=2, interval=0.1).ok
    # DHCP crossed the inter-switch trunk (h10b/h20b sit on sw2, the server on r1)
    assert ping("h10b", vlanlab.dhcp_probe("h20b", request=False)["offer"]["server"], count=1).ok


def test_dns_names_resolve_from_both_vlans(dnsmasq):
    dnsmasq()
    for host, server in (("h10a", "10.10.0.1"), ("h20a", "10.20.0.1")):
        for name, addr in vlanlab.DNS_RECORDS.items():
            ans = vlanlab.dns_query(host, server, name)
            assert ans["rcode"] == 0 and [a["a"] for a in ans["answers"]] == [addr]
    nx = vlanlab.dns_query("h10a", "10.10.0.1", "missing.robots.lab")
    assert nx["rcode"] == 3 and not nx["answers"]                  # NXDOMAIN, not a timeout


def test_dhcp_scope_exhausted(dnsmasq):
    dnsmasq(vlan20_pool=("10.20.0.100", "10.20.0.100"))           # a pool of one address
    first = vlanlab.dhcp_probe("h20a")
    assert first.get("ack") and first["ack"]["yiaddr"] == "10.20.0.100", first
    second = vlanlab.dhcp_probe("h20b", timeout=3)
    assert second["offer"] is None                                  # symptom: no OFFER at all
    log = open("/run/dnsmasq-lab.log").read()
    assert "no address available" in log                           # evidence: server log
    assert vlanlab.dhcp_probe("h10b").get("ack")                    # other VLANs unaffected
