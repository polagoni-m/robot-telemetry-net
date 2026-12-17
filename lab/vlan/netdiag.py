#!/usr/bin/env python3
"""Small L2/L3 diagnostic tools for the VLAN lab (standard library only).

Run inside a lab namespace, e.g. ``ip netns exec sw1 python3 lab/vlan/netdiag.py ...``.

  capture -i IF -w FILE [-t SEC] [-c N]   AF_PACKET capture to a pcap file
  read FILE [--json]                      decode a pcap: MACs, 802.1Q tags, ARP/IPv4
  arp-probe -i IF --ip A [--dad]          ARP who-has; --dad = duplicate address
                                          detection (sender IP 0.0.0.0, like arping -D)
  dhcp-probe -i IF [--request]            DHCP DISCOVER (and REQUEST): prints the offer
  dns-query --server A NAME               one A query over UDP, prints the answers

Why a capture tool instead of tcpdump: the lab runs without installing
packages. The capture does what libpcap does on Linux: Linux usually hands a
VLAN tag to AF_PACKET as metadata (PACKET_AUXDATA, tp_vlan_tci) instead of in
the frame bytes, so the tag is put back into the frame before it is written.
The resulting pcap opens in tcpdump/Wireshark like any other.
"""
from __future__ import annotations

import argparse
import json
import random
import select
import signal
import socket
import struct
import sys
import time

ETH_P_ALL = 0x0003
ETH_P_8021Q = 0x8100
ETH_P_8021AD = 0x88A8
ETH_P_ARP = 0x0806
ETH_P_IP = 0x0800
SOL_PACKET = 263
PACKET_AUXDATA = 8
TP_STATUS_VLAN_VALID = 1 << 4
TP_STATUS_VLAN_TPID_VALID = 1 << 6
AUXDATA_FMT = "IIIHHHH"  # struct tpacket_auxdata
PACKET_OUTGOING = 4

# ---------------------------------------------------------------- pcap I/O


def pcap_header() -> bytes:
    return struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1)  # LINKTYPE_ETHERNET


def pcap_record(ts: float, frame: bytes, orig_len: int | None = None) -> bytes:
    sec = int(ts)
    usec = int((ts - sec) * 1e6)
    return struct.pack("<IIII", sec, usec, len(frame), orig_len or len(frame)) + frame


def read_pcap(path: str) -> list[dict]:
    """Decode a classic little/big-endian pcap with Ethernet frames."""
    with open(path, "rb") as f:
        data = f.read()
    magic = struct.unpack("<I", data[:4])[0]
    endian = "<" if magic in (0xA1B2C3D4, 0xA1B23C4D) else ">"
    linktype = struct.unpack(endian + "I", data[20:24])[0]
    if linktype != 1:
        raise ValueError(f"{path}: linktype {linktype}, expected Ethernet (1)")
    frames, off = [], 24
    while off + 16 <= len(data):
        sec, usec, incl, orig = struct.unpack(endian + "IIII", data[off:off + 16])
        off += 16
        frame = data[off:off + incl]
        off += incl
        d = decode_frame(frame)
        d["ts"] = sec + usec / 1e6
        d["orig_len"] = orig
        frames.append(d)
    return frames


def mac(b: bytes) -> str:
    return ":".join(f"{x:02x}" for x in b)


def decode_frame(frame: bytes) -> dict:
    """Ethernet + any number of 802.1Q/802.1ad tags + ARP/IPv4 summary."""
    d: dict = {"len": len(frame), "dst": mac(frame[0:6]), "src": mac(frame[6:12]), "vlans": []}
    off = 12
    etype = struct.unpack("!H", frame[off:off + 2])[0]
    while etype in (ETH_P_8021Q, ETH_P_8021AD) and off + 6 <= len(frame):
        tci = struct.unpack("!H", frame[off + 2:off + 4])[0]
        d["vlans"].append({"tpid": etype, "vid": tci & 0x0FFF, "pcp": tci >> 13})
        off += 4
        etype = struct.unpack("!H", frame[off:off + 2])[0]
    d["ethertype"] = etype
    payload = frame[off + 2:]
    if etype == ETH_P_ARP and len(payload) >= 28:
        op = struct.unpack("!H", payload[6:8])[0]
        d["arp"] = {
            "op": "request" if op == 1 else "reply" if op == 2 else str(op),
            "sha": mac(payload[8:14]),
            "spa": socket.inet_ntoa(payload[14:18]),
            "tpa": socket.inet_ntoa(payload[24:28]),
        }
    elif etype == ETH_P_IP and len(payload) >= 20:
        ihl = (payload[0] & 0x0F) * 4
        d["ip"] = {
            "src": socket.inet_ntoa(payload[12:16]),
            "dst": socket.inet_ntoa(payload[16:20]),
            "proto": payload[9],
            "ttl": payload[8],
            "total_len": struct.unpack("!H", payload[2:4])[0],
        }
        if payload[9] == 1 and len(payload) >= ihl + 2:
            d["ip"]["icmp_type"] = payload[ihl]
    return d


def summary_line(d: dict) -> str:
    tags = " ".join(f"vlan {v['vid']}" for v in d["vlans"]) or "untagged"
    s = f"{d['src']} > {d['dst']} {tags} len {d['len']}"
    if "arp" in d:
        a = d["arp"]
        s += f" ARP {a['op']} who-has {a['tpa']} tell {a['spa']}" if a["op"] == "request" else \
            f" ARP reply {a['spa']} is-at {a['sha']}"
    elif "ip" in d:
        ip = d["ip"]
        kind = {1: "ICMP", 6: "TCP", 17: "UDP"}.get(ip["proto"], f"proto {ip['proto']}")
        s += f" IPv4 {ip['src']} > {ip['dst']} ttl {ip['ttl']} {kind}"
        if "icmp_type" in ip:
            s += {0: " echo-reply", 8: " echo-request", 3: " unreachable"}.get(ip["icmp_type"], "")
    else:
        s += f" ethertype 0x{d['ethertype']:04x}"
    return s


# ---------------------------------------------------------------- capture


def capture(iface: str, out: str, seconds: float, count: int) -> int:
    s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(ETH_P_ALL))
    s.setsockopt(SOL_PACKET, PACKET_AUXDATA, 1)
    s.bind((iface, 0))
    stop = False

    def on_signal(*_):
        nonlocal stop
        stop = True

    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)
    n = 0
    deadline = time.monotonic() + seconds if seconds > 0 else None
    with open(out, "wb") as f:
        f.write(pcap_header())
        f.flush()
        print(f"listening on {iface}", file=sys.stderr, flush=True)
        while not stop and (count <= 0 or n < count):
            timeout = 0.1 if deadline is None else max(0.0, min(0.1, deadline - time.monotonic()))
            if deadline is not None and time.monotonic() >= deadline:
                break
            try:
                r, _, _ = select.select([s], [], [], timeout)
            except InterruptedError:
                continue
            if not r:
                continue
            data, anc, _flags, _addr = s.recvmsg(65535, socket.CMSG_SPACE(struct.calcsize(AUXDATA_FMT)))
            for level, ctype, cdata in anc:
                if level == SOL_PACKET and ctype == PACKET_AUXDATA:
                    status, _l, _sl, _mac, _net, tci, tpid = struct.unpack(AUXDATA_FMT, cdata[:20])
                    if status & TP_STATUS_VLAN_VALID:
                        if not status & TP_STATUS_VLAN_TPID_VALID:
                            tpid = ETH_P_8021Q
                        data = data[:12] + struct.pack("!HH", tpid, tci) + data[12:]
            f.write(pcap_record(time.time(), data))
            f.flush()
            n += 1
    print(f"{n} packets captured", file=sys.stderr, flush=True)
    return 0


# ---------------------------------------------------------------- ARP


def iface_mac(iface: str) -> bytes:
    with open(f"/sys/class/net/{iface}/address") as f:
        return bytes.fromhex(f.read().strip().replace(":", ""))


def iface_ipv4(iface: str) -> str | None:
    import fcntl
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        r = fcntl.ioctl(s.fileno(), 0x8915, struct.pack("256s", iface.encode()[:15]))  # SIOCGIFADDR
        return socket.inet_ntoa(r[20:24])
    except OSError:
        return None
    finally:
        s.close()


def arp_probe(iface: str, target: str, dad: bool, count: int, wait: float) -> list[dict]:
    """Send ARP requests for target; return the distinct replies (MAC, count)."""
    s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(ETH_P_ARP))
    s.bind((iface, 0))
    my_mac = iface_mac(iface)
    spa = "0.0.0.0" if dad else (iface_ipv4(iface) or "0.0.0.0")
    req = (b"\xff" * 6 + my_mac + struct.pack("!H", ETH_P_ARP)
           + struct.pack("!HHBBH", 1, ETH_P_IP, 6, 4, 1) + my_mac + socket.inet_aton(spa)
           + b"\x00" * 6 + socket.inet_aton(target))
    seen: dict[str, int] = {}
    tgt = socket.inet_aton(target)
    for _ in range(count):
        s.send(req)
        end = time.monotonic() + wait
        while (left := end - time.monotonic()) > 0:
            r, _, _ = select.select([s], [], [], left)
            if not r:
                break
            pkt = s.recv(2048)
            if len(pkt) < 42 or struct.unpack("!H", pkt[20:22])[0] != 2:
                continue
            if pkt[28:32] == tgt:
                m = mac(pkt[22:28])
                seen[m] = seen.get(m, 0) + 1
    return [{"mac": m, "replies": c} for m, c in sorted(seen.items())]


# ---------------------------------------------------------------- DHCP


def _dhcp_packet(xid: int, chaddr: bytes, msg_type: int, extra: bytes = b"") -> bytes:
    hdr = struct.pack("!BBBBIHHIIII", 1, 1, 6, 0, xid, 0, 0x8000, 0, 0, 0, 0)  # broadcast flag
    hdr += chaddr + b"\x00" * 10 + b"\x00" * 192
    opts = b"\x63\x82\x53\x63" + bytes([53, 1, msg_type]) + extra
    opts += bytes([55, 4, 1, 3, 6, 15]) + b"\xff"
    return hdr + opts


def _dhcp_parse(pkt: bytes) -> dict | None:
    if len(pkt) < 240 or pkt[236:240] != b"\x63\x82\x53\x63":
        return None
    d = {"xid": struct.unpack("!I", pkt[4:8])[0], "yiaddr": socket.inet_ntoa(pkt[16:20])}
    i = 240
    while i < len(pkt) and pkt[i] != 255:
        if pkt[i] == 0:
            i += 1
            continue
        code, ln = pkt[i], pkt[i + 1]
        val = pkt[i + 2:i + 2 + ln]
        if code == 53:
            d["type"] = {2: "OFFER", 5: "ACK", 6: "NAK"}.get(val[0], str(val[0]))
        elif code == 1:
            d["netmask"] = socket.inet_ntoa(val)
        elif code == 3:
            d["router"] = socket.inet_ntoa(val[:4])
        elif code == 6:
            d["dns"] = [socket.inet_ntoa(val[j:j + 4]) for j in range(0, len(val), 4)]
        elif code == 15:
            d["domain"] = val.decode(errors="replace")
        elif code == 51:
            d["lease_s"] = struct.unpack("!I", val)[0]
        elif code == 54:
            d["server"] = socket.inet_ntoa(val)
        i += 2 + ln
    return d


def dhcp_probe(iface: str, request: bool, timeout: float) -> dict:
    """DISCOVER (+ REQUEST) from a UDP socket bound to the interface.

    The broadcast flag is set, so the server broadcasts its answers and the
    client needs no address yet. Returns {"offer": ..., "ack": ...}.
    """
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, iface.encode())
    s.bind(("0.0.0.0", 68))
    chaddr = iface_mac(iface)
    xid = random.getrandbits(32)

    def exchange(pkt: bytes, want: tuple[str, ...]) -> dict | None:
        end = time.monotonic() + timeout
        s.sendto(pkt, ("255.255.255.255", 67))
        while (left := end - time.monotonic()) > 0:
            r, _, _ = select.select([s], [], [], left)
            if not r:
                return None
            d = _dhcp_parse(s.recv(4096))
            if d and d["xid"] == xid and d.get("type") in want:
                return d
        return None

    result: dict = {"offer": exchange(_dhcp_packet(xid, chaddr, 1), ("OFFER",))}
    if request and result["offer"]:
        o = result["offer"]
        extra = bytes([50, 4]) + socket.inet_aton(o["yiaddr"]) + bytes([54, 4]) + socket.inet_aton(o["server"])
        result["ack"] = exchange(_dhcp_packet(xid, chaddr, 3, extra), ("ACK", "NAK"))
    return result


# ---------------------------------------------------------------- DNS


def dns_query(server: str, name: str, timeout: float) -> dict:
    qid = random.getrandbits(16)
    q = struct.pack("!HHHHHH", qid, 0x0100, 1, 0, 0, 0)
    q += b"".join(bytes([len(p)]) + p.encode() for p in name.rstrip(".").split(".")) + b"\x00"
    q += struct.pack("!HH", 1, 1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(timeout)
    s.sendto(q, (server, 53))
    resp = s.recv(4096)
    rid, flags, _qd, an = struct.unpack("!HHHH", resp[:8])
    if rid != qid:
        raise RuntimeError("DNS id mismatch")
    off = len(q)
    answers = []
    for _ in range(an):
        if resp[off] & 0xC0 == 0xC0:
            off += 2
        else:
            while resp[off]:
                off += resp[off] + 1
            off += 1
        rtype, _cls, ttl, rdlen = struct.unpack("!HHIH", resp[off:off + 10])
        off += 10
        if rtype == 1:
            answers.append({"a": socket.inet_ntoa(resp[off:off + 4]), "ttl": ttl})
        off += rdlen
    return {"rcode": flags & 0x0F, "answers": answers}


# ---------------------------------------------------------------- CLI


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("capture")
    c.add_argument("-i", "--iface", required=True)
    c.add_argument("-w", "--write", required=True)
    c.add_argument("-t", "--seconds", type=float, default=0)
    c.add_argument("-c", "--count", type=int, default=0)
    r = sub.add_parser("read")
    r.add_argument("file")
    r.add_argument("--json", action="store_true")
    a = sub.add_parser("arp-probe")
    a.add_argument("-i", "--iface", required=True)
    a.add_argument("--ip", required=True)
    a.add_argument("--dad", action="store_true")
    a.add_argument("--count", type=int, default=3)
    a.add_argument("--wait", type=float, default=0.3)
    h = sub.add_parser("dhcp-probe")
    h.add_argument("-i", "--iface", required=True)
    h.add_argument("--request", action="store_true")
    h.add_argument("--timeout", type=float, default=3)
    q = sub.add_parser("dns-query")
    q.add_argument("--server", required=True)
    q.add_argument("name")
    q.add_argument("--timeout", type=float, default=2)
    args = p.parse_args(argv)

    if args.cmd == "capture":
        return capture(args.iface, args.write, args.seconds, args.count)
    if args.cmd == "read":
        frames = read_pcap(args.file)
        if args.json:
            json.dump(frames, sys.stdout, indent=1)
            print()
        else:
            for d in frames:
                print(summary_line(d))
        return 0
    if args.cmd == "arp-probe":
        replies = arp_probe(args.iface, args.ip, args.dad, args.count, args.wait)
        print(json.dumps({"target": args.ip, "dad": args.dad, "replies": replies}))
        # like arping -D: non-zero if anybody answered for the address
        return 1 if (args.dad and replies) or len(replies) > 1 else 0
    if args.cmd == "dhcp-probe":
        res = dhcp_probe(args.iface, args.request, args.timeout)
        print(json.dumps(res))
        return 0 if res["offer"] else 1
    if args.cmd == "dns-query":
        print(json.dumps(dns_query(args.server, args.name, args.timeout)))
        return 0
    return 2


if __name__ == "__main__":
    sys.exit(main())
