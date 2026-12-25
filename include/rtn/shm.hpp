// Shared-memory publish/subscribe between processes on one host.
//
// A topic is one POSIX shared-memory object, "/rtnshm_<topic>" (shm_open +
// mmap), holding a control block, a subscriber table and a ring of fixed-size
// slots. Two ring kinds:
//
//   Spsc       one publisher, one subscriber, reliable: the publisher waits
//              (or gives up after a timeout) when the ring is full. Lamport
//              queue: the publisher owns write_pos, the subscriber owns
//              read_pos, each on its own cache line; the slot contents are
//              handed over by a release store / acquire load of the position.
//   Broadcast  one publisher, up to max_subscribers subscribers, lossy: the
//              publisher never waits for anyone and overwrites the oldest
//              slot. Each slot is protected by a seqlock stamp; each
//              subscriber keeps its own read cursor and detects that it was
//              overrun (counted as lost messages, never delivered torn).
//
// A message larger than one slot is split over consecutive slots and committed
// with one store of write_pos, so a subscriber sees all of it or none of it
// (the "large-message mode"; slot_payload sets the fragment size).
//
// Waiting: a subscriber with nothing to read busy-polls, sleeps on a futex in
// the shared mapping, or spins briefly and then sleeps (WaitMode). The
// publisher only makes the futex_wake system call when a subscriber has
// announced that it is about to sleep, so busy-polling costs no syscalls.
//
// Crash handling: the control block holds the publisher's pid, a heartbeat
// timestamp (refreshed on every publish and by heartbeat()) and a generation
// counter. A subscriber can tell Alive / Stale (pid exists, no heartbeat) /
// Dead (pid gone) / Closed (clean shutdown). A new publisher can take over a
// topic whose publisher is dead; it bumps the generation and continues the
// message sequence. A publisher that dies mid-write never commits the
// message, so subscribers never see a half-written one.
#pragma once

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rtn::shm {

/// Every topic's shared-memory name starts with this prefix.
constexpr const char* kNamePrefix = "/rtnshm_";

enum class RingKind : std::uint32_t { Spsc = 1, Broadcast = 2 };
const char* to_string(RingKind k);

enum class WaitMode {
  BusyPoll,  // spin (with a CPU pause hint) until data arrives or the timeout expires
  Futex,     // check once, then sleep in futex_wait
  Hybrid,    // spin for spin_ns, then sleep in futex_wait
};
const char* to_string(WaitMode m);

struct WaitConfig {
  WaitMode mode = WaitMode::Hybrid;
  std::uint64_t spin_ns = 20'000;  // Hybrid only
};

struct TopicConfig {
  RingKind kind = RingKind::Spsc;
  std::uint32_t slot_count = 256;     // power of two, >= 2
  std::uint32_t slot_payload = 1024;  // bytes of message data per slot (rounded up to 64)
  std::uint32_t max_subscribers = 8;  // Broadcast; Spsc always has exactly 1
};

/// "/rtnshm_" + topic. Topic names may use [A-Za-z0-9_.-], 1..200 characters.
std::string shm_name(const std::string& topic);

enum class PublishResult {
  Ok,
  Full,      // Spsc: no space before the timeout (the subscriber is slow or gone)
  TooLarge,  // message needs more slots than the ring allows
};

struct PublisherStats {
  std::uint64_t published = 0;
  std::uint64_t bytes = 0;
  std::uint64_t full_waits = 0;  // Spsc publishes that had to wait for space
  std::uint64_t full_fails = 0;  // Spsc publishes that returned Full
  std::uint64_t wakes = 0;       // futex_wake system calls made
};

class Segment;  // the mapping; shared by all endpoints of one topic in a process

class ShmPublisher {
 public:
  /// Creates the topic, or takes over an existing one whose publisher is dead
  /// or closed (same geometry required). Throws std::runtime_error if the topic
  /// has a live publisher or a different geometry.
  ShmPublisher(const std::string& topic, const TopicConfig& cfg, WaitConfig wait = {});
  ~ShmPublisher();
  ShmPublisher(const ShmPublisher&) = delete;
  ShmPublisher& operator=(const ShmPublisher&) = delete;

  /// Copy one message into the ring and wake sleeping subscribers.
  /// timeout_ns (Spsc only, when the ring is full): -1 waits forever, 0 never waits.
  PublishResult publish(const void* data, std::size_t len, std::int64_t timeout_ns = -1);
  PublishResult publish(const std::vector<std::uint8_t>& m, std::int64_t timeout_ns = -1) {
    return publish(m.data(), m.size(), timeout_ns);
  }

  /// Refresh the liveness timestamp while there is nothing to publish.
  void heartbeat();

  /// Remove the name when this publisher closes (default true). Subscribers
  /// that are attached keep their mapping.
  void set_unlink_on_close(bool on) { unlink_on_close_ = on; }

  std::uint64_t generation() const;
  /// Spsc: slots written but not yet consumed by the subscriber (0 for Broadcast).
  std::uint64_t backlog() const;
  std::uint64_t next_seq() const { return next_seq_; }
  std::size_t max_message() const;
  RingKind kind() const;
  const std::string& name() const { return name_; }
  const PublisherStats& stats() const { return stats_; }

 private:
  /// Take over seg_ if its publisher is gone. False: the topic lost its name.
  bool take_over(RingKind kind, std::uint32_t slot_count, std::uint32_t payload, std::uint32_t max_subs);
  PublishResult publish_spsc(const std::uint8_t* p, std::size_t len, std::uint32_t frags,
                             std::int64_t timeout_ns);
  void publish_broadcast(const std::uint8_t* p, std::size_t len, std::uint32_t frags);
  void notify();

  std::string name_;
  std::shared_ptr<Segment> seg_;
  WaitConfig wait_;
  std::uint64_t pos_ = 0;          // next slot position to write (mirrors write_pos)
  std::uint64_t cached_read_ = 0;  // Spsc: last read_pos seen (avoids touching its cache line)
  std::uint64_t next_seq_ = 0;
  bool unlink_on_close_ = true;
  PublisherStats stats_;
};

enum class RecvStatus { Message, Timeout };

struct MessageInfo {
  std::uint64_t seq = 0;          // publisher's message sequence number (from 0)
  std::uint64_t t_pub_ns = 0;     // CLOCK_MONOTONIC_RAW at publish
  std::uint64_t lost_before = 0;  // messages skipped since the previous one (Broadcast overrun)
  std::uint64_t generation = 0;   // publisher generation current when it was read
};

enum class PublisherState {
  Alive,   // pid exists and the heartbeat is fresh
  Stale,   // pid exists but no heartbeat for longer than the threshold (hung)
  Dead,    // pid no longer exists (crashed or killed)
  Closed,  // publisher shut down cleanly
};
const char* to_string(PublisherState s);

struct SubscriberStats {
  std::uint64_t received = 0;
  std::uint64_t bytes = 0;
  std::uint64_t lost = 0;      // Broadcast: messages overwritten before they were read
  std::uint64_t overruns = 0;  // Broadcast: times the cursor had to jump forward
  std::uint64_t retries = 0;   // Broadcast: slot rewritten while it was being copied
  std::uint64_t sleeps = 0;    // futex_wait calls
  std::uint64_t generation_changes = 0;
};

class ShmSubscriber {
 public:
  /// Attach to an existing topic. Waits up to open_timeout_ms for it to appear.
  /// Throws std::runtime_error when it does not, when the layout is foreign, or
  /// when no subscriber slot is free (an Spsc topic takes one subscriber; slots
  /// of dead processes are reclaimed).
  /// An Spsc subscriber resumes at the topic's read position (a restarted
  /// subscriber misses nothing); a Broadcast subscriber starts with the next
  /// message published.
  explicit ShmSubscriber(const std::string& topic, WaitConfig wait = {}, int open_timeout_ms = 0);
  ~ShmSubscriber();
  ShmSubscriber(const ShmSubscriber&) = delete;
  ShmSubscriber& operator=(const ShmSubscriber&) = delete;

  /// Wait up to timeout_ns (-1 forever, 0 = poll) for the next message and
  /// copy it into `out` (resized; reuse it to avoid allocations).
  RecvStatus receive(std::vector<std::uint8_t>& out, MessageInfo& info, std::int64_t timeout_ns = -1);

  /// Liveness of the publisher; stale_after_ns is the heartbeat age limit.
  PublisherState publisher_state(std::uint64_t stale_after_ns = 1'000'000'000ULL) const;
  std::uint64_t generation() const;
  /// Slots published but not yet read by this subscriber.
  std::uint64_t backlog() const;
  RingKind kind() const;
  const SubscriberStats& stats() const { return stats_; }
  const std::string& name() const { return name_; }

 private:
  bool available() const;
  bool wait_for_data(std::uint64_t deadline_ns);
  bool try_read_spsc(std::vector<std::uint8_t>& out, MessageInfo& info);
  bool try_read_broadcast(std::vector<std::uint8_t>& out, MessageInfo& info);
  void finish(MessageInfo& info, std::uint64_t seq, std::uint64_t t_pub, std::size_t bytes);

  std::string name_;
  std::shared_ptr<Segment> seg_;
  WaitConfig wait_;
  std::uint32_t entry_ = 0;  // index in the subscriber table
  std::uint64_t pos_ = 0;    // next slot position to read
  std::uint64_t expected_seq_ = 0;
  bool have_seq_ = false;
  std::uint64_t last_gen_ = 0;
  SubscriberStats stats_;
};

/// One row of list_topics().
struct TopicInfo {
  std::string topic;  // without the prefix
  RingKind kind = RingKind::Spsc;
  std::uint32_t slot_count = 0, slot_payload = 0, max_subscribers = 0;
  std::uint64_t size_bytes = 0;
  pid_t publisher_pid = 0;
  PublisherState state = PublisherState::Closed;
  std::uint64_t generation = 0;
  std::uint64_t published = 0;  // next message sequence number
  std::uint32_t subscribers = 0;
  bool valid = false;  // false: not an rtn segment, or a different layout version
};

/// Scan /dev/shm for "rtnshm_*" objects.
std::vector<TopicInfo> list_topics();
/// Unlink one topic name. Returns false if it did not exist.
bool unlink_topic(const std::string& topic);
/// Unlink every rtn topic whose publisher is dead or closed and that has no
/// live subscriber (invalid segments too); returns the topics removed.
std::vector<std::string> remove_stale_topics();

}  // namespace rtn::shm
