#!/usr/bin/env python3
"""Collect netem experiment outputs into one CSV table and plots.

usage: netem_summary.py RESULTS_DIR   (e.g. results/netem)
reads  RESULTS_DIR/raw/<scenario>_client.json and RESULTS_DIR/netem_tcp.csv
writes RESULTS_DIR/netem_summary.csv, RESULTS_DIR/netem_summary.md and
       results/plots/netem_*.png (full runs only)
"""
import csv
import json
import os
import re
import sys


def main():
    out = sys.argv[1]
    raw = os.path.join(out, "raw")
    tcp = {}
    with open(os.path.join(out, "netem_tcp.csv")) as f:
        for row in csv.DictReader(f):
            scen, kind = row["label"].split("|")
            tcp[(scen, kind)] = row

    order = []
    for row in csv.DictReader(open(os.path.join(out, "netem_tcp.csv"))):
        scen = row["label"].split("|")[0]
        if scen not in order:
            order.append(scen)

    rows = []
    for scen in order:
        with open(os.path.join(raw, f"{scen}_client.json")) as f:
            c = json.load(f)
        udp, ow, cmd = c["udp"], c["udp_one_way"], c["commands"]
        pp, bulk = tcp.get((scen, "pingpong")), tcp.get((scen, "bulk"))
        qdisc = open(os.path.join(raw, f"{scen}_qdisc.txt")).read().strip()
        rows.append({
            "scenario": scen,
            "netem": re.sub(r"^.*?limit \d+\s*", "", qdisc.split("\n")[0]) if "netem" in qdisc else "none",
            "udp_expected": udp["expected"],
            "udp_lost": udp["lost"],
            "udp_loss_pct": round(udp["loss_pct"], 3),
            "udp_reordered": udp["reordered"],
            "udp_duplicates": udp["duplicates"],
            "udp_max_reorder_distance": udp["max_reorder_distance"],
            "udp_one_way_p50_ms": round(ow["p50_us"] / 1000, 3),
            "udp_one_way_p99_ms": round(ow["p99_us"] / 1000, 3),
            "cmd_sent": cmd["sent"],
            "cmd_acked": cmd["acked"],
            "cmd_rtt_p50_ms": round(cmd["rtt"]["p50_us"] / 1000, 3),
            "cmd_rtt_p99_ms": round(cmd["rtt"]["p99_us"] / 1000, 3),
            "tcp_pingpong_msgs_per_s": float(pp["msgs_per_s"]) if pp else "",
            "tcp_pingpong_p50_ms": round(float(pp["rtt_p50_us"]) / 1000, 3) if pp else "",
            "tcp_pingpong_p99_ms": round(float(pp["rtt_p99_us"]) / 1000, 3) if pp else "",
            "tcp_bulk_mb_per_s": float(bulk["mb_per_s"]) if bulk else "",
            "tcp_bulk_p99_ms": round(float(bulk["rtt_p99_us"]) / 1000, 3) if bulk else "",
            "tcp_reconnects": c["tcp"]["connects"] - 1,
        })

    path = os.path.join(out, "netem_summary.csv")
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()), lineterminator="\n")
        w.writeheader()
        w.writerows(rows)
    print(f"wrote {path}")

    md = os.path.join(out, "netem_summary.md")
    cols = ["scenario", "netem", "udp_loss_pct", "udp_reordered", "udp_duplicates", "udp_one_way_p50_ms",
            "udp_one_way_p99_ms", "cmd_rtt_p50_ms", "cmd_rtt_p99_ms", "tcp_pingpong_p50_ms",
            "tcp_pingpong_p99_ms", "tcp_bulk_mb_per_s"]
    with open(md, "w") as f:
        f.write("| " + " | ".join(cols) + " |\n|" + "---|" * len(cols) + "\n")
        for r in rows:
            f.write("| " + " | ".join(str(r[c]) for c in cols) + " |\n")
    print(f"wrote {md}")

    if out.rstrip("/").endswith("-quick"):
        return
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("matplotlib not available; skipping plots")
        return
    plots = os.path.join(os.path.dirname(out.rstrip("/")), "plots")
    os.makedirs(plots, exist_ok=True)
    names = [r["scenario"] for r in rows]
    x = range(len(names))

    fig, axes = plt.subplots(1, 3, figsize=(15, 4.2))
    axes[0].bar(x, [r["udp_loss_pct"] for r in rows], color="#4C72B0")
    axes[0].set_title("UDP telemetry loss (%)")
    axes[1].bar([i - 0.2 for i in x], [r["udp_reordered"] for r in rows], width=0.4, label="reordered",
                color="#DD8452")
    axes[1].bar([i + 0.2 for i in x], [r["udp_duplicates"] for r in rows], width=0.4, label="duplicates",
                color="#55A868")
    axes[1].set_title(f"UDP reordered / duplicate packets (of ~{rows[0]['udp_expected']})")
    axes[1].legend()
    axes[2].bar([i - 0.2 for i in x], [r["udp_one_way_p50_ms"] for r in rows], width=0.4, label="p50",
                color="#4C72B0")
    axes[2].bar([i + 0.2 for i in x], [r["udp_one_way_p99_ms"] for r in rows], width=0.4, label="p99",
                color="#C44E52")
    axes[2].set_title("UDP one-way delay (ms)")
    axes[2].legend()
    for ax in axes:
        ax.set_xticks(list(x))
        ax.set_xticklabels(names, rotation=35, ha="right", fontsize=8)
        ax.grid(axis="y", alpha=0.3)
    fig.suptitle("UDP telemetry (500 Hz) under tc netem, veth between two network namespaces (WSL2)")
    fig.tight_layout()
    fig.savefig(os.path.join(plots, "netem_udp.png"), dpi=120)

    fig, axes = plt.subplots(1, 2, figsize=(12, 4.2))
    axes[0].bar([i - 0.2 for i in x], [r["tcp_pingpong_p50_ms"] for r in rows], width=0.4, label="p50",
                color="#4C72B0")
    axes[0].bar([i + 0.2 for i in x], [r["tcp_pingpong_p99_ms"] for r in rows], width=0.4, label="p99",
                color="#C44E52")
    axes[0].set_title("TCP ping-pong RTT, 64 B (ms)")
    axes[0].set_yscale("log")
    axes[0].legend()
    axes[1].bar(x, [r["tcp_bulk_mb_per_s"] for r in rows], color="#55A868")
    axes[1].set_title("TCP bulk throughput, 4 clients x 16 KiB x 16 in flight (MB/s)")
    axes[1].set_yscale("log")
    for ax in axes:
        ax.set_xticks(list(x))
        ax.set_xticklabels(names, rotation=35, ha="right", fontsize=8)
        ax.grid(axis="y", alpha=0.3)
    fig.suptitle("TCP command channel under tc netem (WSL2, veth)")
    fig.tight_layout()
    fig.savefig(os.path.join(plots, "netem_tcp.png"), dpi=120)
    print(f"wrote plots to {plots}")


if __name__ == "__main__":
    main()
