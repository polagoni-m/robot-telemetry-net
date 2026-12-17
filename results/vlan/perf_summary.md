Median of 3 run(s) per path; server (telemetry_server) in h10a. Per-run rows: perf_runs.csv. veth + Linux bridge + router namespace on one kernel: software numbers.

| path | ping_p50_ms | ping_p99_ms | tcp_pingpong_p50_ms | tcp_pingpong_p99_ms | tcp_bulk_mb_per_s | udp_one_way_p50_ms | udp_one_way_p99_ms | udp_loss_pct | cmd_rtt_p50_ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| same VLAN 10, across sw2-sw1 trunk (h10b) | 0.078 | 0.24 | 0.116 | 0.391 | 192.243 | 0.129 | 0.477 | 0 | 0.232 |
| VLAN 20 -> 10, routed by r1 (sw1 hairpin) (h20a) | 0.053 | 0.19 | 0.095 | 0.241 | 221.787 | 0.107 | 0.254 | 0 | 0.214 |
| VLAN 20 -> 10, routed, across trunk + r1 (h20b) | 0.029 | 0.125 | 0.093 | 0.234 | 234.111 | 0.076 | 0.185 | 0 | 0.215 |
