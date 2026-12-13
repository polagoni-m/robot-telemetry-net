// Single-threaded epoll reactor with eventfd wake-up and timerfd timers.
//
// All callbacks run on the thread that calls run(). The only thread-safe
// entry points are post() and stop(); everything else must be called from the
// loop thread (or before the loop starts).
//
// Registrations are keyed by a never-reused 64-bit token stored in
// epoll_event.data, not by the fd number. If a callback closes fd 7 and a new
// connection is accepted as fd 7 in the same epoll_wait batch, stale events
// for the old token are dropped instead of being delivered to the new socket.
#pragma once

#include <sys/epoll.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "rtn/socket.hpp"

namespace rtn {

class EventLoop {
 public:
  using Token = std::uint64_t;
  using IoHandler = std::function<void(std::uint32_t events)>;

  EventLoop();
  ~EventLoop();
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  /// Watch fd for `events` (EPOLLIN, EPOLLOUT, ...). The fd stays owned by the caller.
  Token add(int fd, std::uint32_t events, IoHandler handler);
  void modify(Token token, std::uint32_t events);
  /// Stop watching. Safe to call from inside any handler, including its own.
  void remove(Token token);

  /// Periodic timer backed by a timerfd. Returns a token usable with remove().
  Token add_timer(std::chrono::nanoseconds period, std::function<void()> cb);

  /// Run until stop() is called.
  void run();
  /// One epoll_wait + dispatch. timeout_ms < 0 blocks. Returns false once stopped.
  bool run_once(int timeout_ms);

  /// Thread-safe: queue a function to run on the loop thread and wake it.
  void post(std::function<void()> fn);
  /// Thread-safe: make run() return after the current iteration.
  void stop();
  bool stopped() const { return stop_.load(std::memory_order_acquire); }

 private:
  struct Entry {
    int fd;
    IoHandler handler;
    Fd owned;  // timers own their timerfd
  };
  void wake();
  void drain_posted();

  Fd epfd_;
  Fd wakefd_;
  Token wake_token_ = 0;
  Token next_token_ = 1;
  std::unordered_map<Token, std::shared_ptr<Entry>> entries_;
  std::vector<epoll_event> events_;
  std::mutex mu_;
  std::vector<std::function<void()>> posted_;
  std::atomic<bool> stop_{false};
};

}  // namespace rtn
