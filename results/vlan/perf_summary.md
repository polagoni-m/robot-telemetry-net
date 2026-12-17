Median of 3 run(s) per path; server (telemetry_server) in h10a. Per-run rows: perf_runs.csv. veth + Linux bridge + router namespace on one kernel: software numbers.

| path | ping_p50_ms | ping_p99_ms | tcp_pingpong_p50_ms | tcp_pingpong_p99_ms | tcp_bulk_mb_per_s | udp_one_way_p50_ms | udp_one_way_p99_ms | udp_loss_pct | cmd_rtt_p50_ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| same VLAN 10, across sw2-sw1 trunk (h10b) | 0.048 | 0.173 | 0.103 | 0.258 | 196.087 | 0.103 | 0.544 | 0 | 0.234 |
| VLAN 20 -> 10, routed by r1 (sw1 hairpin) (h20a) | 0.048 | 0.149 | 0.111 | 0.328 | 199.367 | 0.104 | 0.335 | 0 | 0.259 |
| VLAN 20 -> 10, routed, across trunk + r1 (h20b) | 0.056 | 0.145 | 0.109 | 0.29 | 202.631 | 0.115 | 0.318 | 0 | 0.253 |
