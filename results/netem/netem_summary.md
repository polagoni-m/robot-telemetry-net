| scenario | netem | udp_loss_pct | udp_reordered | udp_duplicates | udp_one_way_p50_ms | udp_one_way_p99_ms | cmd_rtt_p50_ms | cmd_rtt_p99_ms | tcp_pingpong_p50_ms | tcp_pingpong_p99_ms | tcp_bulk_mb_per_s |
|---|---|---|---|---|---|---|---|---|---|---|---|
| baseline | none | 0.0 | 0 | 0 | 0.065 | 0.375 | 0.183 | 0.966 | 0.082 | 0.24 | 226.202 |
| delay10ms | delay 10ms | 0.0 | 0 | 0 | 10.09 | 10.522 | 20.214 | 21.1 | 20.221 | 20.785 | 51.081 |
| delay10ms_jitter3ms | delay 10ms  3ms | 0.0 | 3076 | 0 | 10.099 | 16.937 | 20.413 | 30.126 | 20.105 | 30.721 | 42.338 |
| loss1pct | loss 1% | 1.027 | 0 | 0 | 0.074 | 0.403 | 0.162 | 50.164 | 0.045 | 209.761 | 207.997 |
| loss5pct | loss 5% | 5.088 | 0 | 0 | 0.082 | 0.715 | 0.217 | 214.095 | 0.094 | 296.091 | 37.896 |
| reorder25pct | delay 10ms reorder 25% 50% gap 1 | 0.0 | 1609 | 0 | 10.092 | 10.524 | 20.221 | 20.808 | 20.178 | 20.79 | 25.682 |
| duplicate2pct | duplicate 2% | 0.0 | 0 | 135 | 0.067 | 2.621 | 0.189 | 9.939 | 0.029 | 0.532 | 186.061 |
| wan_mix | delay 20ms  5ms loss 2% duplicate 1% | 2.056 | 3679 | 60 | 20.321 | 32.665 | 42.043 | 137.264 | 42.682 | 308.106 | 1.29 |
