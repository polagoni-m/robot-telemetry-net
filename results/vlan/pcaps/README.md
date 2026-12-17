# 802.1Q captures

Traffic: one ping each h10a->h10b, h20a->h20b, h30a->h30b (same VLAN, across the sw1-sw2 trunk), h10a->h20b (routed by r1), and one 1472-byte DF ping h10a->h20b. Captured with `lab/vlan/netdiag.py capture` (AF_PACKET; the VLAN tag is re-inserted from PACKET_AUXDATA as libpcap does). Decoded below with `netdiag.py read`.

| capture | frames | tagged | VLAN IDs seen | max frame (bytes) |
|---|---:|---:|---|---:|
| `trunk_sw1_sw2.pcap` (sw1:tr-sw2) | 19 | 19 | 10, 20, 30 | 1518 |
| `trunk_sw1_r1.pcap` (sw1:tr-r1) | 14 | 14 | 10, 20 | 1518 |
| `access_sw1_h10a.pcap` (sw1:h10a) | 10 | 0 | none (untagged) | 1514 |
| `access_sw2_h20b.pcap` (sw2:h20b) | 10 | 0 | none (untagged) | 1514 |


## trunk_sw1_sw2.pcap (sw1:tr-sw2)

```
02:00:00:00:10:11 > ff:ff:ff:ff:ff:ff vlan 10 len 46 ARP request who-has 10.10.0.12 tell 10.10.0.11
02:00:00:00:10:12 > 02:00:00:00:10:11 vlan 10 len 46 ARP reply 10.10.0.12 is-at 02:00:00:00:10:12
02:00:00:00:10:11 > 02:00:00:00:10:12 vlan 10 len 102 IPv4 10.10.0.11 > 10.10.0.12 ttl 64 ICMP echo-request
02:00:00:00:10:12 > 02:00:00:00:10:11 vlan 10 len 102 IPv4 10.10.0.12 > 10.10.0.11 ttl 64 ICMP echo-reply
02:00:00:00:20:11 > ff:ff:ff:ff:ff:ff vlan 20 len 46 ARP request who-has 10.20.0.12 tell 10.20.0.11
02:00:00:00:20:12 > 02:00:00:00:20:11 vlan 20 len 46 ARP reply 10.20.0.12 is-at 02:00:00:00:20:12
02:00:00:00:20:11 > 02:00:00:00:20:12 vlan 20 len 102 IPv4 10.20.0.11 > 10.20.0.12 ttl 64 ICMP echo-request
02:00:00:00:20:12 > 02:00:00:00:20:11 vlan 20 len 102 IPv4 10.20.0.12 > 10.20.0.11 ttl 64 ICMP echo-reply
02:00:00:00:30:11 > ff:ff:ff:ff:ff:ff vlan 30 len 46 ARP request who-has 10.30.0.12 tell 10.30.0.11
02:00:00:00:30:12 > 02:00:00:00:30:11 vlan 30 len 46 ARP reply 10.30.0.12 is-at 02:00:00:00:30:12
02:00:00:00:30:11 > 02:00:00:00:30:12 vlan 30 len 102 IPv4 10.30.0.11 > 10.30.0.12 ttl 64 ICMP echo-request
02:00:00:00:30:12 > 02:00:00:00:30:11 vlan 30 len 102 IPv4 10.30.0.12 > 10.30.0.11 ttl 64 ICMP echo-reply
02:00:00:00:10:11 > ff:ff:ff:ff:ff:ff vlan 10 len 46 ARP request who-has 10.10.0.1 tell 10.10.0.11
02:00:00:00:00:01 > ff:ff:ff:ff:ff:ff vlan 20 len 46 ARP request who-has 10.20.0.12 tell 10.20.0.1
02:00:00:00:20:12 > 02:00:00:00:00:01 vlan 20 len 46 ARP reply 10.20.0.12 is-at 02:00:00:00:20:12
02:00:00:00:00:01 > 02:00:00:00:20:12 vlan 20 len 102 IPv4 10.10.0.11 > 10.20.0.12 ttl 63 ICMP echo-request
02:00:00:00:20:12 > 02:00:00:00:00:01 vlan 20 len 102 IPv4 10.20.0.12 > 10.10.0.11 ttl 64 ICMP echo-reply
02:00:00:00:00:01 > 02:00:00:00:20:12 vlan 20 len 1518 IPv4 10.10.0.11 > 10.20.0.12 ttl 63 ICMP echo-request
02:00:00:00:20:12 > 02:00:00:00:00:01 vlan 20 len 1518 IPv4 10.20.0.12 > 10.10.0.11 ttl 64 ICMP echo-reply
```

## trunk_sw1_r1.pcap (sw1:tr-r1)

```
02:00:00:00:10:11 > ff:ff:ff:ff:ff:ff vlan 10 len 46 ARP request who-has 10.10.0.12 tell 10.10.0.11
02:00:00:00:20:11 > ff:ff:ff:ff:ff:ff vlan 20 len 46 ARP request who-has 10.20.0.12 tell 10.20.0.11
02:00:00:00:10:11 > ff:ff:ff:ff:ff:ff vlan 10 len 46 ARP request who-has 10.10.0.1 tell 10.10.0.11
02:00:00:00:00:01 > 02:00:00:00:10:11 vlan 10 len 46 ARP reply 10.10.0.1 is-at 02:00:00:00:00:01
02:00:00:00:10:11 > 02:00:00:00:00:01 vlan 10 len 102 IPv4 10.10.0.11 > 10.20.0.12 ttl 64 ICMP echo-request
02:00:00:00:00:01 > ff:ff:ff:ff:ff:ff vlan 20 len 46 ARP request who-has 10.20.0.12 tell 10.20.0.1
02:00:00:00:20:12 > 02:00:00:00:00:01 vlan 20 len 46 ARP reply 10.20.0.12 is-at 02:00:00:00:20:12
02:00:00:00:00:01 > 02:00:00:00:20:12 vlan 20 len 102 IPv4 10.10.0.11 > 10.20.0.12 ttl 63 ICMP echo-request
02:00:00:00:20:12 > 02:00:00:00:00:01 vlan 20 len 102 IPv4 10.20.0.12 > 10.10.0.11 ttl 64 ICMP echo-reply
02:00:00:00:00:01 > 02:00:00:00:10:11 vlan 10 len 102 IPv4 10.20.0.12 > 10.10.0.11 ttl 63 ICMP echo-reply
02:00:00:00:10:11 > 02:00:00:00:00:01 vlan 10 len 1518 IPv4 10.10.0.11 > 10.20.0.12 ttl 64 ICMP echo-request
02:00:00:00:00:01 > 02:00:00:00:20:12 vlan 20 len 1518 IPv4 10.10.0.11 > 10.20.0.12 ttl 63 ICMP echo-request
02:00:00:00:20:12 > 02:00:00:00:00:01 vlan 20 len 1518 IPv4 10.20.0.12 > 10.10.0.11 ttl 64 ICMP echo-reply
02:00:00:00:00:01 > 02:00:00:00:10:11 vlan 10 len 1518 IPv4 10.20.0.12 > 10.10.0.11 ttl 63 ICMP echo-reply
```

## access_sw1_h10a.pcap (sw1:h10a)

```
02:00:00:00:10:11 > ff:ff:ff:ff:ff:ff untagged len 42 ARP request who-has 10.10.0.12 tell 10.10.0.11
02:00:00:00:10:12 > 02:00:00:00:10:11 untagged len 42 ARP reply 10.10.0.12 is-at 02:00:00:00:10:12
02:00:00:00:10:11 > 02:00:00:00:10:12 untagged len 98 IPv4 10.10.0.11 > 10.10.0.12 ttl 64 ICMP echo-request
02:00:00:00:10:12 > 02:00:00:00:10:11 untagged len 98 IPv4 10.10.0.12 > 10.10.0.11 ttl 64 ICMP echo-reply
02:00:00:00:10:11 > ff:ff:ff:ff:ff:ff untagged len 42 ARP request who-has 10.10.0.1 tell 10.10.0.11
02:00:00:00:00:01 > 02:00:00:00:10:11 untagged len 42 ARP reply 10.10.0.1 is-at 02:00:00:00:00:01
02:00:00:00:10:11 > 02:00:00:00:00:01 untagged len 98 IPv4 10.10.0.11 > 10.20.0.12 ttl 64 ICMP echo-request
02:00:00:00:00:01 > 02:00:00:00:10:11 untagged len 98 IPv4 10.20.0.12 > 10.10.0.11 ttl 63 ICMP echo-reply
02:00:00:00:10:11 > 02:00:00:00:00:01 untagged len 1514 IPv4 10.10.0.11 > 10.20.0.12 ttl 64 ICMP echo-request
02:00:00:00:00:01 > 02:00:00:00:10:11 untagged len 1514 IPv4 10.20.0.12 > 10.10.0.11 ttl 63 ICMP echo-reply
```

## access_sw2_h20b.pcap (sw2:h20b)

```
02:00:00:00:20:11 > ff:ff:ff:ff:ff:ff untagged len 42 ARP request who-has 10.20.0.12 tell 10.20.0.11
02:00:00:00:20:12 > 02:00:00:00:20:11 untagged len 42 ARP reply 10.20.0.12 is-at 02:00:00:00:20:12
02:00:00:00:20:11 > 02:00:00:00:20:12 untagged len 98 IPv4 10.20.0.11 > 10.20.0.12 ttl 64 ICMP echo-request
02:00:00:00:20:12 > 02:00:00:00:20:11 untagged len 98 IPv4 10.20.0.12 > 10.20.0.11 ttl 64 ICMP echo-reply
02:00:00:00:00:01 > ff:ff:ff:ff:ff:ff untagged len 42 ARP request who-has 10.20.0.12 tell 10.20.0.1
02:00:00:00:20:12 > 02:00:00:00:00:01 untagged len 42 ARP reply 10.20.0.12 is-at 02:00:00:00:20:12
02:00:00:00:00:01 > 02:00:00:00:20:12 untagged len 98 IPv4 10.10.0.11 > 10.20.0.12 ttl 63 ICMP echo-request
02:00:00:00:20:12 > 02:00:00:00:00:01 untagged len 98 IPv4 10.20.0.12 > 10.10.0.11 ttl 64 ICMP echo-reply
02:00:00:00:00:01 > 02:00:00:00:20:12 untagged len 1514 IPv4 10.10.0.11 > 10.20.0.12 ttl 63 ICMP echo-request
02:00:00:00:20:12 > 02:00:00:00:00:01 untagged len 1514 IPv4 10.20.0.12 > 10.10.0.11 ttl 64 ICMP echo-reply
```
