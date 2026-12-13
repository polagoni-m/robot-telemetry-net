// Helpers for integration tests: a deliberately simple blocking "raw" client
// that lets tests send arbitrary (including malformed) bytes to a real server.
#pragma once

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

#include "rtn/frame.hpp"
#include "rtn/messages.hpp"
#include "rtn/socket.hpp"
#include "rtn/stats.hpp"
#include "rtn/tcp_client.hpp"
#include "rtn/tcp_server.hpp"

namespace rtn::test {

inline bool eventually(const std::function<bool()>& pred, int timeout_ms = 3000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

class RawClient {
 public:
  explicit RawClient(std::uint16_t port) : fd_(tcp_connect_blocking(resolve_ipv4("127.0.0.1", port), 2000)) {}

  int fd() const { return fd_.get(); }

  void send_bytes(const std::vector<std::uint8_t>& b) {
    std::size_t off = 0;
    while (off < b.size()) {
      const ssize_t n = ::send(fd_.get(), b.data() + off, b.size() - off, MSG_NOSIGNAL);
      if (n < 0) {
        if (errno == EAGAIN || errno == EINTR) {
          pollfd p{fd_.get(), POLLOUT, 0};
          ::poll(&p, 1, 100);
          continue;
        }
        return;  // peer closed; tests check the outcome separately
      }
      off += static_cast<std::size_t>(n);
    }
  }

  std::uint32_t send_frame(MsgType t, const std::vector<std::uint8_t>& payload) {
    const std::uint32_t seq = seq_++;
    send_bytes(encode_frame(t, seq, payload));
    return seq;
  }

  void hello(std::uint32_t id = 1, std::uint16_t udp_port = 0) {
    send_frame(MsgType::Hello, Hello{id, udp_port, "raw"}.encode());
  }

  /// Wait for the next frame. nullopt on timeout, EOF or decode error.
  std::optional<Frame> read_frame(int timeout_ms = 2000) {
    const std::uint64_t deadline =
        mono_ns() + static_cast<std::uint64_t>(timeout_ms) * std::uint64_t{1000000};
    Frame f;
    for (;;) {
      const DecodeStatus st = dec_.next(f);
      if (st == DecodeStatus::Frame) return f;
      if (st == DecodeStatus::Error) return std::nullopt;
      const std::uint64_t now = mono_ns();
      if (now >= deadline) return std::nullopt;
      pollfd p{fd_.get(), POLLIN, 0};
      if (::poll(&p, 1, static_cast<int>((deadline - now) / 1'000'000ULL) + 1) <= 0) continue;
      std::uint8_t buf[65536];
      const ssize_t n = ::recv(fd_.get(), buf, sizeof buf, 0);
      if (n == 0) {
        eof_ = true;
        return std::nullopt;
      }
      if (n < 0) {
        if (errno == EAGAIN || errno == EINTR) continue;
        eof_ = true;
        return std::nullopt;
      }
      dec_.feed(buf, static_cast<std::size_t>(n));
    }
  }

  /// Read frames until one of type t arrives (skipping heartbeats etc.).
  std::optional<Frame> read_until(MsgType t, int timeout_ms = 2000) {
    const std::uint64_t deadline =
        mono_ns() + static_cast<std::uint64_t>(timeout_ms) * std::uint64_t{1000000};
    while (mono_ns() < deadline) {
      auto f = read_frame(static_cast<int>((deadline - mono_ns()) / 1'000'000ULL) + 1);
      if (!f) return std::nullopt;
      if (f->type == t) return f;
    }
    return std::nullopt;
  }

  /// True if the server closes the connection within timeout_ms.
  bool wait_closed(int timeout_ms = 3000) {
    const std::uint64_t deadline =
        mono_ns() + static_cast<std::uint64_t>(timeout_ms) * std::uint64_t{1000000};
    while (!eof_ && mono_ns() < deadline) {
      read_frame(50);
    }
    return eof_;
  }

 private:
  Fd fd_;
  FrameDecoder dec_;
  std::uint32_t seq_ = 0;
  bool eof_ = false;
};

/// Server tuned for fast tests.
inline ServerConfig fast_server_config() {
  ServerConfig c;
  c.bind_addr = "127.0.0.1";
  c.port = 0;
  c.heartbeat_interval = std::chrono::milliseconds(100);
  c.idle_timeout = std::chrono::milliseconds(600);
  c.close_grace = std::chrono::milliseconds(300);
  c.tick = std::chrono::milliseconds(5);
  return c;
}

inline ClientConfig fast_client_config(std::uint16_t port) {
  ClientConfig c;
  c.host = "127.0.0.1";
  c.port = port;
  c.heartbeat_interval = std::chrono::milliseconds(100);
  c.idle_timeout = std::chrono::milliseconds(600);
  c.connect_timeout = std::chrono::milliseconds(500);
  c.tick = std::chrono::milliseconds(5);
  c.backoff.initial = std::chrono::milliseconds(20);
  c.backoff.max = std::chrono::milliseconds(200);
  return c;
}

// Accepts connections, answers each HELLO, then never reads or writes again
// (a hung peer: TCP stays up, the application is dead).
class MuteServer {
 public:
  MuteServer() : listen_(tcp_listen("127.0.0.1", 0)) {
    port_ = local_port(listen_.get());
    thread_ = std::thread([this] { run(); });
  }
  MuteServer(const MuteServer&) = delete;
  MuteServer& operator=(const MuteServer&) = delete;
  ~MuteServer() {
    stop_ = true;
    thread_.join();
  }
  std::uint16_t port() const { return port_; }
  int accepted() const { return accepted_.load(); }

 private:
  void run() {
    std::vector<Fd> conns;
    while (!stop_) {
      const int fd = ::accept4(listen_.get(), nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        continue;
      }
      ++accepted_;
      Fd c(fd);
      std::uint8_t buf[256];
      ::recv(fd, buf, sizeof buf, 0);  // the HELLO
      const auto ack = encode_frame(MsgType::HelloAck, 0, HelloAck{1, 100, 600, "mute"}.encode());
      ::send(fd, ack.data(), ack.size(), MSG_NOSIGNAL);
      conns.push_back(std::move(c));  // keep it open, never send again
    }
  }
  Fd listen_;
  std::uint16_t port_ = 0;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<int> accepted_{0};
};

}  // namespace rtn::test
