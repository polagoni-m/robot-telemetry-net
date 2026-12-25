#include "rtn/tcp_client.hpp"

#include <sys/socket.h>

#include <system_error>

#include "rtn/stats.hpp"

namespace rtn {

// clang-format off
#define RTN_CLIENT_STATS(X) \
  X(connect_attempts) X(connects) X(connect_failures) X(disconnects) X(timeouts) \
  X(protocol_errors) X(byes_received) X(errors_received) X(frames_in) X(frames_out) \
  X(send_rejected)
// clang-format on

struct TcpClient::AtomicStats {
#define RTN_DECL(name) std::atomic<std::uint64_t> name{0};
  RTN_CLIENT_STATS(RTN_DECL)
#undef RTN_DECL
  std::atomic<std::int64_t> last_backoff_ms{0};
};

namespace {
std::uint64_t to_ns(std::chrono::milliseconds ms) {
  return static_cast<std::uint64_t>(ms.count()) * 1'000'000ULL;
}
}  // namespace

const char* to_string(ClientState s) {
  switch (s) {
    case ClientState::Idle:
      return "idle";
    case ClientState::Connecting:
      return "connecting";
    case ClientState::Handshaking:
      return "handshaking";
    case ClientState::Connected:
      return "connected";
    case ClientState::Backoff:
      return "backoff";
    case ClientState::Closing:
      return "closing";
    case ClientState::Stopped:
      return "stopped";
  }
  return "?";
}

TcpClient::TcpClient(ClientConfig cfg)
    : cfg_(std::move(cfg)), backoff_(cfg_.backoff), stats_(std::make_unique<AtomicStats>()) {
  loop_.add_timer(cfg_.tick, [this] { on_tick(); });
}

TcpClient::~TcpClient() {
  stop();
}

void TcpClient::start() {
  if (thread_.joinable()) return;
  thread_ = std::thread([this] { loop_thread(); });
}

void TcpClient::loop_thread() {
  loop_.post([this] { connect_now(); });
  loop_.run();
  if (conn_) {
    loop_.remove(token_);
    conn_.reset();
  }
  set_state(ClientState::Stopped);
}

void TcpClient::stop() {
  if (!thread_.joinable()) return;
  loop_.post([this] {
    stopping_ = true;
    {
      std::lock_guard<std::mutex> lk(out_mu_);
      accepting_ = false;
    }
    if (state() == ClientState::Connected) {
      enqueue(MsgType::Bye, {}, true);
      pump_outbox();
      set_state(ClientState::Closing);
      deadline_ns_ = mono_ns() + 500'000'000ULL;
      flush_and_update();
      return;
    }
    loop_.stop();
  });
  thread_.join();
}

bool TcpClient::wait_for_state(ClientState s, std::chrono::milliseconds timeout) const {
  std::unique_lock<std::mutex> lk(state_mu_);
  return state_cv_.wait_for(lk, timeout, [&] { return state_.load() == s; });
}

ClientStats TcpClient::stats() const {
  ClientStats out;
#define RTN_COPY(name) out.name = stats_->name.load(std::memory_order_relaxed);
  RTN_CLIENT_STATS(RTN_COPY)
#undef RTN_COPY
  out.last_backoff_ms = stats_->last_backoff_ms.load(std::memory_order_relaxed);
  return out;
}

std::optional<HelloAck> TcpClient::server_info() const {
  std::lock_guard<std::mutex> lk(state_mu_);
  return server_info_;
}

void TcpClient::set_state(ClientState s) {
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    if (state_.load() == s) return;
    state_.store(s, std::memory_order_release);
  }
  state_cv_.notify_all();
  if (on_state_) on_state_(s);
}

std::optional<std::uint32_t> TcpClient::send(MsgType type, const std::vector<std::uint8_t>& payload) {
  return enqueue(type, payload, false);
}

std::optional<std::uint32_t> TcpClient::enqueue(MsgType type, const std::vector<std::uint8_t>& payload,
                                                bool internal) {
  bool post = false;
  std::uint32_t seq = 0;
  {
    std::lock_guard<std::mutex> lk(out_mu_);
    if (!internal && !accepting_) {
      stats_->send_rejected.fetch_add(1, std::memory_order_relaxed);
      return std::nullopt;
    }
    if (payload.size() > cfg_.limits.max_payload) {
      // The peer would reject the frame and close the connection; refuse it here.
      stats_->send_rejected.fetch_add(1, std::memory_order_relaxed);
      return std::nullopt;
    }
    const std::size_t total =
        outbox_.size() + socket_queued_.load(std::memory_order_relaxed) + kFrameHeaderSize + payload.size();
    if (total > cfg_.limits.send_hard_limit) {
      stats_->send_rejected.fetch_add(1, std::memory_order_relaxed);
      return std::nullopt;
    }
    seq = tx_seq_++;
    encode_frame_into(outbox_, type, seq, payload.data(), payload.size());
    ++outbox_frames_;
    if (!internal && !pump_posted_) {
      pump_posted_ = true;
      post = true;
    }
  }
  stats_->frames_out.fetch_add(1, std::memory_order_relaxed);
  if (post)
    loop_.post([this] {
      pump_outbox();
      flush_and_update();
    });
  return seq;
}

void TcpClient::pump_outbox() {
  std::vector<std::uint8_t> bytes;
  std::uint64_t frames = 0;
  {
    std::lock_guard<std::mutex> lk(out_mu_);
    pump_posted_ = false;
    bytes.swap(outbox_);
    frames = outbox_frames_;
    outbox_frames_ = 0;
    // Under the lock: otherwise send() could miss these bytes in both places.
    if (conn_) socket_queued_.store(conn_->queued_bytes() + bytes.size(), std::memory_order_relaxed);
  }
  if (!conn_ || bytes.empty()) return;
  if (cfg_.on_outbox_moved) cfg_.on_outbox_moved();
  // Cannot exceed the hard limit: enqueue() already checked outbox + socket queue.
  conn_->enqueue_raw(std::move(bytes), frames);
}

void TcpClient::connect_now() {
  if (stopping_) return;
  stats_->connect_attempts.fetch_add(1, std::memory_order_relaxed);
  set_state(ClientState::Connecting);
  try {
    const sockaddr_in addr = resolve_ipv4(cfg_.host, cfg_.port);
    bool in_progress = false;
    Fd fd = tcp_connect_nonblocking(addr, &in_progress);
    const int raw = fd.get();
    conn_ = std::make_unique<Connection>(std::move(fd), cfg_.limits);
    token_ = loop_.add(raw, EPOLLOUT, [this](std::uint32_t ev) { on_event(ev); });
    deadline_ns_ = mono_ns() + to_ns(cfg_.connect_timeout);
  } catch (const std::exception&) {
    stats_->connect_failures.fetch_add(1, std::memory_order_relaxed);
    disconnect("connect failed");
  }
}

void TcpClient::on_connected() {
  if (cfg_.tcp_nodelay) set_nodelay(conn_->fd(), true);
  {
    std::lock_guard<std::mutex> lk(out_mu_);
    outbox_.clear();
    outbox_frames_ = 0;
    tx_seq_ = 0;  // sequence numbers are per connection
  }
  socket_queued_.store(0, std::memory_order_relaxed);
  set_state(ClientState::Handshaking);
  last_rx_ns_ = last_hb_ns_ = mono_ns();
  deadline_ns_ = 0;
  Hello hello{cfg_.client_id, cfg_.udp_port, cfg_.name};
  enqueue(MsgType::Hello, hello.encode(), true);
  pump_outbox();
  flush_and_update();
}

void TcpClient::on_event(std::uint32_t events) {
  if (!conn_) return;
  if (state() == ClientState::Connecting) {
    const int err = take_socket_error(conn_->fd());
    if (err != 0 || (events & (EPOLLERR | EPOLLHUP)) != 0U) {
      stats_->connect_failures.fetch_add(1, std::memory_order_relaxed);
      disconnect("connect refused");
      return;
    }
    on_connected();
    return;
  }
  if ((events & EPOLLERR) != 0U) {
    disconnect("socket error");
    return;
  }
  if ((events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP)) != 0U) {
    const std::uint64_t before = conn_->counters().bytes_in;
    const IoStatus st = conn_->read_available();
    if (conn_->counters().bytes_in != before) last_rx_ns_ = mono_ns();
    process_frames();
    if (!conn_) return;
    if (st == IoStatus::Eof || st == IoStatus::Error) {
      disconnect(st == IoStatus::Eof ? "server closed" : "read error");
      return;
    }
  }
  flush_and_update();
}

void TcpClient::process_frames() {
  Frame f;
  while (conn_) {
    const DecodeStatus st = conn_->next_frame(f);
    if (st == DecodeStatus::NeedMore) return;
    if (st == DecodeStatus::Error) {
      stats_->protocol_errors.fetch_add(1, std::memory_order_relaxed);
      disconnect("protocol error");
      return;
    }
    stats_->frames_in.fetch_add(1, std::memory_order_relaxed);
    const ClientState s = state();
    if (s == ClientState::Handshaking) {
      HelloAck ack;
      if (f.type != MsgType::HelloAck || !ack.decode(f.payload)) {
        stats_->protocol_errors.fetch_add(1, std::memory_order_relaxed);
        disconnect("bad handshake");
        return;
      }
      {
        std::lock_guard<std::mutex> lk(state_mu_);
        server_info_ = ack;
      }
      {
        std::lock_guard<std::mutex> lk(out_mu_);
        accepting_ = !stopping_;
      }
      backoff_.reset();
      stats_->connects.fetch_add(1, std::memory_order_relaxed);
      set_state(ClientState::Connected);
      continue;
    }
    switch (f.type) {
      case MsgType::Heartbeat:
        if (s == ClientState::Closing) break;  // BYE was our last frame
        enqueue(MsgType::HeartbeatAck, f.payload, true);
        pump_outbox();
        break;
      case MsgType::Bye:
        stats_->byes_received.fetch_add(1, std::memory_order_relaxed);
        disconnect("server said bye");
        return;
      case MsgType::Error:
        stats_->errors_received.fetch_add(1, std::memory_order_relaxed);
        if (on_frame_) on_frame_(f);
        disconnect("server error");
        return;
      default:
        if (on_frame_) on_frame_(f);
        break;
    }
  }
}

void TcpClient::flush_and_update() {
  if (!conn_) return;
  if (conn_->flush() == IoStatus::Error) {
    disconnect("write error");
    return;
  }
  socket_queued_.store(conn_->queued_bytes(), std::memory_order_relaxed);
  if (state() == ClientState::Closing && !conn_->wants_write() && !fin_sent_) {
    // Half-close, then keep reading until the server closes (lingering close).
    // Closing the socket now would answer acks that are unread or still on the
    // way with an RST, and the server could lose our last commands.
    ::shutdown(conn_->fd(), SHUT_WR);
    fin_sent_ = true;
  }
  std::uint32_t want = EPOLLIN | EPOLLRDHUP;
  if (conn_->wants_write()) want |= EPOLLOUT;
  loop_.modify(token_, want);
}

void TcpClient::disconnect(const char* /*why*/) {
  const bool was_up = conn_ != nullptr && state() != ClientState::Connecting;
  if (conn_) {
    loop_.remove(token_);
    conn_.reset();
  }
  {
    std::lock_guard<std::mutex> lk(out_mu_);
    accepting_ = false;
    outbox_.clear();
    outbox_frames_ = 0;
  }
  socket_queued_.store(0, std::memory_order_relaxed);
  if (was_up && !fin_sent_) stats_->disconnects.fetch_add(1, std::memory_order_relaxed);
  if (stopping_) {
    loop_.stop();
    return;
  }
  if (!cfg_.auto_reconnect) {
    set_state(ClientState::Idle);
    return;
  }
  const auto delay = backoff_.next();
  stats_->last_backoff_ms.store(delay.count(), std::memory_order_relaxed);
  deadline_ns_ = mono_ns() + to_ns(delay);
  set_state(ClientState::Backoff);
}

void TcpClient::on_tick() {
  const std::uint64_t now = mono_ns();
  switch (state()) {
    case ClientState::Connecting:
      if (now >= deadline_ns_) {
        stats_->connect_failures.fetch_add(1, std::memory_order_relaxed);
        disconnect("connect timeout");
      }
      break;
    case ClientState::Handshaking:
    case ClientState::Connected:
      if (now - last_rx_ns_ >= to_ns(cfg_.idle_timeout)) {
        stats_->timeouts.fetch_add(1, std::memory_order_relaxed);
        disconnect("server timeout");
        break;
      }
      if (state() == ClientState::Connected && now - last_hb_ns_ >= to_ns(cfg_.heartbeat_interval)) {
        last_hb_ns_ = now;
        ByteWriter w;
        w.u64(now);
        enqueue(MsgType::Heartbeat, w.take(), true);
        pump_outbox();
        flush_and_update();
      }
      break;
    case ClientState::Backoff:
      if (now >= deadline_ns_) connect_now();
      break;
    case ClientState::Closing:
      if (now >= deadline_ns_) loop_.stop();
      break;
    default:
      break;
  }
}

}  // namespace rtn
