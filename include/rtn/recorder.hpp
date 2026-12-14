// On-robot data recorder: capture threads (shared-memory topics, UDP telemetry)
// append records to an in-memory chunk; a writer thread seals full or aged
// chunks and writes them to rotating rtnlog files (rtn/logfile.hpp).
//
// Capture never touches the disk: a slow write or fsync delays only the
// writer thread. Memory is bounded: at most max_pending_chunks sealed chunks
// wait for the writer; beyond that new records are dropped and counted (never
// silently), or, with backpressure on, the capture thread waits for the writer
// (an Spsc shm publisher then sees a full ring; UDP senders see kernel drops). On a crash (kill -9) the
// records still in memory are lost: the open chunk (bounded by chunk_bytes and chunk_max_age) plus any sealed
// chunks the writer had not written yet (normally none; see the stats).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "rtn/logfile.hpp"
#include "rtn/shm.hpp"
#include "rtn/socket.hpp"

namespace rtn::logf {

struct RecorderConfig {
  WriterConfig writer;
  std::size_t chunk_bytes = 1U << 20;               // seal a chunk once its records reach this size
  std::uint64_t chunk_max_age_ns = 100'000'000ULL;  // ... or once its first record is this old
  std::size_t max_pending_chunks = 16;              // sealed chunks waiting for the writer
  bool backpressure = false;                        // full: wait for the writer instead of dropping
};

struct RecorderStats {
  std::uint64_t records = 0;  // accepted into a chunk
  std::uint64_t bytes_in = 0;
  std::uint64_t dropped = 0;  // refused: writer too far behind (or failed)
  std::uint64_t chunks_sealed = 0;
  std::uint64_t max_pending = 0;
  bool failed = false;
  std::string error;
  WriterStats writer;
};

class Recorder {
 public:
  explicit Recorder(RecorderConfig cfg, std::uint64_t session_id = 0);  // 0 = random
  ~Recorder();
  Recorder(const Recorder&) = delete;
  Recorder& operator=(const Recorder&) = delete;

  /// Register a topic; returns its id. Thread-safe.
  std::uint16_t add_topic(const std::string& name, SourceKind kind);
  /// Append one record. Thread-safe, never blocks on I/O.
  void record(std::uint16_t topic, std::uint64_t t_recv_ns, std::uint64_t t_pub_ns, std::uint64_t seq,
              const std::uint8_t* data, std::uint32_t len);

  void start();
  /// Seal the open chunk, write everything pending, write the footer, close.
  void stop();

  RecorderStats stats() const;
  std::vector<std::string> files() const;
  std::uint64_t session_id() const { return session_id_; }

 private:
  void writer_loop();
  void seal_locked();

  RecorderConfig cfg_;
  std::uint64_t session_id_;
  LogWriter writer_;  // used only by the writer thread (and by stop() after the join)

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::condition_variable space_cv_;
  std::unique_ptr<ChunkBuilder> cur_;
  std::uint64_t cur_opened_ns_ = 0;
  std::deque<std::unique_ptr<ChunkBuilder>> pending_;
  std::vector<std::unique_ptr<ChunkBuilder>> free_;
  std::vector<TopicDef> topics_;
  bool stopping_ = false;
  bool started_ = false;
  RecorderStats stats_;
  std::vector<std::string> files_;
  std::thread thread_;
};

/// Captures one shared-memory topic into a Recorder on its own thread.
class ShmCapture {
 public:
  ShmCapture(Recorder& rec, const std::string& topic, shm::WaitConfig wait = {}, int open_timeout_ms = 2000);
  ~ShmCapture();
  ShmCapture(const ShmCapture&) = delete;
  ShmCapture& operator=(const ShmCapture&) = delete;
  void start();
  void stop();
  shm::SubscriberStats stats() const;

 private:
  void run();
  Recorder& rec_;
  std::uint16_t id_;
  std::unique_ptr<shm::ShmSubscriber> sub_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  mutable std::mutex stats_mu_;
  shm::SubscriberStats stats_;
};

/// Captures UDP datagrams (rtn telemetry or anything else) on one port.
class UdpCapture {
 public:
  UdpCapture(Recorder& rec, const std::string& bind_addr, std::uint16_t port, int rcvbuf = 8 << 20);
  ~UdpCapture();
  UdpCapture(const UdpCapture&) = delete;
  UdpCapture& operator=(const UdpCapture&) = delete;
  void start();
  void stop();
  std::uint16_t port() const;
  std::uint64_t datagrams() const { return datagrams_.load(); }
  std::uint64_t non_telemetry() const { return non_telemetry_.load(); }

 private:
  void run();
  Recorder& rec_;
  Fd fd_;
  std::uint16_t id_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<std::uint64_t> datagrams_{0};
  std::atomic<std::uint64_t> non_telemetry_{0};
  std::thread thread_;
};

}  // namespace rtn::logf
