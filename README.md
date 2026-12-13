# robot-telemetry-net

[![CI](https://github.com/polagoni-m/robot-telemetry-net/actions/workflows/ci.yml/badge.svg)](https://github.com/polagoni-m/robot-telemetry-net/actions/workflows/ci.yml)

A C++17 networking library and tools for robot telemetry and commands, written directly on Linux POSIX sockets: a reliable **TCP command channel** (versioned length-prefixed framing, epoll server, backpressure, heartbeats, reconnect with backoff) and a **UDP telemetry stream** (fixed 64-byte packets, loss/reorder/duplicate accounting, multicast discovery). Benchmarked on loopback and tested under `tc netem` delay, loss, reordering and duplication.

No Boost.Asio or other networking framework: the point is the socket-level details (non-blocking connect, partial reads and writes, `EAGAIN`, `EPOLLOUT` management, half-close vs RST, `TIME_WAIT`, Nagle).

| | |
|---|---|
| Library | `librtn`: framing, CRC-32, explicit big-endian serialization, epoll/eventfd/timerfd reactor, TCP server and reconnecting client, UDP publisher/receiver, sequence tracker, multicast discovery |
| Tools | `telemetry_server` (simulated robot), `telemetry_client` (operator console), `rtn_loadgen` (N clients x M msgs/s, UDP packet rate, CRC throughput) |
| Tests | GoogleTest unit + localhost integration tests, randomized framing tests, ASan/UBSan and TSan builds |
| Experiments | loopback benchmarks and `tc netem` impairment runs, scripted, results committed under [`results/`](results/) |


## Architecture

```mermaid
flowchart LR
  subgraph Robot["telemetry_server (robot side, 1 thread)"]
    direction TB
    EL["EventLoop<br/>epoll + eventfd + timerfd + signalfd"]
    SRV["TcpServer<br/>sessions, watermarks,<br/>heartbeats, lingering close"]
    PUB["TelemetryPublisher<br/>64 B datagrams"]
    ANN["DiscoveryAnnouncer<br/>1 Hz multicast"]
    SIM["robot model<br/>(unicycle)"]
    EL --> SRV
    EL --> PUB
    EL --> ANN
    SRV -- "SetVelocity / EStop" --> SIM
    SIM -- "pose, twist" --> PUB
  end
  subgraph Operator["telemetry_client (operator side)"]
    direction TB
    CLI["TcpClient (own loop thread)<br/>outbox + reconnect/backoff"]
    RX["TelemetryReceiver<br/>SeqTracker + one-way delay"]
    DISC["discover_server()"]
  end
  ANN -- "UDP multicast 239.255.77.77:47700<br/>ANNOUNCE (id, tcp port, name)" --> DISC
  CLI <-- "TCP :47100<br/>HELLO / COMMAND / HEARTBEAT<br/>HELLO_ACK / COMMAND_ACK / BYE / ERROR" --> SRV
  PUB -- "UDP unicast to the port in HELLO<br/>TELEMETRY seq, t_send, pose" --> RX
```

Plain-text view of one server session's states:

```
accept4 ──> AwaitHello ──HELLO──> Active ──BYE / error / idle timeout / shutdown──> Closing
                │                   │  ▲                                              │ queue flushed
                │ any other frame   │  └─ queue < low watermark: resume EPOLLIN       ▼
                └──> ERROR + close  └─ queue >= high watermark: stop reading     Draining (shutdown(SHUT_WR),
                                       queue > hard limit: RST + drop            read until peer FIN) ──> close
```

Source layout:

```
include/rtn/   byte_order.hpp crc32.hpp frame.hpp messages.hpp telemetry.hpp seq.hpp backoff.hpp
               socket.hpp event_loop.hpp connection.hpp tcp_server.hpp tcp_client.hpp udp.hpp stats.hpp
src/           implementations
tools/         telemetry_server.cpp telemetry_client.cpp loadgen.cpp
tests/unit/    framing, byte order, CRC, fuzz, sequence tracker, backoff, telemetry, stats
tests/integration/  real sockets on 127.0.0.1: many clients, restart/reconnect, malformed input,
                    backpressure, UDP stream, multicast discovery
scripts/       check.sh, bench_loopback.sh, netem_experiments.sh, plot_bench.py, netem_summary.py
results/       every number in this README, plus plots and test logs
```

## Protocol

### TCP frame (command channel)

Every message is a 20-byte header plus `payload_len` bytes. All integers are big-endian.

| Offset | Size | Field | Notes |
|---:|---:|---|---|
| 0 | 2 | `magic` | `0x5254` ("RT"); a wrong protocol is rejected after 2 bytes |
| 2 | 1 | `version` | `1`; other versions are rejected |
| 3 | 1 | `type` | see message table |
| 4 | 2 | `flags` | reserved for extensions, sent as 0 |
| 6 | 2 | `reserved` | must be 0 |
| 8 | 4 | `seq` | per connection and direction, starts at 0, +1 per frame, wraps at 2^32 |
| 12 | 4 | `payload_len` | must be <= `max_payload` (1 MiB default); checked before any payload is buffered |
| 16 | 4 | `crc32` | CRC-32 (IEEE 802.3) over header bytes 0..15 and the payload |

| Type | Name | Direction | Payload |
|---:|---|---|---|
| 1 | HELLO | client -> server | u32 client_id, u16 udp_port (0 = no telemetry), str name |
| 2 | HELLO_ACK | server -> client | u32 server_id, u32 heartbeat_ms, u32 idle_timeout_ms, str name |
| 3 | HEARTBEAT | both | u64 sender monotonic ns |
| 4 | HEARTBEAT_ACK | both | echo of the heartbeat payload |
| 5 | COMMAND | client -> server | u16 command id + arguments (1 = SetVelocity f32 vx, f32 wz; 2 = SetTelemetryRate u32 Hz; 3 = EStop) |
| 6 | COMMAND_ACK | server -> client | u32 acked seq, u8 status (0 ok, 1 unknown command, 2 bad arguments) |
| 7 / 8 | ECHO_REQUEST / ECHO_REPLY | client -> server -> client | opaque (benchmarks) |
| 9 | ERROR | either | u16 code (1 protocol, 2 sequence, 3 handshake, 4 overloaded, 5 timeout), str text; sender closes afterwards |
| 10 | BYE | either | empty; graceful close |

`str` is a u16 length followed by bytes. Rules: the first frame must be HELLO; a sequence gap, bad magic, version, reserved field, type, length or CRC gets an ERROR frame and the connection is closed (a length-prefixed stream cannot be resynchronised safely). Either side declares the other dead after `idle_timeout` (2 s default) with no bytes received; heartbeats go every 500 ms.

### UDP telemetry datagram

Fixed 64 bytes (one sample per datagram, never IP-fragmented), big-endian:

| Offset | Size | Field | Notes |
|---:|---:|---|---|
| 0 | 2 | `magic` | `0x5455` ("TU") |
| 2 | 1 | `version` | `1` |
| 3 | 1 | `kind` | 1 = telemetry, 2 = discovery announce |
| 4 | 4 | `source_id` | robot id |
| 8 | 4 | `seq` | per stream, wraps at 2^32 |
| 12 | 4 | reserved | 0 |
| 16 | 8 | `t_send_ns` | sender `CLOCK_MONOTONIC` (one-way delay is only meaningful on one host) |
| 24 | 16 | `x, y, z, yaw` | f32 IEEE-754 bits, big-endian |
| 40 | 12 | `vx, vy, wz` | f32 |
| 52 | 2 | `battery_mv` | |
| 54 | 2 | `status` | bit 0 = e-stop latched |
| 56 | 4 | reserved | 0 |
| 60 | 4 | `crc32` | over bytes 0..59 |

An ANNOUNCE uses the same first 16 bytes, then u16 tcp_port, u16 udp_port, 4 reserved bytes and a 32-byte NUL-padded name, then the CRC at offset 60. It is sent to `239.255.77.77:47700` (administratively scoped, TTL 1).

Serialization never casts buffers to structs: every field is written and read with shifts (`include/rtn/byte_order.hpp`), floats go through `memcpy` to a `uint32_t`, and every read is bounds-checked. That avoids misaligned access, strict-aliasing UB and compiler-dependent padding, and the format is the same on any host byte order.


## Design decisions

**epoll, level-triggered, one thread.** The server multiplexes every client on one `epoll` loop, so the cost tracks the number of *ready* sockets, not open ones. Level-triggered mode was chosen on purpose: the server reads at most 256 KiB per readiness event (so one busy client cannot starve the rest) and deliberately stops reading clients that are over their send budget. With level-triggered epoll the leftover data is simply reported again; edge-triggered mode would need a separate ready-list, and a missed drain turns into a silent stall. `EPOLLOUT` is only registered while a client has queued output (otherwise a writable socket makes `epoll_wait` spin), and replies are written immediately after they are queued ("optimistic write"), so most of them never need `EPOLLOUT` at all. Registrations are keyed by a never-reused 64-bit token rather than the fd number, so a stale event for a closed fd cannot be delivered to a new connection that reused the number in the same batch. `eventfd` wakes the loop from other threads, `timerfd` drives heartbeats and the telemetry rate, and the tools turn SIGINT/SIGTERM into a `signalfd` so shutdown runs on the loop thread.

**Length-prefixed framing with a versioned header.** TCP is a byte stream, so boundaries must be added. A length prefix finds each boundary in O(1) and is binary-safe, unlike delimiters. The decoder is incremental (any split works, down to one byte per `recv`) and validates magic, version, reserved bits, type and **length before buffering the payload**, so a forged 4 GB length costs nothing. The CRC-32 catches bugs above TCP (bad offsets in your own code produce perfectly valid TCP segments), and the sequence number is both the handle that COMMAND_ACK refers to and an invariant check. After any framing error the connection is closed: with a corrupted length there is no safe way to find the next frame.

**`TCP_NODELAY` on, batching done explicitly.** Commands are small and latency-sensitive; Nagle's algorithm plus the peer's delayed ACK can hold a small write for tens of milliseconds in write-write-read patterns. Disabling Nagle does not mean many tiny packets here: each frame is built in a single buffer, consecutive small frames are coalesced into 64 KiB chunks, and the send queue goes out with one gather-write (`sendmsg` with up to 64 iovecs, `MSG_NOSIGNAL`). The [Nagle table](#nagle-tcp_nodelay-on-vs-off) shows what changes on loopback when it is switched off.

**Backpressure with bounded queues.** Each client has a send queue with a high watermark (1 MiB), a low watermark (256 KiB) and a hard limit (8 MiB). Above the high watermark the server stops reading that client: its requests stay in the kernel receive buffer, the advertised TCP window drops to zero and the *client's* writes block, which is TCP flow control used as end-to-end backpressure. Reading resumes below the low watermark (hysteresis, so it does not flap). Server-pushed data (broadcast) to a client that never reads would bypass that, so at the hard limit the client is dropped with an RST (`SO_LINGER {1,0}`) instead of letting the kernel try to deliver its backlog. The client library is bounded too: `send()` refuses with `nullopt` when its queue is full.

**Heartbeats, timeouts, reconnect.** Both sides send HEARTBEAT every 500 ms and treat 2 s without *any* received byte as a dead peer. TCP keepalive defaults to 2 hours and only proves the peer's kernel is alive; an application heartbeat also catches a hung process (the `MuteServer` test fixture keeps TCP up but never answers). The client reconnects with exponential backoff (100 ms doubling to 5 s) and jitter (each delay drawn from the upper half of the ceiling, per-client seed), so a fleet that lost the same server does not reconnect in lockstep. The backoff resets only after a successful HELLO_ACK, not after a bare TCP connect.

**Graceful shutdown.** `shutdown()` stops accepting, sends BYE to every client and flushes; each session then half-closes (`shutdown(SHUT_WR)`) and reads until the peer's FIN before closing. Closing with unread input would make Linux send an RST, which can destroy the BYE or ERROR the peer has not read yet. Every closing stage has a 1 s grace deadline, so a peer that never answers cannot hold the server open. The listener uses `SO_REUSEADDR` so a restarted server can bind while old connections sit in `TIME_WAIT`.

**UDP for telemetry, TCP for commands.** Telemetry is periodic and latest-value-wins: a retransmitted old pose is worth less than the next one, and on TCP one lost segment would stall all later samples (head-of-line blocking; see the RTO-sized command latencies under loss in the netem results). Commands must arrive once and in order, so they stay on TCP with an application-level ack. A burst of telemetry loss can never delay an e-stop. The receiver measures what the network did instead of hiding it: a 32-bit sequence number is unwrapped with serial-number arithmetic (RFC 1982) and a 4096-entry bitmap window separates late (reordered) packets from duplicates.


## How to run

Requirements: Linux (epoll, timerfd, eventfd, signalfd), CMake >= 3.16, a C++17 compiler, GoogleTest (`libgtest-dev`), Ninja (optional). The scripts also use `taskset`, `python3` + `matplotlib` for plots, and `iproute2` + passwordless `sudo` for the netem runs. Developed on Ubuntu 24.04 (WSL2) with GCC 13; CI also builds with Clang.

```bash
sudo apt-get install -y cmake ninja-build g++ libgtest-dev python3-matplotlib iproute2

# build and run all tests
cmake -S . -B build -G Ninja && cmake --build build
(cd build && ctest --output-on-failure)

# tests under sanitizers (logs in results/tests/)
scripts/check.sh asan     # AddressSanitizer + UndefinedBehaviorSanitizer
scripts/check.sh tsan     # ThreadSanitizer (runs without ASLR, see the script)

# try it: a robot and an operator console that finds it by multicast
build/tools/telemetry_server --announce --rate 100
build/tools/telemetry_client --discover --duration 10 --cmd-rate 20    # prints a JSON summary

# load generator against a running server
build/tools/rtn_loadgen --mode tcp --port 47100 --clients 64 --threads 4 --size 64 --window 1 --duration 5
build/tools/rtn_loadgen --mode tcp --port 47100 --clients 32 --threads 4 --rate 1000 --window 64 --duration 5
build/tools/rtn_loadgen --mode udp --batch 32 --duration 3

# regenerate the results in this README
scripts/bench_loopback.sh          # about 11 minutes; results/bench/*.csv, summary.md, plots
scripts/netem_experiments.sh       # about 5 minutes, needs sudo; results/netem/*, plots
```

Every tool prints `--help`. Ctrl-C on the server performs the graceful shutdown (BYE, flush, drain).

## Tests

| Suite | What it covers |
|---|---|
| `tests/unit` (47 tests) | frame layout and round trip at 0 B to 1 MiB; reassembly fed **one byte at a time**; many frames per read; rejection of bad magic, version, type, reserved bits, oversize length (before buffering) and CRC; CRC-32 check values and every single-bit flip; big-endian and float encoding, bounds-checked reader; sequence arithmetic and tracker across the **2^32 wrap**, reorder, duplicates, window sliding and a randomized ground-truth comparison; backoff schedule, cap, reset, jitter bounds and seeding; telemetry packet layout and corruption; percentile math |
| `tests/unit/test_frame_fuzz.cpp` | randomized framing: random payloads with random read splits always reassemble; a random bit flip anywhere is never delivered as a valid frame; random garbage never crashes or grows buffers without bound (fixed seeds; `RTN_FUZZ_ITERS` runs longer) |
| `tests/integration` (23 tests, real sockets on 127.0.0.1) | handshake, echo, command ack, heartbeats; 64 concurrent clients x 50 requests; idle-timeout of a silent client; handshake and sequence-gap enforcement; a 900 KiB echo through a 64 KiB send buffer (partial writes counted); graceful shutdown with BYE; **server restart with client auto-reconnect** (single client and 20 clients); backoff instead of spinning; heartbeat timeout against a hung server; **malformed input** (HTTP text, bad CRC, 512 MiB length claim, truncated frame, 100 connections of random abuse) without crashing and while still serving a good client; **backpressure** (server stops reading a non-reading client, other clients unaffected, nothing lost); broadcast overload drop; client-side queue limit; UDP stream on loopback; server-to-client telemetry subscription; multicast discovery |

Logs of the last local runs: [`results/tests/`](results/tests/).


## Results

All numbers below are copied from files in [`results/`](results/), which the scripts regenerate. Loopback numbers are the **median of 3 runs** (5 s measured after a 1 s warm-up each); per-run rows are in the CSV files. Environment: WSL2 (kernel 6.18, Hyper-V VM) on an AMD Ryzen 5 8645HS laptop, 12 logical CPUs, GCC 13, Release build; server pinned to CPU 0, load generator to CPUs 1-11; other workloads were running on the machine (1-minute load average 2.0 to 7.3 at the start of the runs, see `results/bench/machine_*.txt`). **Read [Limits](#limits-read-before-quoting-any-number) before quoting any of them.**

### TCP on loopback ([`results/bench/summary.md`](results/bench/summary.md))

Round-trip latency, one client, one request in flight (ECHO_REQUEST -> ECHO_REPLY, timestamps carried in the payload):

| Payload | msgs/s | p50 RTT | p90 RTT | p99 RTT |
|---:|---:|---:|---:|---:|
| 16 B | 10,699 | 84.6 us | 107 us | 220 us |
| 64 B | 10,794 | 85.3 us | 108 us | 205 us |
| 1 KiB | 10,017 | 90.8 us | 115 us | 218 us |
| 16 KiB | 4,023 | 232 us | 283 us | 502 us |
| 64 KiB | 1,451 | 658 us | 773 us | 1,438 us |

![TCP RTT vs message size](results/plots/bench_latency_vs_size.png)

Throughput, 8 clients x 32 requests in flight (pipelined), one server thread:

| Payload | msgs/s | payload MB/s (one direction) | p50 RTT | p99 RTT |
|---:|---:|---:|---:|---:|
| 16 B | 597,832 | 9.6 | 403 us | 1,094 us |
| 64 B | 561,866 | 36.0 | 419 us | 1,396 us |
| 256 B | 438,347 | 112 | 505 us | 1,767 us |
| 1 KiB | 164,312 | 168 | 1,315 us | 3,800 us |
| 4 KiB | 51,560 | 211 | 4,280 us | 10,142 us |
| 64 KiB | 3,394 | 222 | 74,184 us | 81,988 us |

![TCP throughput vs message size](results/plots/bench_throughput_vs_size.png)

Where the ceiling comes from: from about 4 KiB upward the single server thread levels off at about 220 MB/s of payload. The byte-wise table CRC-32 measures 314 to 430 MB/s on one core (`crc.csv`), and an echo checksums every byte twice (verify on receive, compute on send), which puts a CRC-only bound at about 157 to 215 MB/s, the same range. Slicing-by-8 CRC or dropping the CRC under TLS would be the first optimisations. With pipelining, large-message RTTs are queueing delay: 32 requests in flight per client wait behind each other.

Scaling with clients (64 B, each client one request in flight):

| Clients | msgs/s | p50 RTT | p99 RTT |
|---:|---:|---:|---:|
| 1 | 10,494 | 85.0 us | 250 us |
| 8 | 39,887 | 169 us | 533 us |
| 32 | 58,546 | 485 us | 1,542 us |
| 128 | 64,115 | 1,751 us | 4,376 us |
| 256 | 50,818 | 4,690 us | 10,130 us |

![Scaling with clients](results/plots/bench_vs_clients.png)

Ping-pong costs a `recv` + `sendmsg` + `epoll_wait` cycle on the server for every message, so one server thread saturates at roughly 60,000 messages/s whatever the number of clients; after that, adding clients only adds queueing (Little's law: about 128 clients / 64k msgs/s = 2 ms, matching the 1.75 ms p50). With 8 clients pipelining 32 requests each, the same thread moves about 560,000 msgs/s, because one `recv` returns many frames and one `sendmsg` writes many replies. No errors in any run.

Open loop, 32 clients each sending at a fixed rate (64 B):

| Offered (total) | Achieved | p50 RTT | p99 RTT |
|---:|---:|---:|---:|
| 3,200 msgs/s | 3,200 | 106 us | 881 us |
| 32,000 msgs/s | 32,000 | 79.6 us | 2,771 us |
| 128,000 msgs/s | 127,998 | 172 us | 2,328 us |

#### Nagle: `TCP_NODELAY` on vs off

| `TCP_NODELAY` | In flight | msgs/s | p50 RTT | p99 RTT | max RTT |
|---:|---:|---:|---:|---:|---:|
| on | 1 | 11,332 | 82.1 us | 173 us | 3,264 us |
| on | 8 | 134,711 | 48.6 us | 172 us | 4,584 us |
| off | 1 | 10,258 | 82.0 us | 195 us | 47,133 us |
| off | 8 | 104,040 | 74.7 us | 204 us | 3,292 us |

With one request in flight Nagle rarely has anything to hold back, so the median is unchanged, but every one of the three runs with Nagle on had a worst-case RTT of 45 to 47 ms (`tcp_nagle.csv`), the classic Nagle plus delayed-ACK stall; with `TCP_NODELAY` the worst case was 1.3 to 10.3 ms. With 8 requests in flight, Nagle holds small replies until earlier ones are acknowledged: throughput drops 23% and the median RTT rises 54%. On loopback the ACK comes back within microseconds; on a real link each hold lasts up to an RTT, so the gap grows.

![Nagle](results/plots/bench_nagle.png)

### UDP packet rate on loopback

64-byte telemetry datagrams (encode + CRC on every packet), one sender thread and one receiver thread:

| Sender | Target | Sent pps | Received pps | Loss |
|---|---:|---:|---:|---:|
| `send()` per packet | max | 179,038 | 179,038 | 0.000% |
| `sendmmsg()` batches of 32 | max | 219,829 | 219,828 | 0.000% |
| `send()` per packet, paced | 100,000 pps | 100,000 | 100,002 | 0.000% |

(Received pps is computed over the receiver's first-to-last packet span, which is why it can be a hair above the sent rate.) In this VM the per-datagram kernel path on the sending side, not the receiver, is the limit: the receive buffer (8 MiB as reported by `getsockopt`) never overflowed.

### Under network impairment: `tc netem` ([`results/netem/netem_summary.csv`](results/netem/netem_summary.csv))

Two network namespaces joined by a veth pair; the same netem qdisc is applied to both directions (so `delay 10ms` means a 20 ms RTT). Per scenario: telemetry at 500 Hz for 15 s plus SetVelocity commands at 20 Hz (`telemetry_client`), then a TCP ping-pong run (1 client, 64 B) and a bulk run (4 clients x 16 KiB x 16 in flight), 8 s each. Multicast discovery across the veth link succeeded (`results/netem/conditions.txt`).

| Scenario (netem, each direction) | UDP loss | UDP reordered | UDP dup | UDP one-way p50 / p99 | Command RTT p50 / p99 | TCP ping-pong p50 / p99 | TCP bulk |
|---|---:|---:|---:|---:|---:|---:|---:|
| baseline (none) | 0.0% | 0 | 0 | 0.065 / 0.375 ms | 0.183 / 0.966 ms | 0.082 / 0.24 ms | 226.2 MB/s |
| delay 10ms | 0.0% | 0 | 0 | 10.09 / 10.52 ms | 20.21 / 21.10 ms | 20.22 / 20.79 ms | 51.1 MB/s |
| delay 10ms, jitter 3ms (normal) | 0.0% | 3,076 | 0 | 10.10 / 16.94 ms | 20.41 / 30.13 ms | 20.11 / 30.72 ms | 42.3 MB/s |
| loss 1% | 1.027% | 0 | 0 | 0.074 / 0.403 ms | 0.162 / 50.16 ms | 0.045 / 209.8 ms | 208.0 MB/s |
| loss 5% | 5.088% | 0 | 0 | 0.082 / 0.715 ms | 0.217 / 214.1 ms | 0.094 / 296.1 ms | 37.9 MB/s |
| delay 10ms, reorder 25% (corr. 50%) | 0.0% | 1,609 | 0 | 10.09 / 10.52 ms | 20.22 / 20.81 ms | 20.18 / 20.79 ms | 25.7 MB/s |
| duplicate 2% | 0.0% | 0 | 135 | 0.067 / 2.62 ms | 0.189 / 9.94 ms | 0.029 / 0.53 ms | 186.1 MB/s |
| WAN mix: delay 20ms +/- 5ms, loss 2%, dup 1% | 2.056% | 3,679 | 60 | 20.32 / 32.67 ms | 42.04 / 137.3 ms | 42.68 / 308.1 ms | 1.29 MB/s |

![netem UDP](results/plots/netem_udp.png)
![netem TCP](results/plots/netem_tcp.png)

What the table shows:
- **The UDP receiver's accounting matches what netem was told to do:** 1.03% and 5.09% loss for `loss 1%` and `loss 5%`, duplicates only when duplication is configured, and reordering only when packets get independent delays (jitter, or `reorder`). Duplicates are recognised and never counted as new samples; no packet failed its CRC.
- **Loss hurts TCP latency in steps of the retransmission timeout.** With 1% loss the median ping-pong RTT is unchanged, but p99 jumps to 210 ms, which is Linux's 200 ms minimum RTO: a lone small message that is lost produces no duplicate ACKs, so fast retransmit cannot fire. This head-of-line blocking is the reason telemetry is on UDP, where a lost sample costs one sample and nothing waits behind it.
- **Bulk throughput with 10 ms delay is limited by the application window, not by TCP:** 4 clients x 16 x 16 KiB = 1 MiB in flight per 20.2 ms RTT is about 52 MB/s, and 51.1 MB/s was measured. Loss on top of delay is what collapses TCP: 1.29 MB/s in the WAN mix, where every loss also halves the congestion window.
- Pure reordering at 10 ms delay halves bulk throughput (25.7 vs 51.1 MB/s): reordered segments trigger duplicate ACKs and spurious fast retransmits.

Notes: the server's 500 Hz timer coalesces missed expirations instead of bursting to catch up, so on a busy machine fewer samples were sent in some scenarios (`udp_expected` is 6,437 to 7,500 for 7,500 nominal; the `*_server.json` files have the sender's counts). Sequence numbers are assigned per sent packet, so this does not appear as loss. One-way delay uses `CLOCK_MONOTONIC` on both ends, which is valid here only because both namespaces share one kernel.

### Tests and static analysis

`results/tests/ctest_default.txt`, `ctest_asan.txt` and `ctest_tsan.txt`: 70 of 70 tests pass in the default, AddressSanitizer + UndefinedBehaviorSanitizer, and ThreadSanitizer builds. `clang-tidy` (bugprone, performance and concurrency checks, warnings as errors), `cppcheck` and `clang-format --dry-run --Werror` are clean; CI runs all of them.


## Limits (read before quoting any number)

- **Loopback and veth inside WSL2 only.** The benchmarks use the loopback interface (64 KiB MTU, no NIC, no wire), and the netem runs use a veth pair between two network namespaces on one kernel. Both run in a WSL2 Hyper-V VM on a Windows laptop (AMD Ryzen 5 8645HS, 12 logical CPUs, 15 GiB), while other workloads were using the same machine (load averages are recorded in `results/bench/machine_*.txt` and `results/netem/conditions.txt`). VM scheduling and timer behaviour dominate the tail latencies. None of these numbers describe a physical network, Wi-Fi or a real robot.
- **One-way UDP delay** uses the sender's `CLOCK_MONOTONIC`, which is only comparable because both ends share one kernel. Across machines it would need synchronized clocks (PTP) or RTT-based measurement.
- **Not a production protocol.** No TLS, no authentication or authorization, no replay protection, IPv4 only, no protocol negotiation beyond a version byte. Anyone who can reach the port can send commands.
- **Single-threaded server.** Throughput is bounded by one core. At large messages a byte-wise table CRC-32, computed twice per echoed byte, is the bottleneck (see the CRC table).
- **Telemetry has no congestion response** and a fixed rate; under sustained loss it keeps sending, which is fine on a LAN and unfriendly on a shared WAN.
- **Housekeeping is O(clients) per 10 ms tick** (idle and heartbeat checks scan every session). Fine for thousands of clients, not for 100k; a timer wheel would fix it.
- **Out of file descriptors** (`EMFILE` on accept) is only logged; with level-triggered epoll the listener stays readable and the loop busy-polls until an fd frees up. The usual fix is a reserved spare fd to accept-and-close.
- The open-loop load generator delays (never skips) sends when its window is full, and measures latency from the actual send time, so it partly hides queueing delay (coordinated omission). The `late sends` column counts sends that ran more than 1 ms behind schedule.

## Next steps

- **TLS** on the command channel (OpenSSL in non-blocking mode; `SSL_ERROR_WANT_READ/WRITE` changes the epoll interest logic) with mutual authentication between robot and operator.
- **QUIC** (for example via msquic or quiche): independent streams remove TCP head-of-line blocking, datagrams could carry telemetry on the same connection, and connection migration helps robots that roam between access points.
- **ROS 2 bridge**: an `rclcpp` node that forwards `/cmd_vel` as COMMAND frames and republishes telemetry as `nav_msgs/Odometry`, to compare against DDS over the same netem profiles.
- Multi-threaded server with `SO_REUSEPORT` (one loop per core), slicing-by-8 or hardware-assisted CRC, `io_uring`, measurements on real NICs and Wi-Fi.

## License

MIT, see [LICENSE](LICENSE).
