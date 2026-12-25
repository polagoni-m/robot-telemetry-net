#include "rtn/tcp_server.hpp"

#include <arpa/inet.h>
#include <linux/sockios.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <system_error>

#include "rtn/stats.hpp"

namespace rtn {

// clang-format off
#define RTN_SERVER_STATS(X) \
  X(accepted) X(rejected) X(closed) X(protocol_errors) X(sequence_errors) \
  X(handshake_failures) X(timeouts) X(overload_drops) X(read_pauses) X(forced_closes) \
  X(frames_in) X(frames_out) X(bytes_in) X(bytes_out) X(partial_writes) X(commands) \
  X(echoes) X(heartbeats)
// clang-format on

struct TcpServer::AtomicStats {
#define RTN_DECL(name) std::atomic<std::uint64_t> name{0};
  RTN_SERVER_STATS(RTN_DECL)
#undef RTN_DECL
};

struct TcpServer::Session {
  Session(SessionId id, Fd fd, const ConnLimits& limits) : conn(std::move(fd), limits) { info.id = id; }
  SessionInfo info;
  Connection conn;
  EventLoop::Token token = 0;
  SessionState state = SessionState::AwaitHello;
  std::uint32_t interest = 0;
  bool read_paused = false;
  bool peer_eof = false;  // peer half-closed: answer what it sent, then close
  std::uint64_t last_rx_ns = 0;
  std::uint64_t last_hb_ns = 0;
  std::uint64_t close_deadline_ns = 0;
  std::uint64_t close_left = UINT64_MAX;  // bytes not yet taken by the peer when the deadline was last set
  ConnCounters reported{};                // counters already added to the global stats
  bool announced = false;                 // session handler was told the session is up
};

namespace {
std::uint64_t to_ns(std::chrono::milliseconds ms) {
  return static_cast<std::uint64_t>(ms.count()) * 1'000'000ULL;
}
}  // namespace

TcpServer::TcpServer(ServerConfig cfg) : cfg_(std::move(cfg)), stats_(std::make_unique<AtomicStats>()) {
  listen_fd_ = tcp_listen(cfg_.bind_addr, cfg_.port, cfg_.backlog);
  port_ = local_port(listen_fd_.get());
  listen_token_ = loop_.add(listen_fd_.get(), EPOLLIN, [this](std::uint32_t) { on_accept(); });
  loop_.add_timer(cfg_.tick, [this] { on_tick(); });
}

TcpServer::~TcpServer() {
  if (thread_.joinable()) {
    shutdown();
    thread_.join();
  }
}

void TcpServer::start() {
  thread_ = std::thread([this] { run(); });
}

void TcpServer::join() {
  if (thread_.joinable()) thread_.join();
}

void TcpServer::run() {
  loop_.run();
  // Anything still open after the loop exits is closed hard.
  for (SessionId id : session_ids()) close_session(id, true);
}

std::vector<TcpServer::SessionId> TcpServer::session_ids() const {
  // Snapshot of ids: callers may close (erase) sessions while iterating.
  std::vector<SessionId> ids;
  ids.reserve(sessions_.size());
  for (const auto& kv : sessions_) ids.push_back(kv.first);
  return ids;
}

void TcpServer::shutdown() {
  if (shutdown_requested_.exchange(true)) return;
  loop_.post([this] { do_shutdown(); });
}

void TcpServer::do_shutdown() {
  if (shutting_down_) return;
  shutting_down_ = true;
  shutdown_deadline_ns_ = mono_ns() + to_ns(cfg_.close_grace);
  if (listen_fd_.valid()) {
    loop_.remove(listen_token_);
    listen_fd_.reset();
  }
  for (SessionId id : session_ids()) {
    auto it = sessions_.find(id);
    if (it == sessions_.end()) continue;
    Session& s = *it->second;
    if (s.state == SessionState::AwaitHello || s.state == SessionState::Active) {
      if (!queue_frame(s, MsgType::Bye, {})) continue;
      begin_close(s);
      if (!do_flush(s)) continue;
      account(s);
      update_interest(s);
    }
  }
  if (sessions_.empty()) loop_.stop();
}

ServerStats TcpServer::stats() const {
  ServerStats out;
#define RTN_COPY(name) out.name = stats_->name.load(std::memory_order_relaxed);
  RTN_SERVER_STATS(RTN_COPY)
#undef RTN_COPY
  out.active = active_.load(std::memory_order_relaxed);
  return out;
}

void TcpServer::on_accept() {
  for (;;) {
    sockaddr_in peer{};
    socklen_t len = sizeof peer;
    const int fd =
        ::accept4(listen_fd_.get(), reinterpret_cast<sockaddr*>(&peer), &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      // EMFILE/ENFILE: out of descriptors. Leave the connection in the backlog;
      // the next tick or readiness event retries.
      std::fprintf(stderr, "accept4: %s\n", std::system_category().message(errno).c_str());
      return;
    }
    Fd owned(fd);
    if (shutting_down_ || sessions_.size() >= cfg_.max_clients) {
      stats_->rejected.fetch_add(1, std::memory_order_relaxed);
      continue;  // owned closes the socket
    }
    if (cfg_.tcp_nodelay) set_nodelay(fd, true);
    if (cfg_.sndbuf > 0 || cfg_.rcvbuf > 0) set_buffer_sizes(fd, cfg_.sndbuf, cfg_.rcvbuf);
    const SessionId id = next_id_++;
    auto s = std::make_unique<Session>(id, std::move(owned), cfg_.limits);
    s->info.peer = peer;
    s->last_rx_ns = s->last_hb_ns = mono_ns();
    s->interest = EPOLLIN | EPOLLRDHUP;
    s->token = loop_.add(fd, s->interest, [this, id](std::uint32_t ev) { on_session_event(id, ev); });
    sessions_.emplace(id, std::move(s));
    stats_->accepted.fetch_add(1, std::memory_order_relaxed);
    active_.fetch_add(1, std::memory_order_relaxed);
  }
}

void TcpServer::on_session_event(SessionId id, std::uint32_t events) {
  auto it = sessions_.find(id);
  if (it == sessions_.end()) return;
  Session& s = *it->second;

  if ((events & EPOLLERR) != 0U) {
    close_session(id, true);
    return;
  }
  if ((events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) != 0U) {
    const std::uint64_t before = s.conn.counters().bytes_in;
    const IoStatus st = s.conn.read_available();
    if (s.conn.counters().bytes_in != before) s.last_rx_ns = mono_ns();
    if (s.state == SessionState::Draining) {
      // We already sent everything and half-closed; just wait for the peer's FIN.
      if (st == IoStatus::Eof || st == IoStatus::Error) {
        close_session(id, false);
        return;
      }
    } else {
      if (st == IoStatus::Error) {
        // Reset or other socket error: nothing more can be delivered.
        close_session(id, false);
        return;
      }
      // EOF only means the peer will send nothing more (it may have half-closed
      // with shutdown(SHUT_WR) and still be reading). Answer every request it
      // already sent, flush the replies, then take the normal lingering-close
      // path; process_frames() starts it once no complete frame is left.
      if (st == IoStatus::Eof) s.peer_eof = true;
      if (!process_frames(s)) return;
    }
  }
  if ((events & EPOLLOUT) != 0U) {
    if (!do_flush(s)) return;
  }
  account(s);
  update_interest(s);
}

bool TcpServer::process_frames(Session& s) {
  const SessionId id = s.info.id;
  Frame f;
  while (!s.read_paused && (s.state == SessionState::AwaitHello || s.state == SessionState::Active)) {
    const DecodeStatus st = s.conn.next_frame(f);
    if (st == DecodeStatus::NeedMore) break;
    if (st == DecodeStatus::Error) {
      if (s.conn.sequence_error()) {
        stats_->sequence_errors.fetch_add(1, std::memory_order_relaxed);
        send_error_and_close(s, ErrorCode::SequenceError, "unexpected sequence number");
      } else {
        stats_->protocol_errors.fetch_add(1, std::memory_order_relaxed);
        send_error_and_close(s, ErrorCode::ProtocolError, to_string(s.conn.decode_error()));
      }
      break;
    }
    if (!handle_frame(s, f)) return false;
    if (!s.read_paused && s.conn.above_high_watermark()) {
      s.read_paused = true;
      stats_->read_pauses.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (s.peer_eof && !s.read_paused &&
      (s.state == SessionState::AwaitHello || s.state == SessionState::Active)) {
    // Every complete frame from the half-closed peer has been handled (a
    // trailing partial frame can never complete): flush, then close.
    begin_close(s);
  }
  // Optimistic write: most replies fit in the socket buffer, so send now
  // instead of waiting a loop iteration for EPOLLOUT.
  return sessions_.count(id) != 0 && do_flush(s);
}

bool TcpServer::handle_frame(Session& s, const Frame& f) {
  if (s.state == SessionState::AwaitHello) {
    Hello hello;
    if (f.type != MsgType::Hello || !hello.decode(f.payload)) {
      stats_->handshake_failures.fetch_add(1, std::memory_order_relaxed);
      send_error_and_close(s, ErrorCode::BadHandshake, "expected HELLO");
      return true;
    }
    s.info.hello = hello;
    s.state = SessionState::Active;
    HelloAck ack{cfg_.server_id, static_cast<std::uint32_t>(cfg_.heartbeat_interval.count()),
                 static_cast<std::uint32_t>(cfg_.idle_timeout.count()), cfg_.name};
    if (!queue_frame(s, MsgType::HelloAck, ack.encode())) return false;
    if (on_session_) {
      s.announced = true;
      on_session_(s.info, true);
    }
    return true;
  }
  switch (f.type) {
    case MsgType::Heartbeat:
      stats_->heartbeats.fetch_add(1, std::memory_order_relaxed);
      return queue_frame(s, MsgType::HeartbeatAck, f.payload);
    case MsgType::HeartbeatAck:
      return true;
    case MsgType::EchoRequest:
      stats_->echoes.fetch_add(1, std::memory_order_relaxed);
      return queue_frame(s, MsgType::EchoReply, f.payload);
    case MsgType::Command: {
      stats_->commands.fetch_add(1, std::memory_order_relaxed);
      Command cmd;
      CommandStatus status = CommandStatus::BadArguments;
      if (cmd.decode(f.payload)) status = on_command_ ? on_command_(s.info, cmd) : CommandStatus::Ok;
      return queue_frame(s, MsgType::CommandAck, CommandAck{f.seq, status}.encode());
    }
    case MsgType::Bye:
      begin_close(s);
      return sessions_.count(s.info.id) != 0;
    default:
      stats_->protocol_errors.fetch_add(1, std::memory_order_relaxed);
      send_error_and_close(s, ErrorCode::ProtocolError,
                           std::string("unexpected message type ") + to_string(f.type));
      return true;
  }
}

bool TcpServer::queue_frame(Session& s, MsgType type, const std::vector<std::uint8_t>& payload) {
  if (s.conn.send(type, payload)) return true;
  // Hard limit hit: the client is not reading. Drop it rather than buffer forever.
  stats_->overload_drops.fetch_add(1, std::memory_order_relaxed);
  close_session(s.info.id, true);
  return false;
}

void TcpServer::send_error_and_close(Session& s, ErrorCode code, const std::string& text) {
  s.conn.send(MsgType::Error, ErrorMsg{code, text}.encode());  // best effort
  begin_close(s);
}

void TcpServer::begin_close(Session& s) {
  if (s.state == SessionState::Closing || s.state == SessionState::Draining) return;
  s.state = SessionState::Closing;
  s.read_paused = false;
  s.close_deadline_ns = mono_ns() + to_ns(cfg_.close_grace);
}

bool TcpServer::do_flush(Session& s) {
  const SessionId id = s.info.id;
  const std::uint64_t sent_before = s.conn.counters().bytes_out;
  const IoStatus st = s.conn.flush();
  if (st == IoStatus::Error) {
    close_session(id, true);
    return false;
  }
  if (s.read_paused && s.conn.counters().bytes_out != sent_before) {
    // While paused we do not read, so the peer's heartbeats sit unread in the
    // kernel. The peer draining our replies is the liveness signal instead;
    // a peer that stops reading still times out.
    s.last_rx_ns = mono_ns();
  }
  if (s.read_paused && s.conn.below_low_watermark()) {
    s.read_paused = false;
    // Frames that arrived before the pause are still in the decoder, and a peer
    // that half-closed can be closed now that its last reply is on the way.
    if ((s.peer_eof || s.conn.has_buffered_input()) && !process_frames(s)) return false;
  }
  if (s.state == SessionState::Closing && !s.conn.wants_write()) {
    // Everything is sent: half-close and wait for the peer's FIN (lingering close).
    ::shutdown(s.conn.fd(), SHUT_WR);
    s.state = SessionState::Draining;
  }
  return true;
}

void TcpServer::update_interest(Session& s) {
  std::uint32_t want = 0;
  const bool reading = s.state == SessionState::Draining ||
                       ((s.state == SessionState::AwaitHello || s.state == SessionState::Active) &&
                        !s.read_paused && !s.peer_eof);
  if (reading) want |= EPOLLIN | EPOLLRDHUP;
  if (s.conn.wants_write()) want |= EPOLLOUT;
  if (want != s.interest) {
    loop_.modify(s.token, want);
    s.interest = want;
  }
}

void TcpServer::account(Session& s) {
  const ConnCounters& c = s.conn.counters();
  ConnCounters& r = s.reported;
  stats_->bytes_in.fetch_add(c.bytes_in - r.bytes_in, std::memory_order_relaxed);
  stats_->bytes_out.fetch_add(c.bytes_out - r.bytes_out, std::memory_order_relaxed);
  stats_->frames_in.fetch_add(c.frames_in - r.frames_in, std::memory_order_relaxed);
  stats_->frames_out.fetch_add(c.frames_out - r.frames_out, std::memory_order_relaxed);
  stats_->partial_writes.fetch_add(c.partial_writes - r.partial_writes, std::memory_order_relaxed);
  r = c;
}

void TcpServer::close_session(SessionId id, bool forced) {
  auto it = sessions_.find(id);
  if (it == sessions_.end()) return;
  Session& s = *it->second;
  account(s);
  loop_.remove(s.token);
  if (forced && s.conn.open()) {
    // Abortive close: a dropped peer gets an RST now, instead of the kernel
    // trying (possibly for minutes) to deliver whatever is still queued to it.
    set_linger_abort(s.conn.fd());
  }
  s.conn.close();
  if (forced) stats_->forced_closes.fetch_add(1, std::memory_order_relaxed);
  stats_->closed.fetch_add(1, std::memory_order_relaxed);
  active_.fetch_sub(1, std::memory_order_relaxed);
  SessionInfo info = s.info;
  const bool notify = s.announced && on_session_;
  // Erase before the callback so the handler sees a consistent session table.
  sessions_.erase(it);
  if (notify) on_session_(info, false);
  if (shutting_down_ && sessions_.empty()) loop_.stop();
}

void TcpServer::extend_close_deadline(Session& s, std::uint64_t now) {
  // Our own queue only shrinks when the kernel's send buffer has room for a
  // large piece, which can take a slow reader longer than the grace. The bytes
  // the peer has not acknowledged yet show its progress in between.
  int in_kernel = 0;
  if (::ioctl(s.conn.fd(), SIOCOUTQ, &in_kernel) != 0 || in_kernel < 0) in_kernel = 0;  // own queue only
  const std::uint64_t left = s.conn.queued_bytes() + static_cast<std::uint64_t>(in_kernel);
  if (left < s.close_left && s.close_left - left >= cfg_.close_min_progress) {
    s.close_left = left;
    s.close_deadline_ns = now + to_ns(cfg_.close_grace);
  }
}

void TcpServer::on_tick() {
  const std::uint64_t now = mono_ns();
  const std::uint64_t idle = to_ns(cfg_.idle_timeout);
  const std::uint64_t hb = to_ns(cfg_.heartbeat_interval);
  for (SessionId id : session_ids()) {
    auto it = sessions_.find(id);
    if (it == sessions_.end()) continue;
    Session& s = *it->second;
    if (s.state == SessionState::Closing || s.state == SessionState::Draining) {
      if (s.peer_eof && s.state == SessionState::Closing) extend_close_deadline(s, now);
      if (now >= s.close_deadline_ns) close_session(id, true);
      continue;
    }
    if (now - s.last_rx_ns >= idle) {
      stats_->timeouts.fetch_add(1, std::memory_order_relaxed);
      send_error_and_close(s, ErrorCode::Timeout, "idle timeout");
    } else if (s.state == SessionState::Active && now - s.last_hb_ns >= hb) {
      s.last_hb_ns = now;
      ByteWriter w;
      w.u64(now);
      if (!queue_frame(s, MsgType::Heartbeat, w.take())) continue;
    }
    if (sessions_.count(id) == 0) continue;
    if (!do_flush(s)) continue;
    account(s);
    update_interest(s);
  }
  if (shutting_down_ && now >= shutdown_deadline_ns_) {
    for (SessionId id : session_ids()) close_session(id, true);
    loop_.stop();
  }
}

std::size_t TcpServer::broadcast(MsgType type, const std::vector<std::uint8_t>& payload) {
  std::size_t n = 0;
  for (SessionId id : session_ids()) {
    auto it = sessions_.find(id);
    if (it == sessions_.end()) continue;
    Session& s = *it->second;
    if (s.state != SessionState::Active) continue;
    if (!queue_frame(s, type, payload)) continue;
    ++n;
    if (!do_flush(s)) continue;
    account(s);
    update_interest(s);
  }
  return n;
}

}  // namespace rtn
