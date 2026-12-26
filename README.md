# robot-telemetry-net

[![CI](https://github.com/polagoni-m/robot-telemetry-net/actions/workflows/ci.yml/badge.svg)](https://github.com/polagoni-m/robot-telemetry-net/actions/workflows/ci.yml)

A C++17 networking library and tools for robot telemetry and commands, written directly on Linux POSIX sockets: a reliable **TCP command channel** (versioned length-prefixed framing, epoll server, backpressure, heartbeats, reconnect with backoff) and a **UDP telemetry stream** (fixed 64-byte packets, loss/reorder/duplicate accounting, multicast discovery). Benchmarked on loopback and tested under `tc netem` delay, loss, reordering and duplication.

![Demo: discovery, commands and UDP loss accounting under netem](docs/demo.gif)

*A recorded session (`scripts/record_demo.sh --record`): robot and operator in two network namespaces joined by a veth pair with `netem delay 10ms loss 2%` on both ends. The client finds the server by multicast, sends 20 commands/s and counts UDP telemetry loss. Real program output, rendered with asciinema + agg; the robot is a simulated unicycle model and the network impairment comes from netem.*

No Boost.Asio or other networking framework: the point is the socket-level details (non-blocking connect, partial reads and writes, `EAGAIN`, `EPOLLOUT` management, half-close vs RST, `TIME_WAIT`, Nagle).

| | |
|---|---|
| Library | `librtn`: framing, CRC-32, explicit big-endian serialization, epoll/eventfd/timerfd reactor, TCP server and reconnecting client, UDP publisher/receiver, sequence tracker, multicast discovery |
| Tools | `telemetry_server` (simulated robot), `telemetry_client` (operator console), `rtn_loadgen` (N clients x M msgs/s, UDP packet rate, CRC throughput) |
| Tests | GoogleTest unit + localhost integration tests, randomized framing tests, ASan/UBSan and TSan builds |
| Experiments | loopback benchmarks and `tc netem` impairment runs, scripted, results committed under [`results/`](results/) |
| VLAN lab | Linux-bridge VLAN switches, 802.1Q trunks, router-on-a-stick and fault drills in rootless namespaces ([section](#vlan--software-switch-lab)) |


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
                    backpressure, UDP stream, multicast discovery, telemetry_server restart
scripts/       check.sh, bench_loopback.sh, netem_experiments.sh, record_demo.sh, plot_bench.py, netem_summary.py,
               vlan_lab.sh
lab/vlan/      VLAN / software switch lab: topology, rootless namespace wrapper, capture tools, pytest suite
docs/          demo.gif, vlan_lab_runbook.md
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
| 8 | 4 | `seq` | per stream, starts at 0 when the sender starts, wraps at 2^32 |
| 12 | 4 | reserved | 0 |
| 16 | 8 | `t_send_ns` | sender `CLOCK_MONOTONIC_RAW` (one-way delay is only meaningful on one host) |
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

**Heartbeats, timeouts, reconnect.** Both sides send HEARTBEAT every 500 ms and treat 2 s without *any* received byte as a dead peer. TCP keepalive defaults to 2 hours and only proves the peer's kernel is alive; an application heartbeat also catches a hung process (the `MuteServer` test fixture keeps TCP up but never answers). The client reconnects with exponential backoff (100 ms doubling to 5 s) and jitter (each delay drawn from the upper half of the ceiling, per-client seed), so a fleet that lost the same server does not reconnect in lockstep. The backoff resets only after a successful HELLO_ACK, not after a bare TCP connect. While the server has paused reading a client (backpressure), that client's heartbeats sit unread in the kernel, so during a pause the peer accepting reply bytes counts as liveness instead; a peer that stops reading still times out. The simulated robot stops (zero velocity, e-stop unchanged) when the client whose SetVelocity is in effect disconnects or times out; other clients can come and go without affecting it.

**Graceful shutdown.** `shutdown()` stops accepting, sends BYE to every client and flushes; each session then half-closes (`shutdown(SHUT_WR)`) and reads until the peer's FIN before closing. Closing with unread input would make Linux send an RST, which can destroy the BYE or ERROR the peer has not read yet. Every closing stage has a 1 s grace deadline, so a peer that never answers cannot hold the server open. For a half-closed client that is still reading its replies, the deadline moves on by another 1 s each time the client has taken at least 16 KiB more (`close_min_progress`), counting the bytes in the server's queue and in the kernel's send buffer (`SIOCOUTQ`). A client that stops reading is reset about 1 s after closing has begun, or after about 3 s if the server was still paused on a full queue, and one that only trickles cannot stay for good: with at most 8 MiB queued plus the kernel's send buffer, a close ends within about 15 minutes. The kernel reports a slow reader's progress in large steps, so a very slow reader is reset as well: with default buffers on loopback, 7 MiB of replies arrived completely at 200 KB/s but not at 100 KB/s. The client's `stop()` works the same way: BYE, flush, `shutdown(SHUT_WR)`, then it reads until the server closes (at most 500 ms in total), so its last commands are not lost to an RST. It joins the client's loop thread, so it must not be called from a frame or state handler, which run on that thread. A client that half-closes (`shutdown(SHUT_WR)` after its last request) is not dropped on EOF: the server answers every complete frame it received, flushes the replies, and then takes the same lingering-close path. The listener uses `SO_REUSEADDR` so a restarted server can bind while old connections sit in `TIME_WAIT`.

**UDP for telemetry, TCP for commands.** Telemetry is periodic and latest-value-wins: a retransmitted old pose is worth less than the next one, and on TCP one lost segment would stall all later samples (head-of-line blocking; see the RTO-sized command latencies under loss in the netem results). Commands must arrive once and in order, so they stay on TCP with an application-level ack. A burst of telemetry loss can never delay an e-stop. The receiver measures what the network did instead of hiding it: a 32-bit sequence number is unwrapped with serial-number arithmetic (RFC 1982) and a 4096-entry bitmap window separates late (reordered) packets from duplicates.

**Following a restarted sender.** A robot process that restarts numbers its telemetry from 0 again. The receiver recognises this from the send timestamp that every packet already carries, so the 64-byte format has no session field and stays compatible with senders that write 0 in the reserved bytes. Within one session a higher sequence number never has an earlier send time, and the sender's monotonic clock keeps running when only the process restarts. A packet that is not ahead in sequence but was sent later therefore starts a new session, and its pose and e-stop bit are used at once. Late or duplicated packets from the previous session have earlier send times, so they are ignored and counted as `other_session`. Loss is summed per session, so the jump back to 0 is not counted as loss; `restarts` counts the sessions after the first. If the sender's machine reboots, its clock restarts too: when send times jump by more than 5 s against the local clock, the receiver switches after three such packets in rising order; copies and swapped neighbours in between do not disturb the count. A burst of old packets that arrives more than 5 s late can look the same for a moment: the pose then goes back until three live packets have arrived in a row, and that run's `restarts` and loss figures are too high. If the first packet received after a restart already has a higher sequence number than the previous session reached, the pose still updates but the jump is counted as a gap. One receiver follows one stream.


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
scripts/record_demo.sh             # the session in docs/demo.gif (--record re-renders it)
```

The netem and demo scripts create namespaces `rtn-srv`/`rtn-cli`, veths `rtnv0`/`rtnv1` and the subnet 10.77.0.0/24 by default; `NETEM_PREFIX`, `NETEM_SUBNET`, `NETEM_PORT`, `NETEM_MCAST_PORT` and `NETEM_OUT` change them, so a second copy can run beside the first.

Every tool prints `--help`. Ctrl-C on the server performs the graceful shutdown (BYE, flush, drain).

## Tests

| Suite | What it covers |
|---|---|
| `tests/unit` (64 tests) | frame layout and round trip at 0 B to 1 MiB; reassembly fed **one byte at a time**; many frames per read; rejection of bad magic, version, type, reserved bits, oversize length (before buffering) and CRC; CRC-32 check values and every single-bit flip; big-endian and float encoding, bounds-checked reader; sequence arithmetic and tracker across the **2^32 wrap**, reorder, duplicates, window sliding and a randomized ground-truth comparison; a **restarted or rebooted telemetry sender** (new session at once, loss summed per session, late and duplicated packets of the previous session ignored, a reboot found even when every packet arrives twice or neighbours are swapped); backoff schedule, cap, reset, jitter bounds and seeding; telemetry packet layout and corruption; percentile math |
| `tests/unit/test_frame_fuzz.cpp` | randomized framing: random payloads with random read splits always reassemble; a random bit flip anywhere is never delivered as a valid frame; random garbage never crashes or grows buffers without bound (fixed seeds; `RTN_FUZZ_ITERS` runs longer) |
| `tests/integration` (36 tests, real sockets on 127.0.0.1) | handshake, echo, command ack, heartbeats; 64 concurrent clients x 50 requests; idle-timeout of a silent client; handshake and sequence-gap enforcement; a 900 KiB echo through a 64 KiB send buffer (partial writes counted); graceful shutdown with BYE; **server restart with client auto-reconnect** (single client and 20 clients); backoff instead of spinning; heartbeat timeout against a hung server; **malformed input** (HTTP text, bad CRC, 512 MiB length claim, truncated frame, 100 connections of random abuse) without crashing and while still serving a good client; **backpressure** (server stops reading a non-reading client, other clients unaffected, nothing lost); a slow reader stays connected through long read pauses; a **half-closed client** still gets all 150 replies, and is closed normally when one reply passes the high watermark; a slow half-closed reader gets every reply, one that stops or reads too slowly is reset; every command sent before `stop()` is executed; broadcast overload drop; client-side queue limit (including frames on their way to the socket queue) and oversize-payload refusal; UDP stream on loopback; server-to-client telemetry subscription; multicast discovery; the `telemetry_server` binary **killed and started again** while the client stays up (pose and e-stop bit follow the new process), and the simulated robot stopping when its driver disconnects, but not when another operator has taken over |

Logs of the last local runs: [`results/tests/`](results/tests/).


## Results

All numbers below are copied from files in [`results/`](results/), which the scripts regenerate, and were measured with the tools in this repository. The loopback timings were taken with `CLOCK_MONOTONIC_RAW`, which is what the tools read. Timings in sections labelled `CLOCK_MONOTONIC` are from earlier runs on a clock that time synchronisation speeds up or slows down. While the loopback runs were made, `CLOCK_MONOTONIC_RAW` advanced 6.5 to 7.0% more than `CLOCK_MONOTONIC` in this VM (`results/bench/clock.csv`), so figures from the two clocks are not compared with each other. Loopback numbers are the **median of 3 runs** (5 s measured after a 1 s warm-up each); per-run rows are in the CSV files. Environment: WSL2 (kernel 6.18, Hyper-V VM) on an AMD Ryzen 5 8645HS laptop, 12 logical CPUs, GCC 13, Release build; server pinned to CPU 0, load generator to CPUs 1-11. The 1-minute load average was between 0.44 and 4.06 at the start and end of the benchmark sections, the benchmark itself included (`results/bench/machine_*.txt`, one file per section). Figures vary from run to run on this shared machine; the per-run rows show the spread. **Read [Limits](#limits-read-before-quoting-any-number) before quoting any of them.**

### TCP on loopback ([`results/bench/summary.md`](results/bench/summary.md))

*Clock for the timings in this section: `CLOCK_MONOTONIC_RAW`.*

Round-trip latency, one client, one request in flight (ECHO_REQUEST -> ECHO_REPLY, timestamps carried in the payload):

| Payload | msgs/s | p50 RTT | p90 RTT | p99 RTT |
|---:|---:|---:|---:|---:|
| 16 B | 12,010 | 79.1 us | 96.7 us | 137 us |
| 64 B | 11,724 | 81.0 us | 99.2 us | 140 us |
| 1 KiB | 10,860 | 88.4 us | 107 us | 152 us |
| 16 KiB | 4,209 | 229 us | 265 us | 368 us |
| 64 KiB | 1,508 | 647 us | 733 us | 961 us |

![TCP RTT vs message size](results/plots/bench_latency_vs_size.png)

Throughput, 8 clients x 32 requests in flight (pipelined), one server thread:

| Payload | msgs/s | payload MB/s (one direction) | p50 RTT | p99 RTT |
|---:|---:|---:|---:|---:|
| 16 B | 641,258 | 10.3 | 392 us | 726 us |
| 64 B | 598,958 | 38.3 | 417 us | 856 us |
| 256 B | 465,071 | 119 | 486 us | 1,234 us |
| 1 KiB | 176,899 | 181 | 1,224 us | 3,125 us |
| 4 KiB | 53,588 | 219 | 4,136 us | 9,063 us |
| 16 KiB | 14,107 | 231 | 17,869 us | 20,595 us |
| 64 KiB | 3,429 | 225 | 73,381 us | 85,999 us |

![TCP throughput vs message size](results/plots/bench_throughput_vs_size.png)

Where the ceiling comes from: from 4 KiB upward the single server thread levels off at 219 to 231 MB/s of payload. The byte-wise table CRC-32 measures 562 to 666 MB/s on one core (`crc.csv`), and an echo checksums every byte twice (verify on receive, compute on send), which alone would cap the echo at roughly 280 to 330 MB/s; the remaining per-byte cost is copying (socket -> decoder buffer -> frame payload -> send queue). Slicing-by-8 CRC, or dropping the CRC under TLS, and fewer copies would be the first optimisations. With pipelining, large-message RTTs are queueing delay: 32 requests in flight per client wait behind each other.

Scaling with clients (64 B, each client one request in flight):

| Clients | msgs/s | p50 RTT | p99 RTT |
|---:|---:|---:|---:|
| 1 | 11,466 | 82.5 us | 163 us |
| 8 | 43,083 | 159 us | 409 us |
| 32 | 59,052 | 493 us | 1,292 us |
| 64 | 66,481 | 915 us | 2,221 us |
| 128 | 74,010 | 1,625 us | 4,064 us |
| 256 | 59,366 | 4,151 us | 8,571 us |

![Scaling with clients](results/plots/bench_vs_clients.png)

Ping-pong costs a `recv` + `sendmsg` + `epoll_wait` cycle on the server for every message, so one server thread saturates at roughly 59,000 to 74,000 messages/s from 32 clients on; after that, adding clients mainly adds queueing (Little's law: 128 clients / 74.0k msgs/s = 1.73 ms, close to the 1.62 ms p50). The runs spread widely at this end: 48k to 82k msgs/s at 128 clients and 57k to 81k at 256, so the lower median at 256 clients (59k against 74k) is within the run-to-run spread. The median RTT still grows from 1.62 to 4.15 ms. With 8 clients pipelining 32 requests each, the same server thread moves about 600,000 msgs/s at 64 B, because one `recv` returns many frames and one `sendmsg` writes many replies. No errors in any run.

Open loop, 32 clients each sending at a fixed rate (64 B):

| Offered (total) | Achieved | p50 RTT | p99 RTT |
|---:|---:|---:|---:|
| 3,200 msgs/s | 3,200 | 91.0 us | 498 us |
| 32,000 msgs/s | 32,000 | 65.7 us | 441 us |
| 128,000 msgs/s | 127,995 | 135 us | 815 us |

#### Nagle: `TCP_NODELAY` on vs off

| `TCP_NODELAY` | In flight | msgs/s | p50 RTT | p99 RTT | max RTT |
|---:|---:|---:|---:|---:|---:|
| on | 1 | 11,468 | 82.9 us | 148 us | 3,260 us |
| on | 8 | 131,577 | 51.9 us | 156 us | 3,398 us |
| off | 1 | 10,589 | 81.1 us | 152 us | 49,975 us |
| off | 8 | 111,657 | 69.8 us | 162 us | 3,762 us |

With one request in flight Nagle rarely has anything to hold back, so the median is about the same (81.1 against 82.9 us), but every one of the three runs with Nagle enabled (`TCP_NODELAY` off) had a worst-case RTT of 47.7 to 50.4 ms (`tcp_nagle.csv`), the classic Nagle plus delayed-ACK stall; with `TCP_NODELAY` the worst case was 1.4 to 3.3 ms. With 8 requests in flight, Nagle holds small replies until earlier ones are acknowledged: throughput drops 15% and the median RTT rises 34%. On loopback the ACK comes back within microseconds; on a real link each hold lasts up to an RTT, so the gap grows.

![Nagle](results/plots/bench_nagle.png)

### UDP packet rate on loopback

*Clock for the timings in this section: `CLOCK_MONOTONIC_RAW`.*

64-byte telemetry datagrams (encode + CRC on every packet), one sender thread and one receiver thread:

| Sender | Target | Sent pps | Received pps | Loss |
|---|---:|---:|---:|---:|
| `send()` per packet | max | 180,646 | 180,649 | 0.000% |
| `sendmmsg()` batches of 32 | max | 253,248 | 253,250 | 0.000% |
| `send()` per packet, paced | 100,000 pps | 100,000 | 100,002 | 0.000% |

(Received pps is computed over the receiver's first-to-last packet span, which is why it can be a hair above the sent rate.) In this VM the per-datagram kernel path on the sending side, not the receiver, is the limit: the receive buffer (8 MiB as reported by `getsockopt`) never overflowed.

### Under network impairment: `tc netem` ([`results/netem/netem_summary.csv`](results/netem/netem_summary.csv))

*Clock for the timings in this section: `CLOCK_MONOTONIC` (earlier runs, see [Results](#results)).*

Two network namespaces joined by a veth pair; the same netem qdisc is applied to both directions (so `delay 10ms` means a 20 ms RTT). Per scenario: telemetry at 500 Hz for 15 s plus SetVelocity commands at 20 Hz (`telemetry_client`), then a TCP ping-pong run (1 client, 64 B) and a bulk run (4 clients x 16 KiB x 16 in flight), 8 s each. Multicast discovery across the veth link succeeded (`results/netem/conditions.txt`).

| Scenario (netem, each direction) | UDP loss | UDP reordered | UDP dup | UDP one-way p50 / p99 | Command RTT p50 / p99 | TCP ping-pong p50 / p99 | TCP bulk |
|---|---:|---:|---:|---:|---:|---:|---:|
| baseline (none) | 0.0% | 0 | 0 | 0.048 / 0.123 ms | 0.164 / 0.263 ms | 0.075 / 0.139 ms | 261.4 MB/s |
| delay 10ms | 0.0% | 0 | 0 | 10.06 / 10.18 ms | 20.21 / 20.51 ms | 20.17 / 20.57 ms | 51.5 MB/s |
| delay 10ms, jitter 3ms (normal) | 0.013% | 2,985 | 0 | 10.05 / 17.12 ms | 20.31 / 29.01 ms | 20.45 / 28.74 ms | 37.7 MB/s |
| loss 1% | 1.040% | 0 | 0 | 0.046 / 0.113 ms | 0.164 / 158.8 ms | 0.076 / 205.6 ms | 257.5 MB/s |
| loss 5% | 5.067% | 0 | 0 | 0.044 / 0.090 ms | 0.173 / 168.6 ms | 0.079 / 217.7 ms | 31.6 MB/s |
| delay 10ms, reorder 25% (corr. 50%) | 0.0% | 1,543 | 0 | 10.06 / 10.15 ms | 20.20 / 20.32 ms | 20.21 / 20.31 ms | 28.2 MB/s |
| duplicate 2% | 0.0% | 0 | 156 | 0.048 / 0.099 ms | 0.185 / 0.279 ms | 0.079 / 0.159 ms | 247.7 MB/s |
| WAN mix: delay 20ms +/- 5ms, loss 2%, dup 1% | 1.837% | 4,005 | 71 | 20.04 / 31.69 ms | 41.56 / 143.3 ms | 41.57 / 539.6 ms | 1.17 MB/s |

![netem UDP](results/plots/netem_udp.png)
![netem TCP](results/plots/netem_tcp.png)

What the table shows:
- **The UDP receiver's accounting matches what netem was told to do:** 1.04% and 5.07% loss for `loss 1%` and `loss 5%`, duplicates only when duplication is configured, and reordering only when packets get independent delays (jitter, or `reorder`). Duplicates are recognised and never counted as new samples; no packet failed its CRC. (In the jitter run, 1 of 7,479 packets was never received.)
- **Loss hurts TCP latency in steps of the retransmission timeout.** With 1% loss the median ping-pong RTT is unchanged, but p99 jumps to 206 ms, which is Linux's 200 ms minimum RTO: a lone small message that is lost produces no duplicate ACKs, so fast retransmit cannot fire. This head-of-line blocking is the reason telemetry is on UDP, where a lost sample costs one sample and nothing waits behind it.
- **Bulk throughput with 10 ms delay is limited by the application window, not by TCP:** 4 clients x 16 x 16 KiB = 1 MiB in flight per 20.2 ms RTT is about 52 MB/s, and 51.5 MB/s was measured. Loss on top of delay is what collapses TCP: 1.17 MB/s in the WAN mix, where every loss event also shrinks the congestion window.
- Pure reordering at 10 ms delay roughly halves bulk throughput (28.2 vs 51.5 MB/s): reordered segments trigger duplicate ACKs and spurious fast retransmits.

Notes: the server's 500 Hz timer coalesces missed expirations instead of bursting to catch up, so slightly fewer samples than nominal were sent in some scenarios (`udp_expected` is 7,460 to 7,500 for 7,500 nominal; the `*_server.json` files have the sender's counts). Sequence numbers are assigned per sent packet, so this does not appear as loss. One-way delay was measured with `CLOCK_MONOTONIC` on both ends in these runs, which is valid only because both namespaces share one kernel. The namespace, veth and address names in `results/netem/raw/` (`rtv-*`, 10.78.0.0/24) come from the environment overrides used for that run.

### Tests and static analysis

`results/tests/ctest_default.txt`, `ctest_asan.txt` and `ctest_tsan.txt`: 100 of 100 tests (64 unit, 36 integration) pass in the default, AddressSanitizer + UndefinedBehaviorSanitizer, and ThreadSanitizer builds. `clang-tidy` (bugprone, performance and concurrency checks, warnings as errors), `cppcheck` and `clang-format --dry-run --Werror` are clean; CI runs all of them with GCC and Clang. The CI netem job runs a short 2-scenario version of the experiment on the GitHub runner; if the runner cannot create namespaces or load `sch_netem`, the script prints `SKIP: ...` and the job passes without numbers. The committed netem results come only from the local runs described above.


## VLAN / software switch lab

**Software only — Linux bridge in network namespaces; no hardware switch.** A two-switch VLAN network built from Linux bridges with `vlan_filtering 1`, veth pairs and network namespaces, inside an unprivileged user namespace (`unshare --user --map-root-user --net --mount`): no sudo, nothing changed on the host, everything gone when the command exits. It is used to practise and test IP configuration, 802.1Q tagging, inter-VLAN routing and fault-finding, and to run this repository's tools across VLANs.

```
   VLAN 10 / 20 / 30 access ports (untagged, PVID = VLAN)
 h10a h20a h30a                                   h10b h20b h30b
   |    |    |                                     |    |    |
 +-------------+   trunk: 10, 20, 30 tagged     +-------------+
 |  sw1 (br0)  |--------------------------------|  sw2 (br0)  |
 +-------------+   tr-sw2 <-> tr-sw1            +-------------+
        | trunk: 10, 20 tagged (tr-r1)
 +-------------+
 |  r1  eth0   |  router-on-a-stick: eth0.10 10.10.0.1/24, eth0.20 10.20.0.1/24
 +-------------+  VLAN 30 (10.30.0.0/24) has no sub-interface: closed L2 segment

 VLAN 10 10.10.0.0/24: h10a .11, h10b .12   VLAN 20 10.20.0.0/24: h20a .11, h20b .12
```

```bash
scripts/vlan_lab.sh test       # pytest suite: builds the topology per test, ~1 min
scripts/vlan_lab.sh measure    # regenerates results/vlan/ (~4 min, builds build-release first)
scripts/vlan_lab.sh shell      # interactive: ip netns exec sw1 bridge vlan show, ...
```

| File | What it is |
|---|---|
| [`lab/vlan/topology.sh`](lab/vlan/topology.sh) | the topology as plain `ip`/`bridge` commands (`up`, `down`, `status`) |
| [`lab/vlan/labns.sh`](lab/vlan/labns.sh) | runs a command in a private user + network + mount namespace (tmpfs `/run` so `ip netns` works rootless) |
| [`lab/vlan/netdiag.py`](lab/vlan/netdiag.py) | stdlib tools: AF_PACKET capture to pcap (restores the VLAN tag from `PACKET_AUXDATA` like libpcap), pcap decoder, ARP probe / duplicate address detection, DHCP probe, DNS query |
| [`lab/vlan/tests/`](lab/vlan/tests/) | 15 lab tests: switch config, connectivity policy, tags in captures, TTL, multicast scope, 5 fault drills, 3 DHCP/DNS tests |
| [`docs/vlan_lab_runbook.md`](docs/vlan_lab_runbook.md) | verification checklist and fault-finding runbook (symptom, commands, evidence, fix) |
| [`results/vlan/`](results/vlan/) | matrix, pcaps, latency/throughput, fault evidence, DHCP/DNS results from the last local run |

### What was measured ([`results/vlan/`](results/vlan/), local run, WSL2, rootless mode)

**Connectivity matrix** ([`connectivity_matrix.md`](results/vlan/connectivity_matrix.md)): 42 source/destination pairs (6 hosts x 5 other hosts + 2 gateways), 5 pings each; all 42 matched the intended policy (same VLAN reachable, 10 <-> 20 routed, VLAN 30 isolated). From VLAN 10 to VLAN 30, r1 answers *Destination Net Unreachable* (it has no route), and a routed reply arrives with `ttl=63` against `ttl=64` within a VLAN.

**802.1Q on the wire** ([`pcaps/`](results/vlan/pcaps/), decoded in [`pcaps/README.md`](results/vlan/pcaps/README.md); the test suite asserts the same properties on every run):

| Capture point | Frames | Tagged | VLAN IDs | Largest frame |
|---|---:|---:|---|---:|
| sw1 trunk to sw2 | 19 | 19 | 10, 20, 30 | 1518 B |
| sw1 trunk to r1 | 14 | 14 | 10, 20 | 1518 B |
| sw1 access port h10a | 10 | 0 | untagged | 1514 B |
| sw2 access port h20b | 10 | 0 | untagged | 1514 B |

The same 1500-byte IP packet is a 1514-byte frame on the access port and 1518 bytes on the trunk: the 4-byte 802.1Q tag (frame sizes without FCS). On the r1 trunk the routed echo request appears twice, once tagged 10 with TTL 64 (in from h10a) and once tagged 20 with TTL 63 (out to VLAN 20): router-on-a-stick hairpinning through one port.

**Latency and throughput per path** ([`perf_summary.md`](results/vlan/perf_summary.md), median of 3 runs, server `telemetry_server` in h10a; ping 500 x 2 ms; TCP ping-pong 64 B and bulk 4 clients x 16 KiB x 16 in flight for 5 s after 1 s warm-up; UDP telemetry 500 Hz for 5 s; the TCP and UDP timings here were taken with `CLOCK_MONOTONIC`, before the switch described under [Results](#results)):

| Path | ping p50 / p99 | TCP ping-pong p50 / p99 | TCP bulk | UDP one-way p50 / p99 | UDP loss |
|---|---:|---:|---:|---:|---:|
| same VLAN 10, across the sw2-sw1 trunk (h10b) | 0.048 / 0.173 ms | 0.103 / 0.258 ms | 196.1 MB/s | 0.103 / 0.544 ms | 0% |
| VLAN 20 -> 10 routed by r1, same switch (h20a) | 0.048 / 0.149 ms | 0.111 / 0.328 ms | 199.4 MB/s | 0.104 / 0.335 ms | 0% |
| VLAN 20 -> 10 routed, across the trunk and r1 (h20b) | 0.056 / 0.145 ms | 0.109 / 0.290 ms | 202.6 MB/s | 0.115 / 0.318 ms | 0% |

These are veth + Linux bridge + namespace forwarding costs inside a VM, not switch numbers, and **the routing hop did not show up as a measurable penalty here**: the medians of the three paths are within 0.01 ms of each other for ping and TCP ping-pong and within 4% for TCP bulk, less than the run-to-run spread of this machine (TCP bulk 172-205 MB/s over the 9 runs in [`perf_runs.csv`](results/vlan/perf_runs.csv); load average 3.3 at the start of the run with other workloads on the laptop, [`conditions.txt`](results/vlan/conditions.txt)). An earlier run on the same machine ranked the paths differently; the useful result is that all three paths carry the telemetry stream without loss at sub-millisecond latency.

**Fault drills** ([`faults.md`](results/vlan/faults.md) has the verbatim output; procedures in the [runbook](docs/vlan_lab_runbook.md)):

| Fault | Symptom measured | Evidence that pins it down | Fix verified |
|---|---|---|---|
| Wrong PVID (h10b port in VLAN 20) | h10b: 0/3 replies to its own subnet and its gateway | `bridge vlan show` = 20 PVID; `bridge fdb` learns h10b's MAC in VLAN 20; trunk capture shows its ARP tagged 20 | yes |
| VLAN 20 missing on one trunk end | VLAN 20 h20a <-> h20b 0/3, VLAN 10 across the same trunk 3/3 | trunk ends disagree in `bridge vlan show`; capture: VLAN 20 leaves sw1, nothing in VLAN 20 comes back | yes |
| Router sub-interface eth0.20 down | h10a -> h20a fails with *Destination Net Unreachable* from 10.10.0.1; h20a <-> h20b still 3/3 | `ip -br link`: eth0.20 DOWN; `ip route`: no 10.20.0.0/24 | yes |
| MTU 9000 on h10a + its port, 1500 elsewhere | inside VLAN 10, DF pings up to 1476 B payload pass, 1477 B and above get no reply and **no error**; via r1, 1473 B triggers *Frag needed (mtu = 1500)* | `ip -br link` / `ip link` MTUs; `ip route get` shows cached `mtu 1500` | yes |
| Duplicate IP (h10b set to 10.10.0.11) | r1's ARP entry for 10.10.0.11 flips between the two MACs depending on which host last talked to it | ARP probe from r1 gets replies from 2 MACs; DAD probe (sender 0.0.0.0) from h10a gets a reply | yes |
| DHCP scope exhausted (VLAN 20 pool of one address) | first client gets 10.20.0.100; the second gets no OFFER at all | dnsmasq log: `DHCPDISCOVER(eth0.20) ... no address available`; VLAN 10 still leases | no fix applied (drill ends at diagnosis) |

Recovery after each fix was immediate (first reply within 0.01 s) except one case: after re-adding VLAN 20 to the trunk, h20b's first routed reply took 1.09 s, because its ARP entry for the gateway had been left `FAILED` by the outage and is only retried on the next attempt.

The 1476-byte limit is a Linux detail worth knowing: bridge and veth forwarding accept frames up to MTU + 14 + 4 bytes (room for one VLAN tag), so a 1504-byte IP packet still crosses a 1500-MTU port, and only larger ones are dropped silently.

**Multicast discovery stays inside its VLAN** (`test_multicast_discovery_stays_inside_its_vlan`): `telemetry_client --discover` finds the robot from the same VLAN but not from VLAN 20, because r1 does not forward multicast; unicast `--host 10.10.0.11` from VLAN 20 works. A fleet split across VLANs needs a multicast router/IGMP proxy or a configured server address.

**DHCP and DNS** ([`dhcp_dns.md`](results/vlan/dhcp_dns.md)): dnsmasq on the router sub-interfaces serves one scope, gateway and DNS server per VLAN and a `robots.lab` zone. h10b and h20b (on sw2, so every exchange crosses the trunk) each completed DISCOVER/OFFER/REQUEST/ACK and got an address from their own VLAN's pool (10.10.0.114, 10.20.0.148) with that VLAN's gateway and DNS server and a 1 h lease; both names resolve from VLAN 10 and VLAN 20, and an unknown name returns NXDOMAIN (rcode 3) instead of timing out. dnsmasq is not installed on the development machine and the lab installs nothing, so locally it ran an unpacked copy: `apt-get download dnsmasq-base && dpkg -x dnsmasq-base_*.deb .tools/dnsmasq`, then `RTN_DNSMASQ=$PWD/.tools/dnsmasq/usr/sbin/dnsmasq scripts/vlan_lab.sh test` (no root needed; `.tools/` is git-ignored). Functional results only: no DHCP timing is reported.

Local test run: 15 passed (3 consecutive runs, including the 3 DHCP/DNS tests with the unpacked dnsmasq). The CI job `vlan-lab` (ubuntu-24.04) installs `dnsmasq-base`, requires the DHCP/DNS tests to pass and runs a quick measurement. It tries the rootless path first; Ubuntu 24.04 restricts unprivileged user namespaces through AppArmor by default, so on a GitHub runner the job will most likely use the fallback `sudo unshare --net --mount` (CI only; the log line `labns: ... -> sudo unshare` shows which path ran).

Limits of the lab: one kernel, no switch ASIC, no PHYs or cabling faults, no STP/LACP/LLDP, no QinQ or voice VLANs; the Linux bridge forwards in software, so none of the numbers above describe a physical switch.

## Limits (read before quoting any number)

- **Loopback and veth inside WSL2 only.** The benchmarks use the loopback interface (64 KiB MTU, no NIC, no wire), and the netem runs use a veth pair between two network namespaces on one kernel. Both run in a WSL2 Hyper-V VM on a Windows laptop (AMD Ryzen 5 8645HS, 12 logical CPUs, 15 GiB), which is also used for other work (load averages are recorded in `results/bench/machine_*.txt` and `results/netem/conditions.txt`). VM scheduling and timer behaviour dominate the tail latencies. None of these numbers describe a physical network, Wi-Fi or a real robot.
- **One-way UDP delay** uses the sender's `CLOCK_MONOTONIC_RAW`, which is only comparable because both ends share one kernel. Across machines it would need synchronized clocks (PTP) or RTT-based measurement. Both ends must also read the same clock: the figure is wrong when the sender stamps `CLOCK_MONOTONIC`, as earlier builds of this repository and the `telemetryd` daemon of [embedded-linux-platform](https://github.com/polagoni-m/embedded-linux-platform) do. Loss, order and restart detection do not depend on it.
- **Not a production protocol.** No TLS, no authentication or authorization, no replay protection, IPv4 only, no protocol negotiation beyond a version byte. Anyone who can reach the port can send commands.
- **Single-threaded server.** Throughput is bounded by one core. At large messages the byte-wise table CRC-32, computed twice per echoed byte, is the largest per-byte cost (see the CRC table); this is inferred from the numbers, not profiled.
- **Telemetry has no congestion response** and a fixed rate; under sustained loss it keeps sending, which is fine on a LAN and unfriendly on a shared WAN.
- **Housekeeping is O(clients) per 10 ms tick** (idle and heartbeat checks scan every session). Fine for thousands of clients, not for 100k; a timer wheel would fix it.
- **Out of file descriptors** (`EMFILE` on accept) is only logged; with level-triggered epoll the listener stays readable and the loop busy-polls until an fd frees up. The usual fix is a reserved spare fd to accept-and-close.
- The open-loop load generator delays (never skips) sends when its window is full, and measures latency from the actual send time, so it partly hides queueing delay (coordinated omission). The `late sends` column counts sends that ran more than 1 ms behind schedule.

## Next steps

- **TLS** on the command channel (OpenSSL in non-blocking mode; `SSL_ERROR_WANT_READ/WRITE` changes the epoll interest logic) with mutual authentication between robot and operator.
- **QUIC** (for example via msquic or quiche): independent streams remove TCP head-of-line blocking, datagrams could carry telemetry on the same connection, and connection migration helps robots that roam between access points.
- **ROS 2 bridge**: an `rclcpp` node that forwards `/cmd_vel` as COMMAND frames and republishes telemetry as `nav_msgs/Odometry`, to compare against DDS over the same netem profiles.
- Multi-threaded server with `SO_REUSEPORT` (one loop per core), slicing-by-8 or hardware-assisted CRC, `io_uring`, measurements on real NICs and Wi-Fi.

## Docs

- [Design notes](docs/DESIGN_NOTES.md): pipeline, key equations, design choices and where each result comes from.
- Extension branches: [`shm-logger`](https://github.com/polagoni-m/robot-telemetry-net/tree/shm-logger) (shared-memory transport and crash-tolerant data recorder), [`vlan-lab`](https://github.com/polagoni-m/robot-telemetry-net/tree/vlan-lab) (VLAN and software-switch lab with fault drills).

## License

MIT, see [LICENSE](LICENSE).
