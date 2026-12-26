# robot-telemetry-net

[![CI](https://github.com/polagoni-m/robot-telemetry-net/actions/workflows/ci.yml/badge.svg)](https://github.com/polagoni-m/robot-telemetry-net/actions/workflows/ci.yml)

A C++17 networking library and tools for robot telemetry and commands, written directly on Linux POSIX sockets: a reliable **TCP command channel** (versioned length-prefixed framing, epoll server, backpressure, heartbeats, reconnect with backoff) and a **UDP telemetry stream** (fixed 64-byte packets, loss/reorder/duplicate accounting, multicast discovery). Benchmarked on loopback and tested under `tc netem` delay, loss, reordering and duplication.

For processes on the same robot computer it adds a **shared-memory pub/sub transport** (lock-free `mmap` ring buffers with futex wake-ups, benchmarked against TCP, UDP and ROS 2) and a **robot-side data recorder** that writes chunked, CRC-protected log files and recovers every complete chunk after a `kill -9`.

![Demo: discovery, commands and UDP loss accounting under netem](docs/demo.gif)

*A recorded session (`scripts/record_demo.sh --record`): robot and operator in two network namespaces joined by a veth pair with `netem delay 10ms loss 2%` on both ends. The client finds the server by multicast, sends 20 commands/s and counts UDP telemetry loss. Real program output, rendered with asciinema + agg; the robot is a simulated unicycle model and the network impairment comes from netem.*

No Boost.Asio or other networking framework: the point is the socket-level details (non-blocking connect, partial reads and writes, `EAGAIN`, `EPOLLOUT` management, half-close vs RST, `TIME_WAIT`, Nagle).

| | |
|---|---|
| Library | `librtn`: framing, CRC-32, explicit big-endian serialization, epoll/eventfd/timerfd reactor, TCP server and reconnecting client, UDP publisher/receiver, sequence tracker, multicast discovery, shared-memory publisher/subscriber, rtnlog writer/reader and recorder |
| Tools | `telemetry_server` (simulated robot), `telemetry_client` (operator console), `rtn_loadgen` (N clients x M msgs/s, UDP packet rate, CRC throughput), `rtn_shm` (list/clean/pub/sub topics), `rtn_recorder`, `rtn_logtool` (info/topics/verify/export CSV), `rtn_ipc_bench` and `bench/ros2` (IPC benchmark), `rtn_recorder_crashtest` |
| Tests | GoogleTest unit + localhost integration tests, randomized framing tests, multi-process shm and kill -9 tests, ASan/UBSan and TSan builds |
| Experiments | loopback benchmarks, `tc netem` impairment runs, same-host IPC comparison (shm / TCP / UDP / ROS 2, with and without SCHED_FIFO), recorder throughput and 100 seeded kill -9 recovery trials (50 kill times under two fsync policies), scripted, results committed under [`results/`](results/) |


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
               shm.hpp (shared-memory transport) logfile.hpp (rtnlog format) recorder.hpp pattern.hpp
src/           implementations
tools/         telemetry_server.cpp telemetry_client.cpp loadgen.cpp
               rtn_shm.cpp rtn_recorder.cpp rtn_logtool.cpp ipc_bench.cpp recorder_crashtest.cpp
bench/ros2/    the IPC benchmark over rclcpp (separate CMake project, needs ROS 2 Jazzy)
tests/unit/    framing, byte order, CRC, fuzz, sequence tracker, backoff, telemetry, stats,
               shm rings and liveness, rtnlog format and recovery, recorder
tests/integration/  real sockets on 127.0.0.1: many clients, restart/reconnect, malformed input,
                    backpressure, UDP stream, multicast discovery, telemetry_server restart; shm stress, fork/kill -9,
                    recorder kill -9 recovery
scripts/       check.sh, bench_loopback.sh, netem_experiments.sh, record_demo.sh, plot_bench.py, netem_summary.py,
               bench_ipc.sh, plot_ipc.py, bench_recorder.sh, plot_recorder.py
docs/          demo.gif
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


## Shared-memory transport

Processes on the same robot computer do not need the kernel's network stack to talk to each other. `rtn::shm` (`include/rtn/shm.hpp`, `src/shm.cpp`) is a publish/subscribe transport over POSIX shared memory with the same shape as the socket transports: a `ShmPublisher` with `publish()`, a `ShmSubscriber` with a blocking-with-timeout `receive()`, per-endpoint stats, and liveness that mirrors the TCP heartbeats.

**Layout.** A topic is one shared-memory object `/rtnshm_<topic>` (mode 0600, mapped with `mmap`). The creator builds it as an unnamed file in `/dev/shm` (`O_TMPFILE`), fills in the header and only then links it to its name, so the name never refers to a half-initialised topic, and a publisher killed while creating one leaves nothing behind.

| Region | Contents | Written by |
|---|---|---|
| line 0 | magic, layout version, ring kind, slot count (power of two), slot size, offsets | creator, once |
| line 1 | `write_pos`, next message seq, heartbeat timestamp, generation, publisher pid | publisher |
| line 2 | "data" futex word + waiting flag | publisher (both), subscribers (flag) |
| line 3 | `read_pos` (SPSC) | subscriber |
| line 4 | "space" futex word + waiting flag (SPSC publisher waiting on a full ring) | subscriber (both), publisher (flag) |
| subscriber table | one 64-byte entry per subscriber: pid, cursor, received, lost | each subscriber |
| slots | 64-byte slot header (seqlock stamp, msg seq, publish time, lengths, fragment index/count) + payload | publisher |

Every group that a different party writes sits on its own 64-byte cache line, so the publisher's stores never invalidate the line a subscriber spins on except when there is news (no false sharing between the producer and consumer indices). All shared fields are lock-free `std::atomic` (checked with `static_assert(is_always_lock_free)`), which is what makes them valid across processes.

**Two ring kinds.**
- **SPSC (reliable).** A Lamport queue: the publisher owns `write_pos`, the subscriber owns `read_pos`. The publisher copies the message into the slot with plain stores and then publishes `write_pos` (release); the subscriber loads `write_pos` (acquire), which makes the slot contents visible, copies them out and publishes `read_pos` (release) to hand the slot back. The publisher keeps a cached copy of `read_pos` and only touches the subscriber's cache line when its cached view says the ring is full. A full ring makes `publish()` wait (or return `Full` after the timeout), so nothing is lost. A restarted subscriber resumes at `read_pos`.
- **Broadcast (multi-subscriber, lossy).** One publisher, up to `max_subscribers` subscribers, each with its own cursor. The publisher never waits for anyone: a robot's sensor publisher must not stall because a logger is slow. Each slot carries a seqlock stamp (`2*pos+1` while being written, `2*pos+2` when complete). A reader checks the stamp, copies, and checks it again; if the slot was overwritten in between it discards the copy and counts the message as lost. A subscriber that falls more than a ring behind jumps forward and the sequence gap is reported as `lost`, never delivered torn.

**Large messages.** A message bigger than one slot is split over consecutive slots (fragment index/count in each slot header) and committed with a single store of `write_pos`, so a subscriber sees all of it or none of it. `slot_payload` chooses the fragment size; the benchmark compares one 64 KiB slot with 16 fragments of 4 KiB.

**Memory ordering, precisely.**
- SPSC payload: non-atomic `memcpy`, ordered by the release store / acquire load of the position. A ThreadSanitizer negative control (weakening those two to `relaxed`) makes TSan report the `memcpy` race immediately; with release/acquire it is clean.
- Broadcast payload: the reader really does race with the writer (that is what a seqlock is), so a plain `memcpy` would be undefined behaviour. The payload is copied as 8-byte atomic words: the writer uses release stores after setting the odd stamp, the reader uses acquire loads between the two stamp checks (the fence-free seqlock formulation from Boehm, "Can seqlocks get along with programming language memory models?", 2012). On x86-64 these compile to plain `MOV`s; on ARM they cost real barriers.
- Wake-up (below): `seq_cst` on the four operations that form a Dekker-style handshake, so that one of the two sides is guaranteed to see the other.

**Wake-up strategy.** A subscriber with nothing to read either busy-polls (`pause` in the loop), sleeps on a futex, or spins for a configurable time and then sleeps (hybrid). The futex word lives in the shared mapping (no `FUTEX_PRIVATE_FLAG`, because the waiters are in other processes). The protocol avoids both lost wake-ups and useless system calls:

```
publisher:  write slot; write_pos.store(seq_cst); if (waiting.exchange(0) != 0) { word += 1; FUTEX_WAKE(word) }
subscriber: v = word; waiting = 1; if (write_pos == my_pos) FUTEX_WAIT(word, v, <=100 ms)        (all seq_cst)
```

In the single total order of the `seq_cst` operations, the subscriber sets the flag either before the publisher's exchange, so `v` is older than the increment and `FUTEX_WAIT` returns at once or is woken, or after it, so the subscriber sees the new `write_pos` and does not sleep. When nobody sleeps, publishing costs no system call at all. The waker clears the flag, so a subscriber that is killed in its sleep or times out costs the publisher one extra `FUTEX_WAKE`, not one per message. Sleeps are capped at 100 ms so deadlines and liveness are re-checked; a stress test asserts that no round trip ever takes that long (a lost wake-up would show up as exactly that). `eventfd` was the alternative: it plugs into `epoll` (useful for a subscriber that also waits on sockets) but has to be passed between unrelated processes over a Unix socket (`SCM_RIGHTS`) and costs a `read`/`write` system call pair per wake-up; the futex needs nothing but the shared mapping.

**Crash handling.** The control block holds the publisher's pid, a heartbeat timestamp (refreshed by every publish and by `heartbeat()`) and a generation counter. `publisher_state()` reports `Alive`, `Stale` (the pid exists but the heartbeat is old: a hung publisher), `Dead` (`kill(pid, 0)` says the process is gone) or `Closed` (clean shutdown). A new publisher may take over a topic whose publisher is dead or closed (same geometry required, compare-and-swap on the pid): it bumps the generation, keeps the ring and continues the message sequence, and subscribers see `generation_changes`. A publisher killed in the middle of writing never committed `write_pos`, so its half-written message is invisible (SPSC) or rejected by the stamp check (Broadcast); a fork + `kill -9` test checks that 20 times at random moments.

**Names and cleanup.** Every name starts with `/rtnshm_`. On a clean close the publisher unlinks the name (only if it still refers to its own segment) and then gives up the topic, in that order, so it can never remove the name of a successor; a publisher that takes a topic over checks that the name is still there and otherwise creates a new one. Attached subscribers keep their mapping. After a crash, the next publisher takes the topic over, or `rtn_shm clean` unlinks topics whose publisher is dead or closed and that have no live subscriber (`rtn_shm ls` lists them with pid, state, generation and subscriber count). `clean` checks first and unlinks afterwards, so do not run it while a publisher is starting on a dead or closed topic. Endpoints of the same topic inside one process share one mapping (looked up by device and inode), which also keeps ThreadSanitizer able to see the threads' accesses at the same addresses.

## Recorder

`rtn_recorder` is a robot-side logger (run here on a laptop under WSL2): it subscribes to shared-memory topics and/or a UDP telemetry port and writes chunked, CRC-protected log files in this project's own format, **rtnlog** (`include/rtn/logfile.hpp`). It is not MCAP or rosbag; it borrows the general idea of self-describing chunks with an index.

```
FileHeader (64 B) | Chunk 0 | Chunk 1 | ... | Chunk N-1 | Footer | Trailer (32 B)
Chunk = ChunkHeader (48 B) | records ... | chunk index (one entry per topic in this chunk)
```

All integers are big-endian (the same `byte_order.hpp` helpers as the wire protocol); every CRC is the same CRC-32 as the frame format.

| Structure | Size | Fields |
|---|---:|---|
| File header | 64 B | magic `RTNLOG\0\1`, version, header size, file index (rotation counter), session id, created unix ns, created monotonic ns, chunk target, fsync policy, CRC-32 of bytes 0..59 |
| Chunk header | 48 B | magic `CHNK`, chunk index, records length, index length, record count, topic count, first/last receive time, CRC-32 of the body (records + index), CRC-32 of header bytes 0..43 |
| Record | 32 B + data | topic id, data length, receive time (recorder monotonic ns), source time (shm publish time or UDP `t_send`), source sequence number, data |
| Chunk index entry | 32 B + name | topic id, source kind (shm/udp), name length, record count, offset of the first record, first/last time, topic name |
| Footer (clean close only) | 40 B + entries | magic `FIDX`, chunk count, topic count, total records, time range, then per chunk {offset, size, records, time range} and per topic {id, kind, count, time range, name} |
| Trailer | 32 B | footer offset, footer length, footer CRC-32, magic `RTNLEND1` (last 8 bytes of the file) |

**Crash-safety design.**
- The file is append-only and every chunk goes out in one `writev`. Only the header and complete chunks are needed to read a file: the footer is an index for fast lookup, not a requirement.
- Every chunk is self-describing: its own index names each topic it contains, so recovery needs neither the footer nor any earlier chunk.
- A writer killed at any point leaves a valid prefix of complete chunks, at most one torn chunk at the end (its header length or body CRC does not check out: reported as truncation, never returned) and no footer. A corrupt chunk in the middle is skipped by its length if its header CRC is intact; if the header itself is damaged, the reader scans forward for the next `CHNK` magic whose header CRC verifies.
- The unit tests truncate a file at **every byte offset** and check that exactly the complete chunks come back, and flip bytes in chunk bodies and headers.
- What a crash can lose is what was still in memory: the chunk being filled (bounded by `--chunk-kb` and `--chunk-ms`, whichever comes first), plus any sealed chunks the writer had not written yet (normally none; `max_pending` in the summary shows the worst backlog). A process crash (`kill -9`) does not lose data that reached `write()`, because it is in the page cache; fsync is about power loss and kernel crashes.

**Threads and back-pressure.** Each source has a capture thread (shm `receive()` or UDP `recv()`) that appends to an in-memory chunk under a mutex; a writer thread seals full or aged chunks, computes the CRCs, writes, fsyncs and rotates, so a slow disk or a long `fdatasync` never blocks capture. At most `--max-pending` sealed chunks wait for the writer; beyond that, records are dropped and counted, or with `--backpressure` the capture thread waits (an SPSC publisher then sees a full ring; this is what the throughput benchmark uses).

**Rotation and fsync.** Files rotate by size (`--rotate-mb`) and/or time (`--rotate-s`), named `<prefix>_<session>_<index>.rtnlog`; `--max-files` keeps only the newest N. fsync policies: `none` (rely on kernel writeback), `close` (`fdatasync` when a file is closed, the default), `chunk` (`fdatasync` after every chunk), `interval` (at most every `--fsync-ms`). With any policy other than `none` the directory is fsynced after a new file is created, so the file's name survives a power cut too.

**Reader CLI.** `rtn_logtool info|topics|verify|export|seqcheck` lists topics, counts and time ranges (using the footer when present, scanning otherwise), verifies every CRC (exit 3 for a truncated file, 2 for corruption), exports one topic to CSV (UDP telemetry samples are decoded into x, y, yaw, ...), and checks sequence continuity and payload patterns.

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
scripts/bench_ipc.sh               # about 6 minutes per repetition (3 by default); results/ipc/
scripts/bench_recorder.sh          # about 6 minutes; results/recorder/

# shared memory: a publisher, a subscriber, and the topic table
build/tools/rtn_shm sub --topic demo --count 10000 &
build/tools/rtn_shm pub --topic demo --size 256 --rate 1000 --count 10000 --subs-timeout-ms 2000
build/tools/rtn_shm ls                     # pid, state (alive/stale/dead/closed), generation, subscribers
build/tools/rtn_shm clean                  # unlink topics whose publisher is dead or closed

# record shm topics and UDP telemetry, then inspect the log
build/tools/rtn_recorder --dir logs --shm demo --udp 47200 --rotate-mb 256 --fsync interval --duration 10
build/tools/rtn_logtool topics logs/*.rtnlog
build/tools/rtn_logtool verify logs/*.rtnlog          # exit 3 = truncated tail, 2 = corruption
build/tools/rtn_logtool export logs --topic udp:47200 --out telemetry.csv
build/tools/rtn_recorder_crashtest --iters 20 --dir /tmp/crash   # kill -9 the recorder 20 times
```

The ROS 2 benchmark is a separate CMake project so the library does not depend on ROS: `source /opt/ros/jazzy/setup.bash && cmake -S bench/ros2 -B build-ros2 && cmake --build build-ros2` (`bench_ipc.sh` does this itself and uses `ROS_DOMAIN_ID=73`). The SCHED_FIFO runs need `RLIMIT_RTPRIO`; the script raises it for its own shell with `sudo prlimit` and records whether `chrt -f` works.

The netem and demo scripts create namespaces `rtn-srv`/`rtn-cli`, veths `rtnv0`/`rtnv1` and the subnet 10.77.0.0/24 by default; `NETEM_PREFIX`, `NETEM_SUBNET`, `NETEM_PORT`, `NETEM_MCAST_PORT` and `NETEM_OUT` change them, so a second copy can run beside the first.

Every tool prints `--help`. Ctrl-C on the server performs the graceful shutdown (BYE, flush, drain).

## Tests

| Suite | What it covers |
|---|---|
| `tests/unit` (93 tests: 64 networking, 16 shm, 13 rtnlog/recorder) | frame layout and round trip at 0 B to 1 MiB; reassembly fed **one byte at a time**; many frames per read; rejection of bad magic, version, type, reserved bits, oversize length (before buffering) and CRC; CRC-32 check values and every single-bit flip; big-endian and float encoding, bounds-checked reader; sequence arithmetic and tracker across the **2^32 wrap**, reorder, duplicates, window sliding and a randomized ground-truth comparison; a **restarted or rebooted telemetry sender** (new session at once, loss summed per session, late and duplicated packets of the previous session ignored, a reboot found even when every packet arrives twice or neighbours are swapped); backoff schedule, cap, reset, jitter bounds and seeding; telemetry packet layout and corruption; percentile math |
| `tests/unit/test_frame_fuzz.cpp` | randomized framing: random payloads with random read splits always reassemble; a random bit flip anywhere is never delivered as a valid frame; random garbage never crashes or grows buffers without bound (fixed seeds; `RTN_FUZZ_ITERS` runs longer) |
| `tests/integration` (36 tests, real sockets on 127.0.0.1) | handshake, echo, command ack, heartbeats; 64 concurrent clients x 50 requests; idle-timeout of a silent client; handshake and sequence-gap enforcement; a 900 KiB echo through a 64 KiB send buffer (partial writes counted); graceful shutdown with BYE; **server restart with client auto-reconnect** (single client and 20 clients); backoff instead of spinning; heartbeat timeout against a hung server; **malformed input** (HTTP text, bad CRC, 512 MiB length claim, truncated frame, 100 connections of random abuse) without crashing and while still serving a good client; **backpressure** (server stops reading a non-reading client, other clients unaffected, nothing lost); a slow reader stays connected through long read pauses; a **half-closed client** still gets all 150 replies, and is closed normally when one reply passes the high watermark; a slow half-closed reader gets every reply, one that stops or reads too slowly is reset; every command sent before `stop()` is executed; broadcast overload drop; client-side queue limit (including frames on their way to the socket queue) and oversize-payload refusal; UDP stream on loopback; server-to-client telemetry subscription; multicast discovery; the `telemetry_server` binary **killed and started again** while the client stays up (pose and e-stop bit follow the new process), and the simulated robot stopping when its driver disconnects, but not when another operator has taken over |
| `tests/unit/test_shm.cpp` (16 tests) | name and geometry validation; SPSC round trips at many sizes including fragmented messages; a full ring reports `Full` and recovers; a message larger than the ring is `TooLarge`; one subscriber per SPSC topic; a restarted subscriber resumes without loss; a slow Broadcast subscriber is overrun and counts the loss; independent Broadcast subscribers with fragments; a late subscriber starts at the next message; timeouts in every wait mode; a futex sleeper is woken by publish; alive/stale/closed states; a second live publisher is refused and a closed one taken over; listing, stale-topic removal and unlink on close |
| `tests/unit/test_logfile.cpp` (13 tests) | file header CRC; rtnlog round trip with footer; **truncation at every byte offset** returns exactly the complete chunks and flags the tail; a corrupt chunk body is skipped and a corrupt chunk header resynchronises on the next valid `CHNK`; garbage after the last chunk is reported as truncation and a footer pointer whose offset + length wraps around is rejected; rotation by size (every file valid) and by time with `max_files`; missing log directories are created; fsync after every chunk; recorder threads keep per-topic order; age seals small chunks; back-pressure waits instead of dropping |
| `tests/integration` (50 tests: 36 networking, 14 shm/recorder) | the networking tests above, plus: **multi-threaded stress** of SPSC in all three wait modes and of Broadcast with several subscribers, every message checked for sequence and payload CRC (`RTN_STRESS_MSGS` runs longer); futex ping-pong that fails if any wake-up is lost; publisher and subscriber in **separate processes** (fork), including 20 `kill -9` of the publisher at random moments, a subscriber killed in its futex sleep, a publisher killed while it creates a topic, and 500 hand-overs from a closing publisher to the next one; recorder `kill -9` recovery against a real `rtn_recorder` process (`RTN_CRASH_ITERS`); UDP telemetry recorded end to end |

Logs of the last local runs: [`results/tests/`](results/tests/).


## Results

All numbers below are copied from files in [`results/`](results/), which the scripts regenerate, and were measured with the tools in this repository. The loopback, SCHED_OTHER IPC and recorder timings were taken with `CLOCK_MONOTONIC_RAW`, which is what the tools read. Timings labelled `CLOCK_MONOTONIC` are from earlier runs on a clock that time synchronisation speeds up or slows down. While the loopback runs were made, `CLOCK_MONOTONIC_RAW` advanced 6.5 to 7.0% more than `CLOCK_MONOTONIC` in this VM (`results/bench/clock.csv`); during the IPC runs it was 6.6 to 9.4% and during the recorder and crash runs 2.5 to 8.6% (`clock.csv` in `results/ipc/` and `results/recorder/`), so figures from the two clocks are not compared with each other. Loopback numbers are the **median of 3 runs** (5 s measured after a 1 s warm-up each); per-run rows are in the CSV files. Environment: WSL2 (kernel 6.18, Hyper-V VM) on an AMD Ryzen 5 8645HS laptop, 12 logical CPUs, GCC 13, Release build; server pinned to CPU 0, load generator to CPUs 1-11. The 1-minute load average was between 0.44 and 4.06 at the start and end of the benchmark sections, the benchmark itself included (`results/bench/machine_*.txt`, one file per section). Figures vary from run to run on this shared machine; the per-run rows show the spread. **Read [Limits](#limits-read-before-quoting-any-number) before quoting any of them.**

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

*Clock for the timings in this section: `CLOCK_MONOTONIC` (taken before the switch, see [Results](#results)).*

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

### Same-host IPC: shared memory vs TCP, UDP and ROS 2 ([`results/ipc/summary.md`](results/ipc/summary.md))

*Clock: `CLOCK_MONOTONIC_RAW` for the SCHED_OTHER tables, `CLOCK_MONOTONIC` for the SCHED_FIFO tables. The SCHED_FIFO tables come from an earlier session with a different load, so the two groups are not compared with each other.*

`scripts/bench_ipc.sh` runs `rtn_ipc_bench` (two forked processes) for every transport and size, three times; the tables are the **median of the 3 repetitions** (`results/ipc/ipc.csv` has every run, `summary.md` every percentile and the p99.9 spread; the SCHED_FIFO runs are in `results/ipc/fifo/`). Latency is the **round trip** A -> B -> A with one message in flight, 1 s warm-up then 3 s of samples (up to 2 million). Throughput is a one-way stream counted at the receiver, 0.5 s warm-up then 2 s. CRC is off on every path, so only the transport is compared.

In the SCHED_OTHER runs neither process is pinned. The laptop was otherwise idle (0% CPU busy just before and after each repetition) with a 1-minute load average between 0.22 and 1.85 (`results/ipc/machine_rep1.txt` to `machine_rep3.txt`). `RT_MODES=0 scripts/bench_ipc.sh` runs this group alone.

Round-trip latency p50 / p99 / p99.9 in microseconds, SCHED_OTHER, not pinned:

| Transport | 64 B | 1 KiB | 16 KiB | 64 KiB |
|---|---:|---:|---:|---:|
| shm SPSC, busy-poll | 0.21 / 0.33 / 8.56 | 0.34 / 0.52 / 7.43 | 3.77 / 6.85 / 41.3 | 12.6 / 28.9 / 103 |
| shm SPSC, futex wake | 50.6 / 87.2 / 402 | 50.3 / 84.4 / 387 | 53.2 / 95.1 / 320 | 57.6 / 106 / 463 |
| shm SPSC, futex, 16 x 4 KiB fragments |  |  |  | 61.1 / 106 / 479 |
| UDP loopback | 64.8 / 109 / 504 | 66.1 / 115 / 545 | 78.5 / 139 / 597 | n/a (exceeds one datagram) |
| TCP loopback | 74.9 / 129 / 565 | 75.6 / 129 / 481 | 80.7 / 139 / 642 | 105 / 249 / 864 |
| ROS 2 rclcpp, Fast DDS defaults | 219 / 431 / 1,488 | 226 / 478 / 1,496 | 236 / 471 / 1,390 | 264 / 564 / 1,596 |

![IPC latency](results/ipc/ipc_latency.png)

Throughput, messages/s (payload MB/s), SCHED_OTHER, not pinned:

| Transport | 64 B | 1 KiB | 16 KiB | 64 KiB |
|---|---:|---:|---:|---:|
| shm SPSC, busy-poll | 11.79 M (755) | 7.85 M (8,034) | 1.81 M (29,702) | 542.4 k (35,550) |
| shm SPSC, futex wake | 9.82 M (628) | 10.43 M (10,679) | 1.62 M (26,483) | 466.4 k (30,568) |
| shm SPSC, futex, 16 x 4 KiB fragments |  |  |  | 419.8 k (27,513) |
| UDP loopback | 152.3 k (10) | 153.5 k (157) | 77.6 k (1,271) | n/a |
| TCP loopback | 583.2 k (37) | 546.5 k (560) | 97.7 k (1,601) | 25.1 k (1,644) |
| ROS 2 rclcpp, Fast DDS defaults (received; % not delivered) | 41.4 k (3), 61.2% | 45.1 k (46), 63.1% | 33.9 k (555), 33.9% | 19.5 k (1,280), 11.9% |

![IPC throughput](results/ipc/ipc_throughput.png)

What these tables show:
- **At 64 B, busy-polling shared memory is more than two orders of magnitude faster than everything else**: a round trip in 0.21 us at the median against 51 us with a futex wake-up, 65 us for UDP, 75 us for TCP and 219 us for ROS 2. At 64 KiB copying dominates and the gap to the futex shrinks to 4.6 times (12.6 against 57.6 us). The cost of a busy-poll subscriber is a whole core spinning per waiting thread.
- **With a futex the wake-up is the latency.** The shm futex RTT (two wake-ups) is 50 to 53 us at every size up to 16 KiB, so it is mostly the cost of waking a sleeping thread in this VM, not of moving data; it beats UDP and TCP by 14 to 28 us at these sizes because no socket stack is involved, and it costs no CPU while idle. The futex is also cheap when nobody sleeps: the publisher only calls `FUTEX_WAKE` if a waiter announced itself, so futex-mode throughput is 1.6 to 10.4 million messages per second up to 16 KiB. At 1 KiB its median is above busy-polling (10.43 M against 7.85 M); the runs of the two modes overlap there.
- **Fragmenting 64 KiB into 16 x 4 KiB slots costs 3.5 us** of round trip (61.1 against 57.6 us) and 10% of throughput, so slot size can be chosen for memory use rather than for the largest message.
- **The shm throughput at 16 and 64 KiB (26 to 36 GB/s) is cache-resident.** The streaming ring (2 MiB of slots at these sizes) fits in the L3 cache and the receiver only copies each message once; it is not DRAM bandwidth and would not survive a receiver that does real work on the data.
- **ROS 2 with default settings loses 12 to 63% of a flood** (`QoS(10)` keep-last, reliable): 61% at 64 B, 63% at 1 KiB, 34% at 16 KiB and 12% at 64 KiB. The publisher outruns the executor and old samples are overwritten in the history, so the "received" rate is the subscriber's limit.
- **Not tested:** Fast DDS data-sharing and loaned messages. Both need a bounded (fixed-size) message type; `std_msgs/UInt8MultiArray` is unbounded, so they cannot apply, and a custom bounded message package was out of scope. The ROS 2 numbers are therefore default Fast DDS over its shared-memory transport with serialization, not its zero-copy path.

**SCHED_FIFO (`CLOCK_MONOTONIC`, earlier session).** Both processes at `SCHED_FIFO` priority 80 with `mlockall`, pinned to CPUs 4 and 6 (different physical cores). SCHED_FIFO works for this user inside WSL2 once `RLIMIT_RTPRIO` is raised (`chrt -f 80` check recorded in `results/ipc/fifo/machine_rep*.txt`; `sched_rt_runtime_us` is 950000/1000000), but the VM's virtual CPUs are themselves ordinary threads scheduled by Windows, so this is not real-time behaviour. Other work (PX4/Gazebo, a Zephyr simulation) ran on the laptop during these runs: 1-minute load average between 2.46 and 12.32.

Round-trip latency p50 / p99 / p99.9 in microseconds, SCHED_FIFO 80 + pinned:

| Transport | 64 B | 1 KiB | 16 KiB | 64 KiB |
|---|---:|---:|---:|---:|
| shm SPSC, busy-poll | 0.21 / 0.51 / 8.73 | 0.32 / 0.57 / 7.21 | 3.59 / 6.96 / 32.3 | 11.2 / 26.3 / 95.1 |
| shm SPSC, futex wake | 46.1 / 80.2 / 395 | 45.6 / 84.9 / 420 | 51.0 / 82.9 / 456 | 57.3 / 98.5 / 517 |
| shm SPSC, futex, 16 x 4 KiB fragments |  |  |  | 60.4 / 105 / 535 |
| UDP loopback | 60.1 / 112 / 578 | 64.2 / 114 / 567 | 75.9 / 136 / 674 | n/a |
| TCP loopback | 68.3 / 120 / 608 | 68.3 / 121 / 598 | 77.2 / 153 / 680 | 101 / 200 / 862 |
| ROS 2 rclcpp, Fast DDS defaults | 115 / 214 / 999 | 117 / 232 / 1,013 | 134 / 217 / 1,035 | 183 / 364 / 1,478 |

Throughput, messages/s (payload MB/s), SCHED_FIFO 80 + pinned:

| Transport | 64 B | 1 KiB | 16 KiB | 64 KiB |
|---|---:|---:|---:|---:|
| shm SPSC, busy-poll | 12.13 M (776) | 8.87 M (9,080) | 1.49 M (24,455) | 561.0 k (36,765) |
| shm SPSC, futex wake | 7.39 M (473) | 6.65 M (6,809) | 1.51 M (24,781) | 481.2 k (31,536) |
| shm SPSC, futex, 16 x 4 KiB fragments |  |  |  | 453.4 k (29,712) |
| UDP loopback | 139.0 k (9) | 131.6 k (135) | 86.1 k (1,411) | n/a |
| TCP loopback | 530.6 k (34) | 149.2 k (153) | 99.3 k (1,628) | 27.5 k (1,802) |
| ROS 2 rclcpp, Fast DDS defaults (received; % not delivered) | 53.2 k (3), 90.0% | 65.5 k (67), 87.8% | 168.9 k (2,767), 30.0% | 0 (see below) |

At 64 KiB, ROS 2 delivered **zero** messages in 2 s in all three repetitions. A follow-up check in the same session (`results/ipc/fifo/ros2_64k_fifo_check.txt`, one run each) delivered 25,050 msg/s pinned without FIFO, 21,207 msg/s with FIFO unpinned and 20,769 msg/s with neither: a FIFO publisher spinning on one pinned CPU starves Fast DDS's own threads, which inherit both the priority and the affinity. That is a real hazard of naive RT configuration, not a measurement of DDS.

### Recorder ([`results/recorder/summary.md`](results/recorder/summary.md))

*Clock for the timings in this section: `CLOCK_MONOTONIC_RAW`.*

`scripts/bench_recorder.sh`: `rtn_shm pub` floods an SPSC topic, `rtn_recorder` (futex wait, `--backpressure`, 1 MiB chunks, 64 MB rotation keeping 4 files) records it for 3 s, and `rtn_logtool verify` checks every output file. Medians of 3 repetitions (`recorder_throughput.csv` has every run); recorder CPU is user + system time of the recorder process over its wall time (100% = one core). The crash runs below followed directly; at their start no other process used more than 1.2% of a core, and the 1-minute load average was 2.11 then and 1.89 at their end (`results/recorder/machine.txt`). "ext4" is the WSL2 Linux filesystem, which lives inside a VHDX virtual-disk file on the laptop's NTFS SSD; "tmpfs" is `/dev/shm`.

| Target | Record size | Publish rate | fsync | msgs/s | payload MB/s (min..max) | recorder CPU | fsync avg / max | dropped |
|---|---:|---:|---|---:|---:|---:|---:|---:|
| ext4 | 64 B | max | none | 3,038,734 | 194.5 (194..200) | 135% | - | 0 |
| ext4 | 64 B | max | interval (100 ms) | 2,766,895 | 177.1 (174..184) | 119% | 69.5 / 294.4 ms | 0 |
| ext4 | 64 B | max | every chunk | 1,872,832 | 119.9 (120..120) | 72% | 3.5 / 45.7 ms | 0 |
| tmpfs | 64 B | max | none | 3,218,596 | 206.0 (200..211) | 144% | - | 0 |
| ext4 | 1 KiB | max | none | 263,163 | 269.5 (265..272) | 104% | - | 0 |
| ext4 | 1 KiB | max | interval (100 ms) | 275,917 | 282.5 (253..298) | 91% | 64.1 / 290.5 ms | 0 |
| ext4 | 1 KiB | max | every chunk | 163,994 | 167.9 (160..170) | 46% | 3.8 / 113.4 ms | 0 |
| tmpfs | 1 KiB | max | none | 268,387 | 274.8 (269..278) | 108% | - | 0 |
| ext4 | 16 KiB | max | none | 19,015 | 311.5 (311..313) | 91% | - | 0 |
| ext4 | 16 KiB | max | interval (100 ms) | 20,072 | 328.9 (300..337) | 78% | 52.1 / 138.5 ms | 0 |
| ext4 | 16 KiB | max | every chunk | 10,320 | 169.1 (159..180) | 44% | 3.8 / 311.2 ms | 0 |
| tmpfs | 16 KiB | max | none | 18,881 | 309.4 (302..319) | 91% | - | 0 |
| ext4 | 1 KiB | 10,000/s | interval (100 ms) | 9,986 | 10.2 | 11% | 14.3 / 18.1 ms | 0 |
| ext4 | 64 B | 100,000/s | interval (100 ms) | 99,863 | 6.4 | 26% | 12.8 / 13.3 ms | 0 |

![Recorder throughput](results/recorder/recorder_throughput.png)

Every output file of every run verified (all chunk CRCs, footer present and matching). Without fsync, tmpfs and ext4 are within 6% of each other at every record size, so the recorder, not the disk, is the limit at full rate: one capture thread copying into the chunk plus a writer thread computing two byte-wise CRC-32s per chunk, 0.9 to 1.4 cores in total (inferred from the CPU column and the tmpfs comparison, not profiled). A per-chunk `fdatasync` is what costs throughput (64 B: 194 -> 120 MB/s, 1 KiB: 269 -> 168 MB/s, 16 KiB: 312 -> 169 MB/s), because the writer waits for the virtual disk on every 1 MiB chunk. At realistic rates the cost is small: 10,000 records/s of 1 KiB takes 11% of one core.

### Recorder crash recovery: 100 seeded kills ([`results/recorder/summary.md`](results/recorder/summary.md))

*Clock for the timings in this section: `CLOCK_MONOTONIC_RAW`.*

`rtn_recorder_crashtest` starts a real `rtn_recorder` process (64 KiB chunks, 50 ms maximum chunk age, 2 MB rotation), publishes 200 B messages at 20,000 msg/s on a reliable SPSC topic, sends `SIGKILL` at a pseudo-random moment between 200 and 1,500 ms, then scans every file the recorder left. "Taken from the ring" is the publisher's sequence minus what was still unread in the ring, so the difference to "recovered" is exactly what died inside the recorder. One fixed seed (`--seed 7`) gives 50 kill times, and each is run under two fsync policies: 100 trials in all (`crash_fsync_none.csv`, `crash_fsync_chunk.csv`). Because both policies are killed at the same 50 times, the two files are nearly identical: they differ in one trial, where 9 messages were still unread in the ring when the recorder was killed.

| | fsync none | fsync every chunk |
|---|---:|---:|
| kills where every complete chunk was recovered, with no hole, no bad chunk and every payload byte correct | **50 / 50** | **50 / 50** |
| files scanned / of which closed cleanly by rotation | 123 / 73 | 123 / 73 |
| newest file ending in a torn chunk (reported as truncation) | 0 / 50 | 0 / 50 |
| messages recovered / taken from the ring | 853,245 / 860,251 | 853,245 / 860,260 |
| lost per kill, median / max | 148 / 281 messages (7.4 / 14.1 ms of data) | 148 / 281 messages (7.4 / 14.1 ms of data) |
| kills where the loss fit within one chunk (283 messages) | 50 / 50 | 50 / 50 |
| corrupt chunks / sequence gaps / payload mismatches | 0 / 0 / 0 | 0 / 0 / 0 |

![Crash loss](results/recorder/recorder_crash_loss.png)

The loss is always a tail: nothing before the last written chunk is ever missing. In all 100 trials it fit within the one chunk being filled: at most 281 messages, 14.1 ms of data. The general bound is the open chunk plus whatever sealed chunks are queued for the writer (at most `--max-pending`), for example while a slow `fdatasync` holds it up; none were lost that way here. No torn chunk appeared on disk in these runs because each chunk goes out in one `writev` of about 64 KiB to the page cache, and `SIGKILL` does not interrupt a write already in the kernel; the torn-tail path is covered by the unit tests, which cut a file at every byte offset. A process kill is not a power cut: data in the page cache survives a `kill -9`, so this experiment tests the format and the recovery code, not the fsync policy (see Limits).

### Tests and static analysis

`results/tests/ctest_default.txt`, `ctest_asan.txt` and `ctest_tsan.txt`: 143 of 143 tests (93 unit, 50 integration) pass in the default, AddressSanitizer + UndefinedBehaviorSanitizer, and ThreadSanitizer builds. `clang-tidy` (bugprone, performance and concurrency checks, warnings as errors), `cppcheck` and `clang-format --dry-run --Werror` are clean; CI runs all of them with GCC and Clang, plus 20 recorder kills (`rtn_recorder_crashtest --iters 20`) and a check that no `/dev/shm/rtnshm_*` name is left behind. `results/tests/tsan_shm_stress_long.txt` is a longer ThreadSanitizer run of the shm stress tests (2 million messages per test). The CI netem job runs a short 2-scenario version of the experiment on the GitHub runner; if the runner cannot create namespaces or load `sch_netem`, the script prints `SKIP: ...` and the job passes without numbers. The committed netem results come only from the local runs described above.


## Limits (read before quoting any number)

- **Loopback and veth inside WSL2 only.** The benchmarks use the loopback interface (64 KiB MTU, no NIC, no wire), and the netem runs use a veth pair between two network namespaces on one kernel. Both run in a WSL2 Hyper-V VM on a Windows laptop (AMD Ryzen 5 8645HS, 12 logical CPUs, 15 GiB), which is also used for other work (load averages are recorded in `results/bench/machine_*.txt` and `results/netem/conditions.txt`). VM scheduling and timer behaviour dominate the tail latencies. None of these numbers describe a physical network, Wi-Fi or a real robot.
- **One-way UDP delay** uses the sender's `CLOCK_MONOTONIC_RAW`, which is only comparable because both ends share one kernel. Across machines it would need synchronized clocks (PTP) or RTT-based measurement. Both ends must also read the same clock: the figure is wrong when the sender stamps `CLOCK_MONOTONIC`, as builds of this repository from before the switch and the `telemetryd` daemon of [embedded-linux-platform](https://github.com/polagoni-m/embedded-linux-platform) do. Loss, order and restart detection do not depend on it.
- **Not a production protocol.** No TLS, no authentication or authorization, no replay protection, IPv4 only, no protocol negotiation beyond a version byte. Anyone who can reach the port can send commands.
- **Single-threaded server.** Throughput is bounded by one core. At large messages the byte-wise table CRC-32, computed twice per echoed byte, is the largest per-byte cost (see the CRC table); this is inferred from the numbers, not profiled.
- **Telemetry has no congestion response** and a fixed rate; under sustained loss it keeps sending, which is fine on a LAN and unfriendly on a shared WAN.
- **Housekeeping is O(clients) per 10 ms tick** (idle and heartbeat checks scan every session). Fine for thousands of clients, not for 100k; a timer wheel would fix it.
- **Out of file descriptors** (`EMFILE` on accept) is only logged; with level-triggered epoll the listener stays readable and the loop busy-polls until an fd frees up. The usual fix is a reserved spare fd to accept-and-close.
- **WSL2 on a shared laptop is not a real-time system.** SCHED_FIFO and pinning are honoured by the Linux guest, but its virtual CPUs are scheduled by Windows alongside everything else on the laptop (simulation jobs ran during the SCHED_FIFO runs), so tails reach milliseconds: in the SCHED_OTHER runs the slowest round trip of a configuration is 0.7 to 5.0 ms (`max us` in `results/ipc/summary.md`, median of 3 repetitions). The IPC and recorder numbers are medians of 3 repetitions with the load recorded next to them, not a characterisation of an RTOS or of robot hardware.
- **IPC latency is a round trip**, not one-way, and the shm busy-poll figures assume a dedicated spinning core per subscriber. Shared-memory throughput at large sizes is measured with a cache-resident ring and a receiver that only copies.
- **The ROS 2 comparison uses default settings**: rclcpp, Fast DDS defaults, `QoS(10)`, `std_msgs/UInt8MultiArray`, single-threaded executor. Data-sharing / loaned messages (zero-copy) were not tested because they need a bounded message type; a tuned DDS configuration would be faster.
- **The recorder is not a production logger.** No compression, no schema or message-definition storage, no encryption, a single writer thread, byte-wise CRC-32 (the throughput limit), and a format of this project's own (not MCAP, not rosbag).
- **Crash tests are process crashes.** `kill -9` leaves the page cache intact, so the 100 kills test the file format and recovery, not durability across power loss. Durability depends on `fdatasync` reaching stable storage, and inside WSL2 ext4 sits in a VHDX file on NTFS, whose flush behaviour is Windows' and was not verified. The fsync latencies above are those of this virtual disk, not of an SSD on a robot computer.
- The open-loop load generator delays (never skips) sends when its window is full, and measures latency from the actual send time, so it partly hides queueing delay (coordinated omission). The `late sends` column counts sends that ran more than 1 ms behind schedule.

## Next steps

- **TLS** on the command channel (OpenSSL in non-blocking mode; `SSL_ERROR_WANT_READ/WRITE` changes the epoll interest logic) with mutual authentication between robot and operator.
- **QUIC** (for example via msquic or quiche): independent streams remove TCP head-of-line blocking, datagrams could carry telemetry on the same connection, and connection migration helps robots that roam between access points.
- **ROS 2 bridge**: an `rclcpp` node that forwards `/cmd_vel` as COMMAND frames and republishes telemetry as `nav_msgs/Odometry`, to compare against DDS over the same netem profiles.
- Shared memory: a bounded message type for a ROS 2 zero-copy (loaned message) comparison, an `eventfd` wake-up option for subscribers that also wait on sockets in an epoll loop, and an MPMC ring.
- Recorder: slicing-by-8 or hardware CRC, `O_DIRECT` / `io_uring` writes, compression per chunk, and power-loss testing on real hardware.
- Multi-threaded server with `SO_REUSEPORT` (one loop per core), slicing-by-8 or hardware-assisted CRC, `io_uring`, measurements on real NICs and Wi-Fi.

## Docs

- [Design notes](docs/DESIGN_NOTES.md): pipeline, key equations, design choices and where each result comes from.
- Extension branches: [`shm-logger`](https://github.com/polagoni-m/robot-telemetry-net/tree/shm-logger) (shared-memory transport and crash-tolerant data recorder), [`vlan-lab`](https://github.com/polagoni-m/robot-telemetry-net/tree/vlan-lab) (VLAN and software-switch lab with fault drills).

## License

MIT, see [LICENSE](LICENSE).
