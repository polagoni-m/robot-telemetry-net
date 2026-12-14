#include "rtn/recorder.hpp"

#include <poll.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <random>
#include <stdexcept>

#include "rtn/stats.hpp"
#include "rtn/telemetry.hpp"

namespace rtn::logf {

namespace {

std::uint64_t random_session() {
  std::random_device rd;
  const std::uint64_t r = (static_cast<std::uint64_t>(rd()) << 32) ^ rd() ^ mono_ns();
  return r == 0 ? 1 : r;
}

}  // namespace

Recorder::Recorder(RecorderConfig cfg, std::uint64_t session_id)
    : cfg_(std::move(cfg)),
      session_id_(session_id != 0 ? session_id : random_session()),
      writer_(cfg_.writer, session_id_) {
  if (cfg_.chunk_bytes == 0) cfg_.chunk_bytes = 1;
  if (cfg_.max_pending_chunks == 0) cfg_.max_pending_chunks = 1;
}

Recorder::~Recorder() {
  try {
    stop();
  } catch (...) {  // NOLINT(bugprone-empty-catch): destructors must not throw
  }
}

std::uint16_t Recorder::add_topic(const std::string& name, SourceKind kind) {
  std::lock_guard<std::mutex> lk(mu_);
  for (const TopicDef& t : topics_) {
    if (t.name == name && t.kind == kind) return t.id;
  }
  if (topics_.size() >= 0xFFFF) throw std::runtime_error("too many topics");
  TopicDef d;
  d.id = static_cast<std::uint16_t>(topics_.size() + 1);
  d.kind = kind;
  d.name = name;
  topics_.push_back(d);
  return d.id;
}

void Recorder::seal_locked() {
  pending_.push_back(std::move(cur_));
  ++stats_.chunks_sealed;
  stats_.max_pending = std::max<std::uint64_t>(stats_.max_pending, pending_.size());
  cv_.notify_one();
}

void Recorder::record(std::uint16_t topic, std::uint64_t t_recv_ns, std::uint64_t t_pub_ns, std::uint64_t seq,
                      const std::uint8_t* data, std::uint32_t len) {
  std::unique_lock<std::mutex> lk(mu_);
  if (stats_.failed || topic == 0 || topic > topics_.size()) {
    ++stats_.dropped;
    return;
  }
  if (cur_ && cur_->records_bytes() >= cfg_.chunk_bytes) {
    if (pending_.size() >= cfg_.max_pending_chunks && cfg_.backpressure && started_) {
      space_cv_.wait(
          lk, [this] { return pending_.size() < cfg_.max_pending_chunks || stats_.failed || stopping_; });
    }
    if (pending_.size() >= cfg_.max_pending_chunks || stats_.failed) {  // writer is behind: refuse, count
      ++stats_.dropped;
      return;
    }
    seal_locked();
  }
  if (!cur_) {
    if (!free_.empty()) {
      cur_ = std::move(free_.back());
      free_.pop_back();
    } else {
      cur_ = std::make_unique<ChunkBuilder>();
    }
  }
  if (cur_->empty()) cur_opened_ns_ = t_recv_ns;
  cur_->add(topics_[topic - 1], t_recv_ns, t_pub_ns, seq, data, len);
  ++stats_.records;
  stats_.bytes_in += len;
}

void Recorder::start() {
  std::lock_guard<std::mutex> lk(mu_);
  if (started_) return;
  started_ = true;
  thread_ = std::thread([this] { writer_loop(); });
}

void Recorder::writer_loop() {
  const auto tick = std::chrono::nanoseconds(
      std::clamp<std::uint64_t>(cfg_.chunk_max_age_ns / 4, std::uint64_t{1'000'000}, 10'000'000ULL));
  std::unique_lock<std::mutex> lk(mu_);
  for (;;) {
    cv_.wait_for(lk, tick, [this] { return stopping_ || !pending_.empty(); });
    const std::uint64_t now = mono_ns();
    const bool aged = cur_ && !cur_->empty() && now - cur_opened_ns_ >= cfg_.chunk_max_age_ns;
    if ((aged || stopping_) && cur_ && !cur_->empty()) seal_locked();
    while (!pending_.empty()) {
      std::unique_ptr<ChunkBuilder> c = std::move(pending_.front());
      pending_.pop_front();
      space_cv_.notify_all();
      lk.unlock();
      std::string err;
      try {
        writer_.write_chunk(*c);
      } catch (const std::exception& e) {
        err = e.what();
      }
      c->clear();
      lk.lock();
      free_.push_back(std::move(c));
      if (!err.empty()) {
        stats_.failed = true;
        stats_.error = err;
      }
    }
    lk.unlock();
    try {
      writer_.maybe_fsync(mono_ns());
    } catch (const std::exception& e) {
      lk.lock();
      stats_.failed = true;
      stats_.error = e.what();
      lk.unlock();
    }
    lk.lock();
    stats_.writer = writer_.stats();
    files_ = writer_.files();
    if (stopping_ && pending_.empty() && (!cur_ || cur_->empty())) break;
  }
  lk.unlock();
  std::string err;
  try {
    writer_.close();
  } catch (const std::exception& e) {
    err = e.what();
  }
  lk.lock();
  if (!err.empty()) {
    stats_.failed = true;
    stats_.error = err;
  }
  stats_.writer = writer_.stats();
  files_ = writer_.files();
}

void Recorder::stop() {
  bool run_inline = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stopping_) return;
    stopping_ = true;
    run_inline = !started_;  // never started: flush synchronously on this thread
    started_ = true;
    cv_.notify_one();
    space_cv_.notify_all();
  }
  if (run_inline) {
    writer_loop();
  } else if (thread_.joinable()) {
    thread_.join();
  }
}

RecorderStats Recorder::stats() const {
  std::lock_guard<std::mutex> lk(mu_);
  return stats_;
}

std::vector<std::string> Recorder::files() const {
  std::lock_guard<std::mutex> lk(mu_);
  return files_;
}

// --------------------------------------------------------------- ShmCapture

ShmCapture::ShmCapture(Recorder& rec, const std::string& topic, shm::WaitConfig wait, int open_timeout_ms)
    : rec_(rec),
      id_(rec.add_topic("shm:" + topic, SourceKind::Shm)),
      sub_(std::make_unique<shm::ShmSubscriber>(topic, wait, open_timeout_ms)) {}

ShmCapture::~ShmCapture() {
  stop();
}

void ShmCapture::start() {
  thread_ = std::thread([this] { run(); });
}

void ShmCapture::stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
}

shm::SubscriberStats ShmCapture::stats() const {
  std::lock_guard<std::mutex> lk(stats_mu_);
  return stats_;
}

void ShmCapture::run() {
  std::vector<std::uint8_t> buf;
  shm::MessageInfo info;
  std::uint64_t n = 0;
  while (!stop_.load(std::memory_order_relaxed)) {
    if (sub_->receive(buf, info, 50'000'000) != shm::RecvStatus::Message) continue;
    rec_.record(id_, mono_ns(), info.t_pub_ns, info.seq, buf.data(), static_cast<std::uint32_t>(buf.size()));
    if ((++n & 1023U) == 0) {
      std::lock_guard<std::mutex> lk(stats_mu_);
      stats_ = sub_->stats();
    }
  }
  // Drain what is already in the ring before exiting.
  while (sub_->receive(buf, info, 0) == shm::RecvStatus::Message) {
    rec_.record(id_, mono_ns(), info.t_pub_ns, info.seq, buf.data(), static_cast<std::uint32_t>(buf.size()));
  }
  std::lock_guard<std::mutex> lk(stats_mu_);
  stats_ = sub_->stats();
}

// --------------------------------------------------------------- UdpCapture

UdpCapture::UdpCapture(Recorder& rec, const std::string& bind_addr, std::uint16_t port, int rcvbuf)
    : rec_(rec), fd_(udp_bind(bind_addr, port)) {
  set_buffer_sizes(fd_.get(), 0, rcvbuf);
  id_ = rec_.add_topic("udp:" + std::to_string(local_port(fd_.get())), SourceKind::Udp);
}

UdpCapture::~UdpCapture() {
  stop();
}

std::uint16_t UdpCapture::port() const {
  return local_port(fd_.get());
}

void UdpCapture::start() {
  thread_ = std::thread([this] { run(); });
}

void UdpCapture::stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
}

void UdpCapture::run() {
  std::vector<std::uint8_t> buf(65536);
  while (!stop_.load(std::memory_order_relaxed)) {
    pollfd p{fd_.get(), POLLIN, 0};
    if (::poll(&p, 1, 50) <= 0) continue;
    for (;;) {
      const ssize_t n = ::recv(fd_.get(), buf.data(), buf.size(), MSG_DONTWAIT);
      if (n < 0) break;
      const std::uint64_t now = mono_ns();
      const auto len = static_cast<std::uint32_t>(n);
      std::uint64_t t_pub = 0, seq = 0;
      if (auto s = decode_telemetry(buf.data(), len)) {
        t_pub = s->t_send_ns;
        seq = s->seq;
      } else {
        non_telemetry_.fetch_add(1, std::memory_order_relaxed);
      }
      datagrams_.fetch_add(1, std::memory_order_relaxed);
      rec_.record(id_, now, t_pub, seq, buf.data(), len);
    }
  }
}

}  // namespace rtn::logf
