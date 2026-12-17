#!/usr/bin/env python3
"""Regenerate results/vlan/: connectivity matrix, 802.1Q captures, latency and
throughput per path (same VLAN vs routed), and fault-drill evidence.

Run through scripts/vlan_lab.sh measure (needs the lab namespace).
  --quick   1 run per path and shorter durations (output: results/vlan-quick/)
"""
from __future__ import annotations

import argparse
import csv
import json
import os
import platform
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import netdiag  # noqa: E402
import vlanlab  # noqa: E402
from vlanlab import FAULTS, GATEWAYS, HOSTS, Capture, nsx, ping  # noqa: E402

PORT = 47100


def tools() -> dict[str, str]:
    build = Path(os.environ.get("RTN_BUILD", vlanlab.ROOT / "build-release"))
    found = {n: str(build / "tools" / n) for n in ("telemetry_server", "telemetry_client", "rtn_loadgen")}
    missing = [p for p in found.values() if not Path(p).exists()]
    if missing:
        sys.exit(f"missing {missing}: build with cmake --build {build}")
    return found


def sh_block(title: str, ns: str, *cmd: str) -> str:
    r = nsx(ns, *cmd, check=False)
    return f"$ ip netns exec {ns} {' '.join(cmd)}\n{r.stdout.rstrip()}\n"


# ------------------------------------------------------------------ matrix


def connectivity(out: Path) -> None:
    targets = [(n, HOSTS[n][1]) for n in HOSTS] + [(f"gw{v}", ip) for v, ip in GATEWAYS.items()]
    rows = []
    for src in HOSTS:
        for name, ip in targets:
            if name == src:
                continue
            r = ping(src, ip, count=5, interval=0.1, wait=0.5, deadline=3)
            want = vlanlab.expected_reachable(src, ip)
            rows.append({"src": src, "dst": name, "dst_ip": ip, "expected": "allow" if want else "block",
                         "result": "reply" if r.ok else "no reply", "rx_of_5": r.rx,
                         "rtt_avg_ms": r.rtt_avg if r.ok else "",
                         "match": "yes" if r.ok == want else "NO"})
    with open(out / "connectivity_matrix.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0]), lineterminator="\n")
        w.writeheader()
        w.writerows(rows)
    cols = [n for n, _ in targets]
    with open(out / "connectivity_matrix.md", "w") as f:
        f.write("Rows = source, columns = destination. `ok` = replies (5 pings), `--` = no reply.\n"
                "Expected: same VLAN always; VLAN 10 <-> 20 via r1; VLAN 30 isolated.\n\n")
        f.write("| from \\ to | " + " | ".join(cols) + " |\n|---|" + "---|" * len(cols) + "\n")
        for src in HOSTS:
            cells = []
            for c in cols:
                if c == src:
                    cells.append("")
                    continue
                r = next(x for x in rows if x["src"] == src and x["dst"] == c)
                cell = "ok" if r["result"] == "reply" else "--"
                cells.append(cell + ("" if r["match"] == "yes" else " (UNEXPECTED)"))
            f.write(f"| {src} | " + " | ".join(cells) + " |\n")
        bad = [r for r in rows if r["match"] != "yes"]
        f.write(f"\n{len(rows)} pairs, {len(rows) - len(bad)} as expected.\n")
    print(f"connectivity: {len(rows)} pairs, {sum(r['match'] != 'yes' for r in rows)} unexpected")


# ------------------------------------------------------------------ captures


def captures(out: Path) -> None:
    pdir = out / "pcaps"
    pdir.mkdir(exist_ok=True)
    plan = {
        "trunk_sw1_sw2": ("sw1", "tr-sw2"),
        "trunk_sw1_r1": ("sw1", "tr-r1"),
        "access_sw1_h10a": ("sw1", "h10a"),
        "access_sw2_h20b": ("sw2", "h20b"),
    }
    caps = {k: Capture(ns, ifc, pdir / f"{k}.pcap") for k, (ns, ifc) in plan.items()}
    for h in HOSTS:  # start with empty ARP caches so ARP shows up in the captures
        nsx(h, "ip", "neigh", "flush", "all")
    nsx("r1", "ip", "neigh", "flush", "all")
    for c in caps.values():
        c.__enter__()
    traffic = [("h10a", "10.10.0.12", None), ("h20a", "10.20.0.12", None), ("h30a", "10.30.0.12", None),
               ("h10a", "10.20.0.12", None), ("h10a", "10.20.0.12", 1472)]
    for src, dst, size in traffic:
        ping(src, dst, count=1, size=size, df=size is not None)
    summary = ["# 802.1Q captures", "",
               "Traffic: one ping each h10a->h10b, h20a->h20b, h30a->h30b (same VLAN, across the "
               "sw1-sw2 trunk), h10a->h20b (routed by r1), and one 1472-byte DF ping h10a->h20b. "
               "Captured with `lab/vlan/netdiag.py capture` (AF_PACKET; the VLAN tag is "
               "re-inserted from PACKET_AUXDATA as libpcap does). Decoded below with "
               "`netdiag.py read`.", ""]
    summary += ["| capture | frames | tagged | VLAN IDs seen | max frame (bytes) |", "|---|---:|---:|---|---:|"]
    decoded = []
    for k, c in caps.items():
        fr = c.frames()
        vids = sorted({v["vid"] for f in fr for v in f["vlans"]})
        tagged = sum(1 for f in fr if f["vlans"])
        summary.append(f"| `{k}.pcap` ({plan[k][0]}:{plan[k][1]}) | {len(fr)} | {tagged} | "
                       f"{', '.join(map(str, vids)) or 'none (untagged)'} | {max(f['len'] for f in fr)} |")
        decoded.append(f"\n## {k}.pcap ({plan[k][0]}:{plan[k][1]})\n\n```")
        decoded += [netdiag.summary_line(f) for f in fr]
        decoded.append("```")
    (out / "pcaps" / "README.md").write_text("\n".join(summary + [""] + decoded) + "\n")
    print("\n".join(summary))


# ------------------------------------------------------------------ performance

PATHS = [
    ("same VLAN 10, across sw2-sw1 trunk", "h10b"),
    ("VLAN 20 -> 10, routed by r1 (sw1 hairpin)", "h20a"),
    ("VLAN 20 -> 10, routed, across trunk + r1", "h20b"),
]


def ping_percentiles(src: str, dst: str, n: int) -> dict:
    r = nsx(src, "ping", "-n", "-c", str(n), "-i", "0.002", "-W", "1", dst,
            check=False, timeout=n * 0.01 + 30)
    times = [float(x) for x in re.findall(r"time=([\d.]+) ms", r.stdout)]
    times.sort()
    if not times:
        return {"ping_rx": 0}
    q = statistics.quantiles(times, n=100, method="inclusive")
    return {"ping_rx": len(times), "ping_tx": n, "ping_p50_ms": round(q[49], 3), "ping_p99_ms": round(q[98], 3)}


def perf(out: Path, quick: bool) -> None:
    t = tools()
    runs = 1 if quick else 3
    dur = 2 if quick else 5
    raw = out / "raw"
    raw.mkdir(exist_ok=True)
    (raw / "loadgen.csv").unlink(missing_ok=True)  # rtn_loadgen appends; keep only this run
    rows = []
    for label, client in PATHS:
        for run in range(1, runs + 1):
            srv = subprocess.Popen(["ip", "netns", "exec", "h10a", t["telemetry_server"], "--bind", "10.10.0.11",
                                    "--port", str(PORT), "--rate", "500", "--stats-ms", "0",
                                    "--idle-timeout-ms", "5000"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                time.sleep(0.4)
                row = {"path": label, "client": client, "server": "h10a", "run": run}
                row.update(ping_percentiles(client, "10.10.0.11", 500 if not quick else 200))
                js = raw / f"{client}_run{run}_telemetry.json"
                nsx(client, t["telemetry_client"], "--host", "10.10.0.11", "--port", str(PORT),
                    "--udp-port", str(PORT + 1), "--duration", str(dur), "--cmd-rate", "20",
                    "--idle-timeout-ms", "5000", "--stats-ms", "0", "--json", str(js), timeout=dur + 30)
                c = json.loads(js.read_text())
                row.update({"udp_sent_expected": c["udp"]["expected"], "udp_loss_pct": c["udp"]["loss_pct"],
                            "udp_one_way_p50_ms": round(c["udp_one_way"]["p50_us"] / 1000, 3),
                            "udp_one_way_p99_ms": round(c["udp_one_way"]["p99_us"] / 1000, 3),
                            "cmd_rtt_p50_ms": round(c["commands"]["rtt"]["p50_us"] / 1000, 3)})
                csvp = raw / "loadgen.csv"
                for kind, args in (("pingpong", ["--clients", "1", "--size", "64", "--window", "1"]),
                                   ("bulk", ["--clients", "4", "--threads", "2", "--size", "16384",
                                             "--window", "16"])):
                    nsx(client, t["rtn_loadgen"], "--mode", "tcp", "--host", "10.10.0.11", "--port", str(PORT),
                        *args, "--duration", str(dur), "--warmup", "1", "--label", f"{client}|{run}|{kind}",
                        "--csv", str(csvp), timeout=dur + 30)
                with open(csvp) as f:
                    lg = {r["label"]: r for r in csv.DictReader(f)}
                pp, bulk = lg[f"{client}|{run}|pingpong"], lg[f"{client}|{run}|bulk"]
                row.update({"tcp_pingpong_p50_ms": round(float(pp["rtt_p50_us"]) / 1000, 3),
                            "tcp_pingpong_p99_ms": round(float(pp["rtt_p99_us"]) / 1000, 3),
                            "tcp_bulk_mb_per_s": float(bulk["mb_per_s"])})
                rows.append(row)
                print(f"perf {label} run {run}: {row}", flush=True)
            finally:
                vlanlab.stop(srv)
    fields = list(dict.fromkeys(k for r in rows for k in r))
    with open(out / "perf_runs.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields, lineterminator="\n")
        w.writeheader()
        w.writerows(rows)
    metrics = ["ping_p50_ms", "ping_p99_ms", "tcp_pingpong_p50_ms", "tcp_pingpong_p99_ms", "tcp_bulk_mb_per_s",
               "udp_one_way_p50_ms", "udp_one_way_p99_ms", "udp_loss_pct", "cmd_rtt_p50_ms"]
    with open(out / "perf_summary.md", "w") as f:
        f.write(f"Median of {runs} run(s) per path; server (telemetry_server) in h10a. Per-run rows: "
                "perf_runs.csv. veth + Linux bridge + router namespace on one kernel: software numbers.\n\n")
        f.write("| path | " + " | ".join(metrics) + " |\n|---|" + "---:|" * len(metrics) + "\n")
        for label, client in PATHS:
            rs = [r for r in rows if r["client"] == client]
            vals = [statistics.median(r[m] for r in rs) for m in metrics]
            f.write(f"| {label} ({client}) | " + " | ".join(f"{v:g}" for v in vals) + " |\n")
    print((out / "perf_summary.md").read_text())


# ------------------------------------------------------------------ faults


def faults(out: Path, tmp: Path) -> None:
    md = ["# Fault drills: measured evidence", "",
          "Generated by `lab/vlan/measure.py`. Each drill starts from a fresh topology, injects one "
          "fault, records the symptom and the diagnostic output, applies the fix and measures the "
          "time to the first echo reply afterwards. All output below is verbatim from the run.", ""]

    def section(title: str) -> None:
        md.extend(["", f"## {title}", ""])

    def block(text: str) -> None:
        md.extend(["```", text.rstrip(), "```", ""])

    def pingline(src: str, dst: str, **kw) -> str:
        r = ping(src, dst, **kw)
        last = [ln for ln in r.text.splitlines() if ln.strip()]
        detail = [ln for ln in last if "From " in ln or "local error" in ln][:2]
        return f"ping {src} -> {dst} {kw.get('size', '') and 'size ' + str(kw['size'])}: " \
               f"{r.rx}/{r.tx} replies" + (f"  [{'; '.join(detail)}]" if detail else "")

    def recovery(src: str, dst: str) -> str:
        t = vlanlab.wait_reachable(src, dst, timeout=10)
        return f"after fix: {src} -> {dst} first reply after {t:.2f} s" if t is not None \
            else f"after fix: {src} -> {dst} NO reply within 10 s"

    q = dict(count=3, interval=0.2, wait=1)

    # 1 wrong PVID
    vlanlab.up()
    f = FAULTS["wrong_pvid"]
    section("1. " + f.title)
    f.inject()
    with Capture("sw1", "tr-sw2", tmp / "pvid.pcap") as cap:
        lines = [pingline("h10b", "10.10.0.11", **q), pingline("h10b", "10.10.0.1", **q),
                 pingline("h20a", "10.10.0.12", **q)]
    arps = [netdiag.summary_line(x) for x in cap.frames() if x.get("arp", {}).get("spa") == "10.10.0.12"]
    md.append("Symptom:")
    block("\n".join(lines))
    md.append("Diagnosis (switch port VLAN membership, MAC table, trunk capture):")
    block(sh_block("", "sw2", "bridge", "vlan", "show", "dev", "h10b")
          + sh_block("", "sw2", "bridge", "fdb", "show", "br", "br0", "vlan", "20")
          + "$ netdiag.py capture -i tr-sw2 (on sw1), h10b's ARP:\n" + "\n".join(arps[:3]))
    f.fix()
    md.append("Fix: `bridge vlan del dev h10b vid 20; bridge vlan add dev h10b vid 10 pvid untagged`")
    block(recovery("h10b", "10.10.0.11"))

    # 2 trunk missing VLAN
    vlanlab.up()
    f = FAULTS["trunk_missing_vlan"]
    section("2. " + f.title)
    f.inject()
    with Capture("sw1", "tr-sw2", tmp / "trunk.pcap") as cap:
        lines = [pingline("h20b", "10.20.0.11", **q), pingline("h20a", "10.20.0.12", **q),
                 pingline("h20b", "10.20.0.1", **q), pingline("h10b", "10.10.0.11", **q)]
    fr = cap.frames()
    sent = sorted({x["vlans"][0]["vid"] for x in fr if not x["src"].endswith(":12")})
    back = sorted({x["vlans"][0]["vid"] for x in fr if x["src"].endswith(":12")})
    md.append("Symptom (VLAN 20 broken across the trunk, VLAN 10 fine):")
    block("\n".join(lines))
    md.append("Diagnosis:")
    block(sh_block("", "sw2", "bridge", "vlan", "show", "dev", "tr-sw1")
          + sh_block("", "sw1", "bridge", "vlan", "show", "dev", "tr-sw2")
          + f"capture on sw1:tr-sw2: VLAN IDs leaving sw1 {sent}, VLAN IDs arriving from sw2 hosts {back}")
    f.fix()
    md.append("Fix: `bridge vlan add dev tr-sw1 vid 20` on sw2")
    block(recovery("h20b", "10.20.0.11") + "\n" + recovery("h20b", "10.10.0.11"))

    # 3 sub-interface down
    vlanlab.up()
    f = FAULTS["subif_down"]
    section("3. " + f.title)
    f.inject()
    md.append("Symptom:")
    block("\n".join([pingline("h10a", "10.20.0.11", **q), pingline("h20a", "10.20.0.1", **q),
                     pingline("h20a", "10.20.0.12", **q)]))
    md.append("Diagnosis:")
    block(sh_block("", "r1", "ip", "-br", "link") + sh_block("", "r1", "ip", "route"))
    f.fix()
    md.append("Fix: `ip link set eth0.20 up` on r1 (the connected route comes back with it)")
    block(recovery("h10a", "10.20.0.11"))

    # 4 MTU
    vlanlab.up()
    f = FAULTS["mtu_mismatch"]
    section("4. " + f.title)
    f.inject()
    lines = []
    for size in (1472, 1473, 1476, 1477, 2000, 8972):
        lines.append(pingline("h10a", "10.10.0.12", count=2, interval=0.2, wait=1, size=size, df=True))
    for size in (1472, 1473, 2000):
        lines.append(pingline("h10a", "10.20.0.11", count=2, interval=0.2, wait=1, size=size, df=True))
    md.append("Symptom: DF pings from h10a (MTU 9000) by ICMP payload size; IP packet = size + 28.")
    block("\n".join(lines))
    md.append("Diagnosis:")
    block(sh_block("", "sw1", "ip", "-br", "link") + sh_block("", "h10a", "ip", "-d", "link", "show", "eth0")
          .split("\n    ")[0] + "\n" + sh_block("", "h10a", "ip", "route", "get", "10.20.0.11"))
    f.fix()
    nsx("h10a", "ip", "route", "flush", "cache")
    md.append("Fix: same MTU on every port of the L2 domain (`ip link set eth0 mtu 1500` on h10a and its port)")
    block(pingline("h10a", "10.10.0.12", count=2, interval=0.2, wait=1, size=1472, df=True))

    # 5 duplicate IP
    vlanlab.up()
    f = FAULTS["duplicate_ip"]
    section("5. " + f.title)
    ping("h20a", "10.10.0.11", count=1)
    f.inject()
    seq = []
    # Linux updates an existing ARP entry from any ARP request it receives
    # (after the 1 s locktime), so whichever host last talked to the router
    # owns 10.10.0.11 in the router's cache. Alternate the two hosts.
    for who in ("h10a", "h10b", "h10a", "h10b"):
        time.sleep(1.2)
        nsx(who, "ip", "neigh", "flush", "dev", "eth0")
        ping(who, "10.10.0.1", count=1)
        entry = nsx("r1", "ip", "neigh", "show", "10.10.0.11").stdout.strip()
        seq.append(f"after {who} ARPs for its gateway: r1 has {entry}")
    md.append("Symptom: traffic routed to 10.10.0.11 goes to whichever host last sent an ARP to the "
              "router. Pings from VLAN 20 keep getting replies, from whichever host currently owns the cache entry:")
    block("\n".join(seq))
    md.append("Diagnosis (ARP probe from r1 eth0.10, and duplicate address detection from h10a, "
              "sender 0.0.0.0 like `arping -D`):")
    block("r1 eth0.10 who-has 10.10.0.11: " + json.dumps(vlanlab.arp_probe("r1", "eth0.10", "10.10.0.11"))
          + "\nh10a DAD 10.10.0.11:          " + json.dumps(vlanlab.arp_probe("h10a", "eth0", "10.10.0.11", dad=True)))
    f.fix()
    md.append("Fix: give h10b its own address again and flush the router's ARP entry")
    block("h10a DAD 10.10.0.11 after fix: " + json.dumps(vlanlab.arp_probe("h10a", "eth0", "10.10.0.11", dad=True))
          + "\n" + recovery("h20a", "10.10.0.12"))

    # 6 DHCP
    section("6. DHCP scope exhausted (VLAN 20 pool of one address)")
    if not vlanlab.dnsmasq_path():
        md.append("Not run here: dnsmasq is not installed on this machine and the lab does not install "
                  "packages. `lab/vlan/tests/test_dhcp_dns.py::test_dhcp_scope_exhausted` covers it where "
                  "dnsmasq exists (the CI job installs dnsmasq-base).")
    else:
        vlanlab.up()
        p = vlanlab.start_dnsmasq(vlan20_pool=("10.20.0.100", "10.20.0.100"))
        try:
            a = vlanlab.dhcp_probe("h20a")
            b = vlanlab.dhcp_probe("h20b")
        finally:
            vlanlab.stop(p)
        log = [ln for ln in Path("/run/dnsmasq-lab.log").read_text().splitlines() if "DHCP" in ln]
        block(f"h20a: {json.dumps(a)}\nh20b: {json.dumps(b)}\n" + "\n".join(log[-6:]))
    vlanlab.down()
    (out / "faults.md").write_text("\n".join(md) + "\n")
    print("faults: written")


# ------------------------------------------------------------------ DHCP + DNS


def dhcp_dns(out: Path) -> None:
    """One DORA per routed VLAN from a host on sw2 (across the trunk) and the
    DNS records from both VLANs, against dnsmasq on r1's sub-interfaces."""
    path = out / "dhcp_dns.md"
    if not vlanlab.dnsmasq_path():
        print("dhcp/dns: skipped (no dnsmasq; set RTN_DNSMASQ or install dnsmasq-base)")
        return
    vlanlab.up()
    p = vlanlab.start_dnsmasq()
    try:
        leases = {h: vlanlab.dhcp_probe(h) for h in ("h10b", "h20b")}
        answers = [(h, srv, name, vlanlab.dns_query(h, srv, name))
                   for h, srv in (("h10a", "10.10.0.1"), ("h20a", "10.20.0.1"))
                   for name in [*vlanlab.DNS_RECORDS, "missing.robots.lab"]]
    finally:
        vlanlab.stop(p)
    log = [ln.split(": ", 1)[-1] for ln in Path("/run/dnsmasq-lab.log").read_text().splitlines()
           if "DHCPDISCOVER" in ln or "DHCPOFFER" in ln or "DHCPREQUEST" in ln or "DHCPACK" in ln]
    md = ["# DHCP and DNS per VLAN (dnsmasq on r1)", "",
          "Generated by `lab/vlan/measure.py`. dnsmasq listens on r1's eth0.10 and eth0.20 only; "
          "the clients are `netdiag.py dhcp-probe` (DISCOVER + REQUEST, broadcast flag) and "
          "`netdiag.py dns-query`. Both DHCP clients sit on sw2, so every exchange crosses the "
          "sw2-sw1 trunk tagged with the client's VLAN.", "",
          "| client | VLAN | DHCP result | address | router | DNS server | lease |",
          "|---|---:|---|---|---|---|---:|"]
    for h, res in leases.items():
        a = res.get("ack") or {}
        md.append(f"| {h} | {HOSTS[h][0]} | {a.get('type', 'no ACK')} | {a.get('yiaddr', '')} | "
                  f"{a.get('router', '')} | {', '.join(a.get('dns', []))} | {a.get('lease_s', '')} s |")
    md += ["", "| client | server | name | rcode | answer |", "|---|---|---|---:|---|"]
    for h, srv, name, ans in answers:
        md.append(f"| {h} | {srv} | {name} | {ans['rcode']} | "
                  f"{', '.join(x['a'] for x in ans['answers']) or '(none)'} |")
    md += ["", "dnsmasq log (DHCP lines):", "", "```", *log, "```", ""]
    path.write_text("\n".join(md))
    print("\n".join(md))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--only", choices=["matrix", "pcaps", "perf", "faults", "dhcp"])
    a = ap.parse_args()
    if not vlanlab.in_lab():
        sys.exit("run through scripts/vlan_lab.sh measure")
    out = vlanlab.ROOT / "results" / ("vlan-quick" if a.quick else "vlan")
    out.mkdir(parents=True, exist_ok=True)
    tmp = Path("/run/vlan-measure")
    tmp.mkdir(exist_ok=True)
    with open(out / "conditions.txt", "w") as f:
        f.write(f"date: {time.strftime('%Y-%m-%dT%H:%M:%S%z')}\nkernel: {platform.release()}\n"
                f"lab mode: {os.environ.get('RTN_LAB_MODE', '?')} (user+net+mount namespace)\n"
                f"load average at start: {' '.join(open('/proc/loadavg').read().split()[:3])}\n")
        if "microsoft" in platform.release().lower():
            f.write("environment: WSL2; Linux bridges, veth pairs and namespaces on one kernel\n")
    vlanlab.up()
    try:
        if a.only in (None, "matrix"):
            connectivity(out)
            (out / "topology.txt").write_text(subprocess.run([str(vlanlab.TOPOLOGY), "status"], text=True,
                                                             capture_output=True, check=True).stdout)
        if a.only in (None, "pcaps"):
            captures(out)
        if a.only in (None, "perf"):
            perf(out, a.quick)
        if a.only in (None, "faults"):
            faults(out, tmp)
        if a.only in (None, "dhcp"):
            dhcp_dns(out)
    finally:
        vlanlab.down()
        with open(out / "conditions.txt", "a") as f:
            f.write(f"load average at end: {' '.join(open('/proc/loadavg').read().split()[:3])}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
