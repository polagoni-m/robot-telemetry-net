# VLAN lab runbook

Verification and fault-finding procedures for the software switch lab in
[`lab/vlan/`](../lab/vlan/). The lab is **software only**: Linux bridges,
veth pairs and network namespaces on one kernel. The commands are the same
`iproute2` commands used on any Linux-based switch or router, but none of
this was run on switch hardware.

Start a lab shell (no sudo; everything disappears when the shell exits):

```bash
scripts/vlan_lab.sh shell
[vlan-lab]# ip netns exec sw1 bridge vlan show
```

Every namespace is a device: `sw1`, `sw2` (switches), `r1` (router),
`h10a h20a h30a h10b h20b h30b` (hosts; the digits are the VLAN). Prefix a
command with `ip netns exec <device>` to run it "on" that device.
`lab/vlan/netdiag.py` stands in for `tcpdump` and `arping`, which the lab
does not assume are installed; if they are, use them the same way.

## 1. Verify a healthy network

| Check | Command | Expected |
|---|---|---|
| Bridge is VLAN-aware | `ip netns exec sw1 ip -d link show br0 \| grep -o 'vlan_filtering [01]'` | `vlan_filtering 1` |
| Port membership | `ip netns exec sw1 bridge vlan show` | access ports: one VLAN, `PVID Egress Untagged`; trunks: 10 20 30 (sw1-sw2) or 10 20 (to r1), no flags |
| MAC table per VLAN | `ip netns exec sw1 bridge fdb show br br0 \| grep -v permanent` | each host MAC learned in its own VLAN; router MAC in 10 and 20 on `tr-r1` |
| Router sub-interfaces | `ip netns exec r1 ip -d -br link; ip netns exec r1 ip route` | `eth0.10`, `eth0.20` UP; connected routes 10.10.0.0/24, 10.20.0.0/24 |
| Forwarding on | `ip netns exec r1 sysctl net.ipv4.ip_forward` | `1` |
| Reachability | `ip netns exec h10a ping -c3 10.20.0.11` | replies with `ttl=63` (one routed hop); same VLAN `ttl=64` |
| Tags on the trunk | `ip netns exec sw1 python3 lab/vlan/netdiag.py capture -i tr-sw2 -w /run/t.pcap -t 5` then `python3 lab/vlan/netdiag.py read /run/t.pcap` | every frame `vlan <id>`; id = VLAN of the host end |
| No tags on access ports | same on `-i h10a` | every frame `untagged` |

Intended policy (checked by `test_connectivity_matrix_matches_policy` and
recorded in [`results/vlan/connectivity_matrix.md`](../results/vlan/connectivity_matrix.md)):
same VLAN always reachable, VLAN 10 <-> 20 through r1, VLAN 30 closed (no
gateway; from VLAN 10/20 the router answers *Destination Net Unreachable*).

802.1Q adds 4 bytes: a 1500-byte IP packet is a 1514-byte frame on an access
port and 1518 bytes on a trunk (FCS not counted; measured in
[`results/vlan/pcaps/README.md`](../results/vlan/pcaps/README.md)). On
hardware the trunk ports must accept 1522-byte frames with FCS; the Linux
bridge and veth already allow MTU + 14 + 4.

## 2. Fault drills

Each drill is automated in [`lab/vlan/tests/test_faults.py`](../lab/vlan/tests/test_faults.py)
(and DHCP in `test_dhcp_dns.py`); the evidence from the last run is in
[`results/vlan/faults.md`](../results/vlan/faults.md).

### Wrong PVID on an access port
- **Symptom:** one host loses its whole subnet and its gateway; everything else is fine.
- **Diagnose:** `bridge vlan show dev <port>` (wrong VLAN, `PVID Egress Untagged`);
  `bridge fdb show br br0 | grep <host MAC>` shows the MAC learned in the wrong VLAN;
  a capture on the trunk shows the host's ARP requests tagged with the wrong VLAN ID.
- **Fix:** `bridge vlan del dev <port> vid <wrong>; bridge vlan add dev <port> vid <right> pvid untagged`.

### VLAN missing from the trunk allowed list
- **Symptom:** only one VLAN fails, and only between the two switches; the same VLAN works within one switch, other VLANs cross the trunk fine.
- **Diagnose:** compare `bridge vlan show dev <trunk>` on **both** ends; a capture on the trunk shows the VLAN leaving one side and nothing coming back (the far switch drops it on ingress).
- **Fix:** `bridge vlan add dev <trunk port> vid <id>` on the side where it is missing.

### Router sub-interface down
- **Symptom:** inter-VLAN traffic to one VLAN fails, hosts in it cannot reach their gateway, but they still reach each other; senders in other VLANs get *Destination Net Unreachable* from their gateway.
- **Diagnose:** `ip -br link` on the router (`eth0.20 DOWN`), `ip route` (the connected route for the subnet is gone).
- **Fix:** `ip link set eth0.20 up` (and find out why it went down).

### DHCP scope exhausted
- **Symptom:** new devices in one VLAN get no address (no OFFER at all); devices with a lease and other VLANs are fine.
- **Diagnose:** `netdiag.py dhcp-probe -i eth0` from an affected host (no offer); the server log has `no address available`; count the leases against the pool size.
- **Fix:** enlarge the pool, shorten the lease time, or remove stale leases/reservations.
- Requires dnsmasq (installed, or an unpacked binary named by `RTN_DNSMASQ`); skipped where neither exists (see [Limits](#limits)).
- Lab note: dnsmasq pings a candidate address before offering it, which delays the OFFER by about 3 s; a client with a short timeout then sees "no OFFER" although the pool is fine. The lab starts dnsmasq with `--no-ping`.

### MTU mismatch
- **Symptom:** small packets work, ping works, but large transfers stall inside the VLAN; through the router the sender is told the path MTU.
- **Diagnose:** DF pings with growing size: `ping -M do -s 1472 <peer>` works, larger sizes get no reply and **no error** inside the VLAN (the bridge drops oversize frames silently). Through r1 the first oversize packet that reaches it triggers *Frag needed and DF set (mtu = 1500)*; `ip route get <dst>` then shows the cached `mtu 1500`. `ip -br link` / `ip link show` on every hop shows the odd MTU out.
- **Fix:** one MTU per L2 domain on every port (hosts, access ports, trunks, router sub-interfaces).

### Duplicate IP address
- **Symptom:** intermittent: traffic for the address goes to whichever host last sent an ARP to the router (the router's ARP entry flips between the two MACs).
- **Diagnose:** `netdiag.py arp-probe -i eth0.10 --ip <addr>` on the router gets replies from **two MACs**; duplicate address detection from the legitimate host (`netdiag.py arp-probe --dad`, like `arping -D`, sender 0.0.0.0) gets a reply although nobody else should own the address; `ip neigh show <addr>` on the router changes MAC over time.
- **Fix:** re-address the wrong host (or fix the DHCP reservation / static config), then `ip neigh flush` on the router.

## Limits

- Software only: Linux bridges in network namespaces on one kernel. No switch ASIC, no PHYs, no STP/LACP, no real cabling faults (duplex, CRC errors, optics).
- Latency and throughput numbers measure veth + bridge + namespace forwarding in a VM; they say nothing about a real switch.
- The DHCP/DNS part needs `dnsmasq`; the lab never installs packages, so it is skipped where dnsmasq is absent. Without root: `apt-get download dnsmasq-base && dpkg -x dnsmasq-base_*.deb .tools/dnsmasq`, then set `RTN_DNSMASQ=$PWD/.tools/dnsmasq/usr/sbin/dnsmasq`.
