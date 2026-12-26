# Design notes

These notes summarise the pipeline, the formulas the code implements and where each headline number comes from.
The protocol tables and the longer "Design decisions" discussion are in the [README](../README.md).

## What it does

`librtn` is a C++17 library on raw Linux POSIX sockets with two channels between a robot-side server and an
operator-side client: a reliable TCP command channel (versioned, length-prefixed, CRC-checked frames on a
single-threaded epoll server with backpressure, heartbeats and reconnect with backoff) and a UDP telemetry stream
(fixed 64-byte datagrams with loss, reorder and duplicate accounting, plus multicast discovery). The "robot" in
`telemetry_server` is a simulated unicycle model driven by the SetVelocity commands. All measurements are on the
loopback interface or on a veth pair between two network namespaces with `tc netem` impairments, inside a WSL2 VM
on one laptop; no physical network or robot is involved.

## How it works

```mermaid
flowchart LR
    subgraph Server["telemetry_server (1 thread)"]
        EL[EventLoop<br/>event_loop.cpp<br/>epoll + eventfd + timerfd + signalfd]
        TS[TcpServer<br/>tcp_server.cpp]
        CONN[Connection<br/>connection.cpp<br/>send queue, watermarks]
        DEC[Frame decoder<br/>frame.cpp + crc32.cpp]
        SIM[unicycle model]
        PUB[TelemetryPublisher<br/>udp.cpp + telemetry.cpp]
        ANN[DiscoveryAnnouncer]
        EL --> TS --> CONN
        TS --> DEC
        DEC -- COMMAND --> SIM
        SIM --> PUB
        EL --> ANN
    end
    subgraph Client["telemetry_client / rtn_loadgen"]
        TC[TcpClient<br/>tcp_client.cpp<br/>outbox + Backoff]
        RX[TelemetryReceiver<br/>udp.cpp + SeqTracker]
        LAT[LatencyRecorder<br/>stats.cpp]
        RX --> LAT
        TC --> LAT
    end
    ANN -- UDP multicast --> TC
    TC <-- TCP frames --> TS
    PUB -- UDP 64 B --> RX
    LAT --> JSON[JSON summaries]
    JSON --> SCR[scripts/bench_loopback.sh<br/>scripts/netem_experiments.sh]
    SCR --> CSV[results/bench/*.csv<br/>results/netem/*.csv]
    CSV --> PY[scripts/plot_bench.py<br/>scripts/netem_summary.py]
    PY --> OUT[results/plots/*.png<br/>summary.md files]
```

Stages:

1. **Encoding.** [`include/rtn/byte_order.hpp`](../include/rtn/byte_order.hpp) writes every value with shifts in
   big-endian order; [`src/frame.cpp`](../src/frame.cpp) builds and incrementally decodes the 20-byte-header TCP
   frames; [`src/telemetry.cpp`](../src/telemetry.cpp) packs the 64-byte telemetry and announce datagrams;
   [`src/crc32.cpp`](../src/crc32.cpp) computes the CRC.
2. **Reactor.** [`src/event_loop.cpp`](../src/event_loop.cpp) wraps level-triggered epoll, eventfd, timerfd and
   signalfd, keyed by never-reused 64-bit tokens.
3. **TCP.** [`src/tcp_server.cpp`](../src/tcp_server.cpp) runs the session state machine (AwaitHello, Active,
   Closing, Draining), heartbeats, idle timeouts and read pausing; [`src/connection.cpp`](../src/connection.cpp)
   holds the bounded send queue and the gather-write; [`src/tcp_client.cpp`](../src/tcp_client.cpp) is the
   reconnecting client with [`src/backoff.cpp`](../src/backoff.cpp).
4. **UDP.** [`src/udp.cpp`](../src/udp.cpp) publishes and receives telemetry, runs multicast discovery, and feeds
   [`src/seq_tracker.cpp`](../src/seq_tracker.cpp) and the one-way-delay recorder.
5. **Tools.** [`tools/telemetry_server.cpp`](../tools/telemetry_server.cpp),
   [`tools/telemetry_client.cpp`](../tools/telemetry_client.cpp) and [`tools/loadgen.cpp`](../tools/loadgen.cpp)
   print JSON summaries built by [`src/stats.cpp`](../src/stats.cpp).
6. **Experiments.** [`scripts/bench_loopback.sh`](../scripts/bench_loopback.sh) and
   [`scripts/netem_experiments.sh`](../scripts/netem_experiments.sh) run the tools and write CSVs;
   [`scripts/plot_bench.py`](../scripts/plot_bench.py) and [`scripts/netem_summary.py`](../scripts/netem_summary.py)
   make the plots and summary tables; [`scripts/check.sh`](../scripts/check.sh) runs the sanitizer builds.

## Key equations

**CRC-32 (IEEE 802.3), reflected, table-driven** ([`src/crc32.cpp`](../src/crc32.cpp), `make_table`). The table
entry for byte $n$ is 8 rounds of $c \leftarrow (c \gg 1) \oplus (0\text{xEDB88320} \cdot (c \,\&\, 1))$; each data
byte $b$ then updates the register as

$$c \leftarrow T\big[(c \oplus b) \,\&\, 0\text{xFF}\big] \oplus (c \gg 8)$$

It covers header bytes 0..15 plus the payload of a TCP frame, and bytes 0..59 of a datagram.

**Serial-number distance (RFC 1982)** ([`include/rtn/seq.hpp`](../include/rtn/seq.hpp), `seq_diff`), for 32-bit
sequence numbers $a, b$ with $d = (a - b) \bmod 2^{32}$:

$$\Delta(a,b) = \begin{cases} d & d < 2^{31} \\ d - 2^{32} & \text{otherwise}\end{cases}$$

**Loss accounting** ([`src/seq_tracker.cpp`](../src/seq_tracker.cpp), `SeqTracker::on_packet`, `stats`). Each
sequence number is unwrapped to a 64-bit position $p$ relative to the highest seen; a 4096-entry bitmap window marks
positions already received. With $U$ distinct positions accepted:

$$\text{expected} = p_{max} - p_{min} + 1, \qquad \text{lost} = \text{expected} - U, \qquad
\text{loss ratio} = \frac{\text{lost}}{\text{expected}}$$

A packet with $\Delta = 0$, or with $\Delta < 0$ whose bit is already set, is a duplicate; $\Delta < 0$ with the bit
clear is reordered; $|\Delta| \ge 4096$ backwards is "too old".

**Sender restart** ([`src/seq_tracker.cpp`](../src/seq_tracker.cpp), `StreamTracker::on_packet`). With $(s, t)$ the
sequence number and send time of a packet and $(s_h, t_h)$ those of the highest packet of the session, send times never
decrease with the sequence number inside one session, so

$$\Delta(s, s_h) \le 0 \ \wedge\ t > t_h \Rightarrow \text{new session}, \qquad
\Delta(s, s_h) > 0 \ \wedge\ t < t_h \Rightarrow \text{late packet of the previous session}$$

`expected` and `lost` are summed over sessions. A send-time jump of more than 5 s against the receiver's clock (a
rebooted sender) needs three packets in rising order before the receiver switches; copies and swapped
neighbours neither advance nor restart that count.

**Reconnect backoff with jitter** ([`src/backoff.cpp`](../src/backoff.cpp), `Backoff::ceiling`, `Backoff::next`),
attempt $k$, defaults $c_0 = 100$ ms, multiplier 2, cap 5000 ms, jitter $j = 0.5$:

$$c_k = \min\left(c_{max},\ c_0 \cdot 2^{k}\right), \qquad \text{delay}_k \sim \mathcal{U}\big[c_k(1 - j),\ c_k\big]$$

**Nearest-rank percentiles** ([`src/stats.cpp`](../src/stats.cpp), `LatencyRecorder::summary`), for $n$ sorted
samples $v_{(1)} \le \dots \le v_{(n)}$:

$$P_p = v_{(r)}, \qquad r = \max\left(1, \left\lceil \frac{p}{100}\, n \right\rceil\right)$$

**One-way delay** ([`src/udp.cpp`](../src/udp.cpp)): $\delta = t_{recv} - t_{send}$, both from `CLOCK_MONOTONIC_RAW`
(`mono_ns`), recorded for non-duplicate packets. It is meaningful only because both ends share one kernel.

**Simulated robot** ([`tools/telemetry_server.cpp`](../tools/telemetry_server.cpp), `step`), unicycle kinematics at
the telemetry period $\Delta t = 1/f$:

$$\psi \leftarrow \psi + \omega_z \Delta t, \quad x \leftarrow x + v_x \cos\psi\,\Delta t, \quad y \leftarrow y + v_x \sin\psi\,\Delta t$$

**Backpressure hysteresis** ([`include/rtn/connection.hpp`](../include/rtn/connection.hpp),
[`src/tcp_server.cpp`](../src/tcp_server.cpp)): with $q$ the queued bytes for one client, reading pauses when
$q \ge 1$ MiB, resumes when $q \le 256$ KiB, and the client is reset when $q > 8$ MiB.

## Design choices

- **Level-triggered epoll on one thread rather than edge-triggered or thread-per-client**: the server caps reads at
  256 KiB per readiness event and deliberately leaves paused clients unread, and level-triggered mode simply reports
  leftover data again instead of needing a separate ready-list.
- **Length prefix with a validated header rather than delimiters**: O(1) boundaries, binary-safe, and the length is
  checked against `max_payload` before any payload is buffered. Any framing error closes the connection because a
  corrupted length cannot be resynchronised.
- **Explicit shift-based serialisation rather than casting buffers to structs**, avoiding misaligned access,
  strict-aliasing problems and compiler padding.
- **`TCP_NODELAY` on, with explicit batching** (frames coalesced into 64 KiB chunks, one `sendmsg` with up to 64
  iovecs) rather than relying on Nagle; the Nagle experiment shows the 47.7-50.4 ms worst-case stalls it avoids.
- **TCP flow control as end-to-end backpressure** (stop reading above the high watermark) rather than unbounded
  queues, with an RST at the hard limit for clients that never read server-pushed data.
- **Application heartbeats (500 ms, 2 s timeout) rather than TCP keepalive**, which defaults to 2 hours and only
  proves the peer's kernel is alive.
- **Jittered exponential backoff, reset only after HELLO_ACK**, so many clients that lost the same server do not
  reconnect in lockstep and a bare TCP connect does not count as success.
- **UDP for telemetry, TCP for commands**: latest-value-wins samples should not wait behind a retransmission
  (head-of-line blocking), while commands need ordered, acknowledged delivery.

## Limits and assumptions

- Loopback and a veth pair inside one WSL2 VM on a laptop that is also used for other work (load averages are
  recorded). No NIC, no wire, no Wi-Fi; VM scheduling dominates the tail latencies.
- Loopback figures are the median of 3 runs of 5 s; netem scenarios are one run each (15 s of telemetry, 8 s per TCP
  test).
- One-way UDP delay relies on a shared `CLOCK_MONOTONIC_RAW`; across machines it would need synchronised clocks,
  and a sender that stamps `CLOCK_MONOTONIC` gives wrong values.
- No TLS, authentication, authorisation or replay protection; IPv4 only.
- Single-threaded server: throughput is bounded by one core; the CRC being the main per-byte cost is inferred from
  `crc.csv`, not profiled.
- Telemetry has no congestion response; housekeeping is O(clients) per 10 ms tick; `EMFILE` on accept is only
  logged.
- The open-loop load generator delays rather than skips late sends, so it partly hides queueing delay (coordinated
  omission).

## Where the numbers come from

The loopback timings were taken with `CLOCK_MONOTONIC_RAW`, the netem timings with `CLOCK_MONOTONIC`; the README names
the clock in each section, also for the IPC and recorder results.

| Headline result | Producing script | Output file |
|---|---|---|
| TCP RTT, 1 client, 64 B: 11,724 msgs/s, p50 81.0 us, p99 140 us | [`scripts/bench_loopback.sh`](../scripts/bench_loopback.sh) (`rtn_loadgen`) | [`results/bench/tcp_latency_vs_size.csv`](../results/bench/tcp_latency_vs_size.csv), [`results/bench/summary.md`](../results/bench/summary.md) |
| Pipelined throughput: 598,958 msgs/s at 64 B; 219-231 MB/s from 4 KiB | same | [`results/bench/tcp_throughput_vs_size.csv`](../results/bench/tcp_throughput_vs_size.csv) |
| Client scaling: highest median 74,010 msgs/s, at 128 clients | same | [`results/bench/tcp_vs_clients.csv`](../results/bench/tcp_vs_clients.csv) |
| Open loop: 128,000 msgs/s offered, 127,995 achieved | same | [`results/bench/tcp_open_loop.csv`](../results/bench/tcp_open_loop.csv) |
| One request in flight, worst-case RTT per run: 47.7-50.4 ms with Nagle (`TCP_NODELAY` off), 1.4-3.3 ms with `TCP_NODELAY` (`rtt_max_us` column) | same | [`results/bench/tcp_nagle.csv`](../results/bench/tcp_nagle.csv) |
| UDP: 180,646 pps with `send()`, 253,248 pps with `sendmmsg()`, 0 % loss | same | [`results/bench/udp_rate.csv`](../results/bench/udp_rate.csv) |
| CRC-32 throughput (562-666 MB/s on one core) | same | [`results/bench/crc.csv`](../results/bench/crc.csv) |
| Clock difference during the runs | clock readings around each section | [`results/bench/clock.csv`](../results/bench/clock.csv) |
| CPU, pinning, load averages | [`scripts/bench_loopback.sh`](../scripts/bench_loopback.sh) | `results/bench/machine_*.txt` (one per section) |
| netem: UDP loss 1.040 % / 5.067 % for `loss 1%` / `loss 5%`; TCP ping-pong p99 205.6 ms at 1 % loss; bulk 1.17 MB/s in the WAN mix | [`scripts/netem_experiments.sh`](../scripts/netem_experiments.sh), [`scripts/netem_summary.py`](../scripts/netem_summary.py) | [`results/netem/netem_summary.csv`](../results/netem/netem_summary.csv), [`results/netem/netem_summary.md`](../results/netem/netem_summary.md), raw JSON/logs in [`results/netem/raw/`](../results/netem/raw/) |
| netem qdisc settings and discovery across the veth link | [`scripts/netem_experiments.sh`](../scripts/netem_experiments.sh) | [`results/netem/conditions.txt`](../results/netem/conditions.txt), `results/netem/raw/*_qdisc.txt` |
| Plots | [`scripts/plot_bench.py`](../scripts/plot_bench.py) | [`results/plots/`](../results/plots/) |
| 143/143 tests (93 unit, 50 integration) in default, ASan+UBSan and TSan builds | [`scripts/check.sh`](../scripts/check.sh), `ctest` | [`results/tests/`](../results/tests/) |
