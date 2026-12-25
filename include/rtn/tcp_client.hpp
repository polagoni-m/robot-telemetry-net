// Command-channel client with heartbeats and automatic reconnect.
//
// The client owns one event-loop thread. send() is thread-safe: it assigns the
// sequence number and appends the encoded frame to an outbox under a mutex, so
// frames from user threads and from the loop (heartbeats) get one consistent
// order; the loop thread moves the outbox into the socket's send queue.
//
// State machine:
//   Connecting --connected--> Handshaking --HELLO_ACK--> Connected
//   any failure / timeout / BYE / ERROR --> Backoff --delay--> Connecting
//   stop() --> Stopped
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "rtn/backoff.hpp"
#include "rtn/connection.hpp"
#include "rtn/event_loop.hpp"
#include "rtn/messages.hpp"

namespace rtn {

struct ClientConfig {
  std::string host = "127.0.0.1";
  std::uint16_t port = 0;
  std::uint32_t client_id = 1;
  std::string name = "operator";
  std::uint16_t udp_port = 0;  // where the server should stream telemetry (0 = none)
  std::chrono::milliseconds heartbeat_interval{500};
  std::chrono::milliseconds idle_timeout{2000};  // nothing from the server -> reconnect
  std::chrono::milliseconds connect_timeout{1000};
  std::chrono::milliseconds tick{10};
  BackoffConfig backoff{};
  ConnLimits limits{};
  bool tcp_nodelay = true;
  bool auto_reconnect = true;
  /// For tests: called on the loop thread after frames were taken from the
  /// outbox and before they are in the socket's send queue.
  std::function<void()> on_outbox_moved;
};

enum class ClientState { Idle, Connecting, Handshaking, Connected, Backoff, Closing, Stopped };
const char* to_string(ClientState s);

struct ClientStats {
  std::uint64_t connect_attempts = 0, connects = 0, connect_failures = 0, disconnects = 0;
  std::uint64_t timeouts = 0, protocol_errors = 0, byes_received = 0, errors_received = 0;
  std::uint64_t frames_in = 0, frames_out = 0, send_rejected = 0;
  std::int64_t last_backoff_ms = 0;
};

class TcpClient {
 public:
  using FrameHandler = std::function<void(const Frame&)>;
  using StateHandler = std::function<void(ClientState)>;

  explicit TcpClient(ClientConfig cfg);
  ~TcpClient();
  TcpClient(const TcpClient&) = delete;
  TcpClient& operator=(const TcpClient&) = delete;

  /// Handlers run on the client's loop thread. Set before start().
  void set_frame_handler(FrameHandler h) { on_frame_ = std::move(h); }
  void set_state_handler(StateHandler h) { on_state_ = std::move(h); }

  void start();
  /// Graceful: send BYE, flush, half-close, read until the server closes too
  /// (at most 500 ms in total), then join the thread. Not from
  /// a handler: handlers run on the thread that is joined.
  void stop();

  /// Thread-safe. Returns the frame's sequence number, or nullopt when not
  /// connected, when the payload exceeds limits.max_payload, or when the
  /// outbox + socket queue would exceed the hard limit.
  std::optional<std::uint32_t> send(MsgType type, const std::vector<std::uint8_t>& payload);
  std::optional<std::uint32_t> send_command(const Command& c) { return send(MsgType::Command, c.encode()); }

  ClientState state() const { return state_.load(std::memory_order_acquire); }
  bool wait_for_state(ClientState s, std::chrono::milliseconds timeout) const;
  ClientStats stats() const;
  std::optional<HelloAck> server_info() const;

 private:
  void loop_thread();
  void connect_now();
  void on_event(std::uint32_t events);
  void on_connected();
  void process_frames();
  void disconnect(const char* why);
  void on_tick();
  void pump_outbox();
  void flush_and_update();
  void set_state(ClientState s);
  std::optional<std::uint32_t> enqueue(MsgType type, const std::vector<std::uint8_t>& payload, bool internal);

  ClientConfig cfg_;
  EventLoop loop_;
  std::thread thread_;
  Backoff backoff_;
  std::unique_ptr<Connection> conn_;
  EventLoop::Token token_ = 0;
  std::uint64_t deadline_ns_ = 0;  // connect timeout or reconnect time
  std::uint64_t last_rx_ns_ = 0;
  std::uint64_t last_hb_ns_ = 0;
  bool stopping_ = false;
  bool fin_sent_ = false;  // Closing: everything is sent, waiting for the server's FIN

  // Outbox shared with user threads.
  mutable std::mutex out_mu_;
  std::vector<std::uint8_t> outbox_;
  std::uint64_t outbox_frames_ = 0;
  std::uint32_t tx_seq_ = 0;
  bool accepting_ = false;
  bool pump_posted_ = false;
  std::atomic<std::size_t> socket_queued_{0};

  std::atomic<ClientState> state_{ClientState::Idle};
  mutable std::mutex state_mu_;
  mutable std::condition_variable state_cv_;
  std::optional<HelloAck> server_info_;  // guarded by state_mu_

  FrameHandler on_frame_;
  StateHandler on_state_;

  struct AtomicStats;
  std::unique_ptr<AtomicStats> stats_;
};

}  // namespace rtn
