#include "rtn/event_loop.hpp"

#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cerrno>
#include <system_error>

namespace rtn {
namespace {
[[noreturn]] void throw_errno(const char* what) {
  throw std::system_error(errno, std::generic_category(), what);
}
}  // namespace

EventLoop::EventLoop() : epfd_(::epoll_create1(EPOLL_CLOEXEC)), events_(256) {
  if (!epfd_.valid()) throw_errno("epoll_create1");
  wakefd_.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
  if (!wakefd_.valid()) throw_errno("eventfd");
  wake_token_ = add(wakefd_.get(), EPOLLIN, [this](std::uint32_t) {
    std::uint64_t v = 0;
    while (::read(wakefd_.get(), &v, sizeof v) > 0) {
    }
    drain_posted();
  });
}

EventLoop::~EventLoop() = default;

EventLoop::Token EventLoop::add(int fd, std::uint32_t events, IoHandler handler) {
  const Token token = next_token_++;
  epoll_event ev{};
  ev.events = events;
  ev.data.u64 = token;
  if (::epoll_ctl(epfd_.get(), EPOLL_CTL_ADD, fd, &ev) < 0) throw_errno("epoll_ctl(ADD)");
  entries_.emplace(token, std::make_shared<Entry>(Entry{fd, std::move(handler), Fd{}}));
  return token;
}

void EventLoop::modify(Token token, std::uint32_t events) {
  auto it = entries_.find(token);
  if (it == entries_.end()) return;
  epoll_event ev{};
  ev.events = events;
  ev.data.u64 = token;
  if (::epoll_ctl(epfd_.get(), EPOLL_CTL_MOD, it->second->fd, &ev) < 0) throw_errno("epoll_ctl(MOD)");
}

void EventLoop::remove(Token token) {
  auto it = entries_.find(token);
  if (it == entries_.end()) return;
  // The fd may already be closed by the owner; EBADF/ENOENT are harmless here
  // because a closed fd is removed from every epoll set automatically.
  ::epoll_ctl(epfd_.get(), EPOLL_CTL_DEL, it->second->fd, nullptr);
  entries_.erase(it);
}

EventLoop::Token EventLoop::add_timer(std::chrono::nanoseconds period, std::function<void()> cb) {
  Fd tfd(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
  if (!tfd.valid()) throw_errno("timerfd_create");
  itimerspec spec{};
  const auto ns = period.count() > 0 ? period.count() : 1;
  spec.it_interval.tv_sec = static_cast<time_t>(ns / 1'000'000'000);
  spec.it_interval.tv_nsec = static_cast<long>(ns % 1'000'000'000);
  spec.it_value = spec.it_interval;
  if (::timerfd_settime(tfd.get(), 0, &spec, nullptr) < 0) throw_errno("timerfd_settime");
  const int raw = tfd.get();
  const Token token = add(raw, EPOLLIN, [raw, cb = std::move(cb)](std::uint32_t) {
    std::uint64_t expirations = 0;
    if (::read(raw, &expirations, sizeof expirations) > 0) cb();
  });
  entries_[token]->owned = std::move(tfd);
  return token;
}

void EventLoop::post(std::function<void()> fn) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    posted_.push_back(std::move(fn));
  }
  wake();
}

void EventLoop::stop() {
  stop_.store(true, std::memory_order_release);
  wake();
}

void EventLoop::wake() {
  const std::uint64_t one = 1;
  // EAGAIN means the counter is already non-zero, i.e. a wake-up is pending.
  [[maybe_unused]] const auto n = ::write(wakefd_.get(), &one, sizeof one);
}

void EventLoop::drain_posted() {
  std::vector<std::function<void()>> batch;
  {
    std::lock_guard<std::mutex> lk(mu_);
    batch.swap(posted_);
  }
  for (auto& fn : batch) fn();
}

bool EventLoop::run_once(int timeout_ms) {
  if (stopped()) return false;
  const int n = ::epoll_wait(epfd_.get(), events_.data(), static_cast<int>(events_.size()), timeout_ms);
  if (n < 0) {
    if (errno == EINTR) return true;
    throw_errno("epoll_wait");
  }
  for (int i = 0; i < n; ++i) {
    const Token token = events_[static_cast<std::size_t>(i)].data.u64;
    auto it = entries_.find(token);
    if (it == entries_.end()) continue;  // removed earlier in this batch
    // Hold a reference: the handler may remove (and so destroy) its own entry.
    std::shared_ptr<Entry> e = it->second;
    e->handler(events_[static_cast<std::size_t>(i)].events);
  }
  if (static_cast<std::size_t>(n) == events_.size()) events_.resize(events_.size() * 2);
  return !stopped();
}

void EventLoop::run() {
  while (run_once(-1)) {
  }
  drain_posted();
}

}  // namespace rtn
