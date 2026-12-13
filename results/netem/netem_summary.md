| scenario | netem | udp_loss_pct | udp_reordered | udp_duplicates | udp_one_way_p50_ms | udp_one_way_p99_ms | cmd_rtt_p50_ms | cmd_rtt_p99_ms | tcp_pingpong_p50_ms | tcp_pingpong_p99_ms | tcp_bulk_mb_per_s |
|---|---|---|---|---|---|---|---|---|---|---|---|
| baseline | none | 0.0 | 0 | 0 | 0.048 | 0.123 | 0.164 | 0.263 | 0.075 | 0.139 | 261.444 |
| delay10ms | delay 10ms | 0.0 | 0 | 0 | 10.059 | 10.177 | 20.206 | 20.513 | 20.174 | 20.567 | 51.46 |
| delay10ms_jitter3ms | delay 10ms  3ms | 0.013 | 2985 | 0 | 10.054 | 17.117 | 20.314 | 29.012 | 20.448 | 28.738 | 37.673 |
| loss1pct | loss 1% | 1.04 | 0 | 0 | 0.046 | 0.113 | 0.164 | 158.792 | 0.076 | 205.567 | 257.52 |
| loss5pct | loss 5% | 5.067 | 0 | 0 | 0.044 | 0.09 | 0.173 | 168.604 | 0.079 | 217.662 | 31.566 |
| reorder25pct | delay 10ms reorder 25% 50% gap 1 | 0.0 | 1543 | 0 | 10.064 | 10.148 | 20.204 | 20.323 | 20.205 | 20.313 | 28.187 |
| duplicate2pct | duplicate 2% | 0.0 | 0 | 156 | 0.048 | 0.099 | 0.185 | 0.279 | 0.079 | 0.159 | 247.74 |
| wan_mix | delay 20ms  5ms loss 2% duplicate 1% | 1.837 | 4005 | 71 | 20.044 | 31.687 | 41.556 | 143.251 | 41.57 | 539.634 | 1.169 |
