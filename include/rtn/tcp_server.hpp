// Command server: one thread, one epoll loop, many clients.
//
// Per-client lifecycle:
//   AwaitHello --HELLO--> Active --BYE / error / timeout / shutdown--> Closing
//   Closing (flush queued bytes) --> Draining (shutdown(SHUT_WR), read until
//   EOF so our close does not turn into an RST that discards data still in
//   flight to the peer) --> closed.
//
// Backpressure: replies are queued per client. When a client's queue reaches
// the high watermark the server stops reading from that client (drops EPOLLIN),
// which fills the kernel receive buffer and lets TCP flow control push back on
// the sender. Reading resumes below the low watermark. A queue that would pass
// the hard limit (only possible with server-originated broadcasts) drops the
// client instead of growing memory without bound.
#pragma once

#include <netinet/in.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "rtn/connection.hpp"
#include "rtn/event_loop.hpp"
#include "rtn/messages.hpp"

namespace rtn {

struct ServerConfig {
  std::string bind_addr = "0.0.0.0";
  std::uint16_t port = 0;  // 0 = ephemeral (tests)
  std::uint32_t server_id = 1;
  std::string name = "robot";
  std::chrono::milliseconds heartbeat_interval{500};
  std::chrono::milliseconds idle_timeout{2000};  // no bytes from a client for this long -> close
  std::chrono::milliseconds close_grace{1000};   // max time spent flushing/draining on close
  /// A half-closed client that is still reading its replies gets another
  /// close_grace each time it has taken this many bytes. Slower clients are
  /// dropped, so queued bytes / close_min_progress limits how long a close takes.
  std::size_t close_min_progress = 16U << 10;
  std::chrono::milliseconds tick{10};  // housekeeping timer period
  bool tcp_nodelay = true;
  int sndbuf = 0;  // SO_SNDBUF for accepted sockets; 0 = kernel default/autotuning
  int rcvbuf = 0;  // SO_RCVBUF for accepted sockets; 0 = kernel default/autotuning
  int backlog = 1024;
  std::size_t max_clients = 4096;
  ConnLimits limits{};
};

struct ServerStats {
  std::uint64_t accepted = 0, rejected = 0, closed = 0, active = 0;
  std::uint64_t protocol_errors = 0, sequence_errors = 0, handshake_failures = 0;
  std::uint64_t timeouts = 0, overload_drops = 0, read_pauses = 0, forced_closes = 0;
  std::uint64_t frames_in = 0, frames_out = 0, bytes_in = 0, bytes_out = 0, partial_writes = 0;
  std::uint64_t commands = 0, echoes = 0, heartbeats = 0;
};

class TcpServer {
 public:
  using SessionId = std::uint64_t;
  struct SessionInfo {
    SessionId id = 0;
    sockaddr_in peer{};
    Hello hello;
  };
  using CommandHandler = std::function<CommandStatus(const SessionInfo&, const Command&)>;
  using SessionHandler = std::function<void(const SessionInfo&, bool up)>;

  /// Binds and listens immediately (throws on failure) so port() is valid at once.
  explicit TcpServer(ServerConfig cfg);
  ~TcpServer();
  TcpServer(const TcpServer&) = delete;
  TcpServer& operator=(const TcpServer&) = delete;

  std::uint16_t port() const { return port_; }
  EventLoop& loop() { return loop_; }
  const ServerConfig& config() const { return cfg_; }

  /// Handlers run on the loop thread. Set them before start()/run().
  void set_command_handler(CommandHandler h) { on_command_ = std::move(h); }
  void set_session_handler(SessionHandler h) { on_session_ = std::move(h); }

  /// Run the loop on the calling thread until shutdown completes.
  void run();
  /// Run the loop on a background thread.
  void start();
  /// Thread-safe graceful shutdown: stop accepting, send BYE, flush, drain, exit.
  void shutdown();
  void join();

  /// Loop thread only: queue a frame to every active client. Returns how many
  /// clients accepted it; clients over the hard limit are dropped.
  std::size_t broadcast(MsgType type, const std::vector<std::uint8_t>& payload);

  /// Thread-safe snapshot.
  ServerStats stats() const;
  std::size_t active_sessions() const { return active_.load(std::memory_order_relaxed); }

 private:
  struct Session;
  enum class SessionState { AwaitHello, Active, Closing, Draining };

  void on_accept();
  void on_session_event(SessionId id, std::uint32_t events);
  bool process_frames(Session& s);  // false if the session was closed
  bool handle_frame(Session& s, const Frame& f);
  bool do_flush(Session& s);  // false if the session was closed
  void begin_close(Session& s);
  void send_error_and_close(Session& s, ErrorCode code, const std::string& text);
  bool queue_frame(Session& s, MsgType type, const std::vector<std::uint8_t>& payload);
  void close_session(SessionId id, bool forced);
  void update_interest(Session& s);
  void account(Session& s);
  void extend_close_deadline(Session& s, std::uint64_t now);
  void on_tick();
  void do_shutdown();
  std::vector<SessionId> session_ids() const;

  ServerConfig cfg_;
  EventLoop loop_;
  Fd listen_fd_;
  EventLoop::Token listen_token_ = 0;
  std::uint16_t port_ = 0;
  std::unordered_map<SessionId, std::unique_ptr<Session>> sessions_;
  SessionId next_id_ = 1;
  bool shutting_down_ = false;
  std::uint64_t shutdown_deadline_ns_ = 0;
  CommandHandler on_command_;
  SessionHandler on_session_;
  std::thread thread_;
  std::atomic<bool> shutdown_requested_{false};
  std::atomic<std::size_t> active_{0};

  struct AtomicStats;
  std::unique_ptr<AtomicStats> stats_;
};

}  // namespace rtn
