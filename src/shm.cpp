// Shared-memory pub/sub: layout, ring algorithms, futex wake-ups, liveness.
// See include/rtn/shm.hpp for the design summary.
//
// Memory-ordering summary (all shared fields are lock-free std::atomic, so the
// same code is correct between threads and between processes):
//   Spsc      publisher: write slot(s) with plain stores, then
//                        write_pos.store(release+) -> subscriber: write_pos.load(acquire), read slot(s)
//             subscriber: read_pos.store(release+) -> publisher: read_pos.load(acquire), reuse slot(s)
//   Broadcast per slot seqlock: stamp = 2*pos+1 (relaxed), then header and data
//             words with release stores, then stamp = 2*pos+2 (release).
//             Reader: stamp.load(acquire), header and data with acquire loads,
//             then stamp.load again; a changed stamp means the copy may be
//             torn and is discarded. Every racing access is atomic, so there
//             is no data race (and nothing for TSan to report); on x86 the
//             release stores and acquire loads are plain MOVs.
//   Wake-up   publisher: write_pos.store(seq_cst); if waiting.exchange(0) != 0
//                        then futex word += 1 and FUTEX_WAKE (all).
//             subscriber: v = futex word; waiting = 1; re-check write_pos;
//                        FUTEX_WAIT(word, v) only if empty (all seq_cst).
//             In the single total order of seq_cst operations the subscriber
//             sets the flag either before the publisher's exchange, then v is
//             older than the increment and FUTEX_WAIT returns or is woken, or
//             after it, then the re-check sees the new write_pos. No lost
//             wake-ups. The waker clears the flag, so a subscriber that was
//             killed in its sleep costs one extra system call, not one per
//             message. A subscriber that times out leaves the flag set: also
//             one extra call.
#include "rtn/shm.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "rtn/socket.hpp"
#include "rtn/stats.hpp"

namespace rtn::shm {

namespace {

constexpr std::uint32_t kMagic = 0x52534D31;  // "RSM1"
constexpr std::uint32_t kLayoutVersion = 2;   // 2: waiting flags instead of waiter counts
constexpr std::size_t kLine = 64;
constexpr std::uint64_t kMaxSleepNs = 100'000'000;  // re-check deadlines at least every 100 ms
constexpr std::uint64_t kNever = UINT64_MAX;

using A64 = std::atomic<std::uint64_t>;
using A32 = std::atomic<std::uint32_t>;
using APid = std::atomic<std::int32_t>;

static_assert(A64::is_always_lock_free, "64-bit atomics must be lock-free to live in shared memory");
static_assert(A32::is_always_lock_free, "32-bit atomics must be lock-free to live in shared memory");
static_assert(APid::is_always_lock_free, "32-bit atomics must be lock-free to live in shared memory");
static_assert(sizeof(A32) == sizeof(std::uint32_t), "futex word must be exactly 32 bits");
static_assert(sizeof(pid_t) == sizeof(std::int32_t), "pid_t is stored as int32");

// Control block at offset 0. Each group written by a different party sits on
// its own cache line, so the publisher's stores do not invalidate the line the
// subscriber spins on except when there is news (no false sharing).
struct alignas(kLine) Control {
  // Line 0: geometry, written once before the topic gets its name.
  A32 magic;
  std::uint32_t version;
  std::uint32_t kind;
  std::uint32_t slot_count;
  std::uint32_t slot_payload;
  std::uint32_t slot_stride;
  std::uint32_t max_subs;
  std::uint32_t reserved0;
  std::uint64_t total_size;
  std::uint64_t subs_offset;
  std::uint64_t slots_offset;
  // Line 1: publisher-owned.
  alignas(kLine) A64 write_pos;  // slots committed so far
  A64 next_seq;                  // next message sequence number
  A64 heartbeat_ns;              // CLOCK_MONOTONIC_RAW of the last publish/heartbeat
  A64 generation;                // +1 each time a publisher takes the topic
  APid publisher_pid;            // 0 = no publisher (closed cleanly)
  // Line 2: "data available" futex.
  alignas(kLine) A32 data_futex;
  A32 data_waiting;  // 1: someone may be asleep on data_futex
  // Line 3: Spsc consumer position.
  alignas(kLine) A64 read_pos;
  // Line 4: "space available" futex (an Spsc publisher waiting on a full ring).
  alignas(kLine) A32 space_futex;
  A32 space_waiting;
};

struct alignas(kLine) SubEntry {
  APid pid;  // 0 = free
  A64 cursor;
  A64 received;
  A64 lost;
};

struct alignas(kLine) SlotHeader {
  A64 stamp;  // Broadcast seqlock: 2*pos+1 while written, 2*pos+2 when complete
  A64 msg_seq;
  A64 t_pub_ns;
  A32 msg_len;
  A32 frag_len;
  A32 frag_index;
  A32 frag_count;
};
static_assert(sizeof(SlotHeader) == kLine, "slot header is one cache line");

std::size_t round_up(std::size_t v, std::size_t a) {
  return (v + a - 1) / a * a;
}

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__)
  asm volatile("yield" ::: "memory");
#endif
}

bool pid_alive(pid_t pid) {
  if (pid <= 0) return false;
  return ::kill(pid, 0) == 0 || errno == EPERM;
}

std::uint32_t* futex_addr(A32& a) {
  return reinterpret_cast<std::uint32_t*>(&a);
}

void futex_wait(A32& word, std::uint32_t expected, std::uint64_t max_ns) {
  timespec ts{};
  ts.tv_sec = static_cast<time_t>(max_ns / std::uint64_t{1'000'000'000});
  ts.tv_nsec = static_cast<long>(max_ns % std::uint64_t{1'000'000'000});
  // Not FUTEX_PRIVATE_FLAG: the word is shared between processes.
  ::syscall(SYS_futex, futex_addr(word), FUTEX_WAIT, expected, &ts, nullptr, 0);
}

void futex_wake_all(A32& word) {
  ::syscall(SYS_futex, futex_addr(word), FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

std::uint64_t deadline_from(std::int64_t timeout_ns) {
  if (timeout_ns < 0) return kNever;
  return mono_ns() + static_cast<std::uint64_t>(timeout_ns);
}

/// Wait until pred() holds or the deadline passes. `word`/`waiting` are the
/// futex pair that wake_if_waiting() uses after pred() became true. Returns pred().
template <typename Pred>
bool wait_until(Pred pred, A32& word, A32& waiting, std::uint64_t deadline, const WaitConfig& w,
                std::uint64_t* sleeps) {
  if (pred()) return true;
  if (w.mode != WaitMode::Futex) {
    const std::uint64_t spin_end =
        w.mode == WaitMode::BusyPoll ? deadline : std::min(deadline, mono_ns() + w.spin_ns);
    for (std::uint32_t i = 1;; ++i) {
      if (pred()) return true;
      if ((i & 63U) == 0 && mono_ns() >= spin_end) break;
      cpu_relax();
    }
    if (w.mode == WaitMode::BusyPoll) return pred();
  }
  for (;;) {
    const std::uint32_t v = word.load(std::memory_order_seq_cst);  // before the flag, see above
    waiting.store(1, std::memory_order_seq_cst);
    if (pred()) return true;
    const std::uint64_t now = mono_ns();
    if (now >= deadline) return false;
    futex_wait(word, v, std::min(deadline - now, kMaxSleepNs));
    if (sleeps != nullptr) ++*sleeps;
    if (pred()) return true;
  }
}

void wake_if_waiting(A32& word, A32& waiting, std::uint64_t* wakes) {
  if (waiting.load(std::memory_order_seq_cst) != 0 && waiting.exchange(0, std::memory_order_seq_cst) != 0) {
    word.fetch_add(1, std::memory_order_seq_cst);
    futex_wake_all(word);
    if (wakes != nullptr) ++*wakes;
  }
}

// Broadcast payload copies: 8-byte atomic words (release on write, acquire on
// read) so a racing reader is well-defined; the seqlock decides validity.
void store_words(std::uint8_t* dst_slot, const std::uint8_t* src, std::size_t n) {
  auto* w = reinterpret_cast<A64*>(dst_slot);
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    std::uint64_t v;
    std::memcpy(&v, src + i, 8);
    w[i / 8].store(v, std::memory_order_release);
  }
  if (i < n) {
    std::uint64_t v = 0;
    std::memcpy(&v, src + i, n - i);
    w[i / 8].store(v, std::memory_order_release);
  }
}

void load_words(std::uint8_t* dst, const std::uint8_t* src_slot, std::size_t n) {
  const auto* w = reinterpret_cast<const A64*>(src_slot);
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    const std::uint64_t v = w[i / 8].load(std::memory_order_acquire);
    std::memcpy(dst + i, &v, 8);
  }
  if (i < n) {
    const std::uint64_t v = w[i / 8].load(std::memory_order_acquire);
    std::memcpy(dst + i, &v, n - i);
  }
}

bool valid_topic(const std::string& t) {
  if (t.empty() || t.size() > 200) return false;
  for (const char ch : t) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                    ch == '_' || ch == '.' || ch == '-';
    if (!ok) return false;
  }
  return t != "." && t != "..";
}

PublisherState state_of(const Control& c, std::uint64_t stale_after_ns) {
  const pid_t pid = c.publisher_pid.load(std::memory_order_acquire);
  if (pid == 0) return PublisherState::Closed;
  if (!pid_alive(pid)) return PublisherState::Dead;
  const std::uint64_t hb = c.heartbeat_ns.load(std::memory_order_relaxed);
  const std::uint64_t now = mono_ns();
  if (now > hb && now - hb > stale_after_ns) return PublisherState::Stale;
  return PublisherState::Alive;
}

[[noreturn]] void throw_errno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

}  // namespace

// ------------------------------------------------------------------ Segment

/// One mapping of a topic. Every endpoint of the same shm object inside one
/// process shares a single mapping (looked up by device + inode), so threads
/// in one process access the same virtual addresses; that keeps ThreadSanitizer
/// able to reason about the atomics and costs only one mapping per topic.
class Segment {
 public:
  Segment(void* base, std::size_t size, dev_t dev, ino_t ino)
      : base_(base), size_(size), dev_(dev), ino_(ino) {}
  ~Segment() { ::munmap(base_, size_); }
  Segment(const Segment&) = delete;
  Segment& operator=(const Segment&) = delete;

  Control& ctl() const { return *static_cast<Control*>(base_); }
  SubEntry& sub(std::uint32_t i) const {
    return reinterpret_cast<SubEntry*>(static_cast<std::uint8_t*>(base_) + ctl().subs_offset)[i];
  }
  SlotHeader* slot(std::uint64_t pos) const {
    const Control& c = ctl();
    const std::uint64_t idx = pos & (static_cast<std::uint64_t>(c.slot_count) - 1);
    return reinterpret_cast<SlotHeader*>(static_cast<std::uint8_t*>(base_) + c.slots_offset +
                                         idx * c.slot_stride);
  }
  static std::uint8_t* data(SlotHeader* h) { return reinterpret_cast<std::uint8_t*>(h) + kLine; }
  dev_t dev() const { return dev_; }
  ino_t ino() const { return ino_; }

 private:
  void* base_;
  std::size_t size_;
  dev_t dev_;
  ino_t ino_;
};

namespace {

std::mutex& registry_mu() {
  static std::mutex mu;
  return mu;
}
std::map<std::pair<dev_t, ino_t>, std::weak_ptr<Segment>>& registry() {
  static std::map<std::pair<dev_t, ino_t>, std::weak_ptr<Segment>> r;
  return r;
}

/// Map `fd` (size `size`) or return this process's existing mapping of it.
std::shared_ptr<Segment> map_fd(int fd, std::size_t size) {
  struct stat st {};
  if (::fstat(fd, &st) != 0) throw_errno("fstat");
  const auto key = std::make_pair(st.st_dev, st.st_ino);
  std::lock_guard<std::mutex> lk(registry_mu());
  auto& reg = registry();
  if (auto it = reg.find(key); it != reg.end()) {
    if (auto sp = it->second.lock()) return sp;
  }
  void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) throw_errno("mmap");
  auto sp = std::make_shared<Segment>(p, size, st.st_dev, st.st_ino);
  reg[key] = sp;
  for (auto it = reg.begin(); it != reg.end();) it = it->second.expired() ? reg.erase(it) : std::next(it);
  return sp;
}

/// True if `name` currently refers to this segment.
bool names_segment(const std::string& name, const Segment& seg) {
  const int fd = ::shm_open(name.c_str(), O_RDONLY | O_CLOEXEC, 0);
  if (fd < 0) return false;
  struct stat st {};
  const bool same = ::fstat(fd, &st) == 0 && st.st_dev == seg.dev() && st.st_ino == seg.ino();
  ::close(fd);
  return same;
}

/// Create a topic with this process as its publisher. The segment is an
/// unnamed file until it is complete, so the name never refers to a
/// half-initialised topic and a creator that is killed leaves nothing behind.
/// Returns nullptr if the name exists already.
std::shared_ptr<Segment> create_topic(const std::string& name, RingKind kind, std::uint32_t slot_count,
                                      std::uint32_t payload, std::uint32_t max_subs) {
  const std::size_t stride = kLine + payload;
  const std::size_t subs_off = round_up(sizeof(Control), kLine);
  const std::size_t slots_off = subs_off + max_subs * sizeof(SubEntry);
  const std::size_t total = slots_off + static_cast<std::size_t>(slot_count) * stride;

  // /dev/shm is where shm_open() keeps its objects on Linux.
  const int raw = ::open("/dev/shm", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
  if (raw < 0) throw_errno("create " + name);
  const Fd fd(raw);
  if (::ftruncate(raw, static_cast<off_t>(total)) != 0) throw_errno("ftruncate " + name);
  auto seg = map_fd(raw, total);
  // ftruncate zero-fills: every atomic starts at 0 and every stamp is
  // "not written yet".
  Control& c = *new (&seg->ctl()) Control;
  c.version = kLayoutVersion;
  c.kind = static_cast<std::uint32_t>(kind);
  c.slot_count = slot_count;
  c.slot_payload = payload;
  c.slot_stride = static_cast<std::uint32_t>(stride);
  c.max_subs = max_subs;
  c.total_size = total;
  c.subs_offset = subs_off;
  c.slots_offset = slots_off;
  c.generation.store(1, std::memory_order_relaxed);
  c.heartbeat_ns.store(mono_ns(), std::memory_order_relaxed);
  c.publisher_pid.store(::getpid(), std::memory_order_relaxed);
  c.magic.store(kMagic, std::memory_order_release);
  const std::string self = "/proc/self/fd/" + std::to_string(raw);
  if (::linkat(AT_FDCWD, self.c_str(), AT_FDCWD, ("/dev/shm" + name).c_str(), AT_SYMLINK_FOLLOW) != 0) {
    if (errno == EEXIST) return nullptr;
    throw_errno("link " + name);
  }
  return seg;
}

/// Open a topic. Returns nullptr if the name does not exist or the object is
/// not (yet) a complete topic.
std::shared_ptr<Segment> try_open(const std::string& name) {
  const int raw = ::shm_open(name.c_str(), O_RDWR | O_CLOEXEC, 0);
  if (raw < 0) {
    if (errno == ENOENT) return nullptr;
    throw_errno("shm_open " + name);
  }
  const Fd fd(raw);  // a mapping keeps the object alive after the close
  struct stat st {};
  if (::fstat(raw, &st) != 0 || static_cast<std::size_t>(st.st_size) < sizeof(Control)) return nullptr;
  // Peek at the header first; the full size is only known once it is valid.
  void* p = ::mmap(nullptr, sizeof(Control), PROT_READ, MAP_SHARED, raw, 0);
  if (p == MAP_FAILED) throw_errno("mmap " + name);
  const auto* c = static_cast<const Control*>(p);
  const bool ready = c->magic.load(std::memory_order_acquire) == kMagic;
  const std::uint32_t version = c->version;
  const std::uint64_t total = c->total_size;
  ::munmap(p, sizeof(Control));
  if (!ready) return nullptr;
  if (version != kLayoutVersion || total != static_cast<std::uint64_t>(st.st_size))
    throw std::runtime_error(name + ": incompatible shared-memory layout");
  return map_fd(raw, total);
}

/// Open a topic, waiting up to timeout_ms for it to appear.
std::shared_ptr<Segment> open_existing(const std::string& name, int timeout_ms) {
  const std::uint64_t deadline =
      mono_ns() + static_cast<std::uint64_t>(std::max(timeout_ms, 0)) * std::uint64_t{1'000'000};
  for (;;) {
    if (auto seg = try_open(name)) return seg;
    if (mono_ns() >= deadline) throw std::runtime_error(name + ": topic not found (no publisher)");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

}  // namespace

const char* to_string(RingKind k) {
  return k == RingKind::Spsc ? "spsc" : "broadcast";
}

const char* to_string(WaitMode m) {
  switch (m) {
    case WaitMode::BusyPoll:
      return "busypoll";
    case WaitMode::Futex:
      return "futex";
    case WaitMode::Hybrid:
      return "hybrid";
  }
  return "?";
}

const char* to_string(PublisherState s) {
  switch (s) {
    case PublisherState::Alive:
      return "alive";
    case PublisherState::Stale:
      return "stale";
    case PublisherState::Dead:
      return "dead";
    case PublisherState::Closed:
      return "closed";
  }
  return "?";
}

std::string shm_name(const std::string& topic) {
  if (!valid_topic(topic)) throw std::invalid_argument("bad topic name '" + topic + "'");
  return std::string(kNamePrefix) + topic;
}

// ---------------------------------------------------------------- Publisher

ShmPublisher::ShmPublisher(const std::string& topic, const TopicConfig& cfg, WaitConfig wait)
    : name_(shm_name(topic)), wait_(wait) {
  if (cfg.slot_count < 2 || (cfg.slot_count & (cfg.slot_count - 1)) != 0 || cfg.slot_count > (1U << 24))
    throw std::invalid_argument("slot_count must be a power of two in [2, 2^24]");
  if (cfg.slot_payload == 0 || cfg.slot_payload > (64U << 20))
    throw std::invalid_argument("slot_payload must be in [1, 64 MiB]");
  const std::uint32_t max_subs = cfg.kind == RingKind::Spsc ? 1 : cfg.max_subscribers;
  if (max_subs == 0 || max_subs > 1024) throw std::invalid_argument("max_subscribers must be in [1, 1024]");
  const auto payload = static_cast<std::uint32_t>(round_up(cfg.slot_payload, kLine));

  const std::uint64_t deadline = mono_ns() + std::uint64_t{1'000'000'000};
  for (;;) {
    seg_ = create_topic(name_, cfg.kind, cfg.slot_count, payload, max_subs);
    if (seg_) return;
    // The name exists: take the topic over if its publisher is gone.
    seg_ = try_open(name_);
    if (seg_ && take_over(cfg.kind, cfg.slot_count, payload, max_subs)) return;
    // The name disappeared while we looked at it: start again.
    seg_.reset();
    if (mono_ns() >= deadline)
      throw std::runtime_error(name_ + ": exists but is not a complete topic (remove it first)");
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

bool ShmPublisher::take_over(RingKind kind, std::uint32_t slot_count, std::uint32_t payload,
                             std::uint32_t max_subs) {
  Control& c = seg_->ctl();
  if (c.kind != static_cast<std::uint32_t>(kind) || c.slot_count != slot_count || c.slot_payload != payload ||
      c.max_subs != max_subs) {
    throw std::runtime_error(name_ + ": exists with a different geometry (remove it first)");
  }
  pid_t old = c.publisher_pid.load(std::memory_order_acquire);
  if (old != 0 && (old == ::getpid() || pid_alive(old)))
    throw std::runtime_error(name_ + ": already has a live publisher (pid " + std::to_string(old) + ")");
  if (!c.publisher_pid.compare_exchange_strong(old, ::getpid(), std::memory_order_acq_rel))
    throw std::runtime_error(name_ + ": another publisher took the topic first");
  // A closing publisher unlinks the name before it gives up the pid, so if it
  // did, that is visible here. Nobody could find a topic without a name.
  if (!names_segment(name_, *seg_)) {
    c.publisher_pid.store(0, std::memory_order_release);
    return false;
  }
  c.generation.fetch_add(1, std::memory_order_acq_rel);
  c.heartbeat_ns.store(mono_ns(), std::memory_order_relaxed);
  // Anything a dead publisher wrote beyond write_pos was never committed and
  // is simply overwritten. The message sequence continues where it stopped.
  pos_ = c.write_pos.load(std::memory_order_acquire);
  next_seq_ = c.next_seq.load(std::memory_order_acquire);
  cached_read_ = c.read_pos.load(std::memory_order_acquire);
  return true;
}

ShmPublisher::~ShmPublisher() {
  if (!seg_) return;
  Control& c = seg_->ctl();
  // Unlink while the topic is still ours: once the pid is 0 another publisher
  // may take the topic over, and its name must stay. Only unlink if the name
  // still refers to this segment.
  if (unlink_on_close_ && names_segment(name_, *seg_)) ::shm_unlink(name_.c_str());
  c.publisher_pid.store(0, std::memory_order_release);
  // Wake sleepers so they can notice the publisher is gone.
  c.data_futex.fetch_add(1, std::memory_order_seq_cst);
  futex_wake_all(c.data_futex);
}

std::uint64_t ShmPublisher::generation() const {
  return seg_->ctl().generation.load(std::memory_order_relaxed);
}

std::uint64_t ShmPublisher::backlog() const {
  const Control& c = seg_->ctl();
  if (c.kind != static_cast<std::uint32_t>(RingKind::Spsc)) return 0;
  return pos_ - c.read_pos.load(std::memory_order_acquire);
}

RingKind ShmPublisher::kind() const {
  return static_cast<RingKind>(seg_->ctl().kind);
}

std::size_t ShmPublisher::max_message() const {
  const Control& c = seg_->ctl();
  const std::size_t slots =
      c.kind == static_cast<std::uint32_t>(RingKind::Spsc) ? c.slot_count : c.slot_count / 2;
  return std::min<std::size_t>(slots * c.slot_payload, UINT32_MAX);
}

void ShmPublisher::heartbeat() {
  seg_->ctl().heartbeat_ns.store(mono_ns(), std::memory_order_relaxed);
}

PublishResult ShmPublisher::publish(const void* data, std::size_t len, std::int64_t timeout_ns) {
  if (len > max_message()) return PublishResult::TooLarge;
  const Control& c = seg_->ctl();
  const auto frags = static_cast<std::uint32_t>(len == 0 ? 1 : (len + c.slot_payload - 1) / c.slot_payload);
  const auto* p = static_cast<const std::uint8_t*>(data);
  if (c.kind == static_cast<std::uint32_t>(RingKind::Spsc)) {
    const PublishResult r = publish_spsc(p, len, frags, timeout_ns);
    if (r != PublishResult::Ok) return r;
  } else {
    publish_broadcast(p, len, frags);
  }
  ++stats_.published;
  stats_.bytes += len;
  notify();
  return PublishResult::Ok;
}

PublishResult ShmPublisher::publish_spsc(const std::uint8_t* p, std::size_t len, std::uint32_t frags,
                                         std::int64_t timeout_ns) {
  Control& c = seg_->ctl();
  const std::uint64_t cap = c.slot_count;
  if (pos_ + frags - cached_read_ > cap) {
    // Only now touch the subscriber's cache line.
    cached_read_ = c.read_pos.load(std::memory_order_acquire);
    if (pos_ + frags - cached_read_ > cap) {
      if (timeout_ns == 0) {
        ++stats_.full_fails;
        return PublishResult::Full;
      }
      ++stats_.full_waits;
      std::uint64_t unused = 0;
      const bool ok = wait_until(
          [&] {
            cached_read_ = c.read_pos.load(std::memory_order_seq_cst);
            return pos_ + frags - cached_read_ <= cap;
          },
          c.space_futex, c.space_waiting, deadline_from(timeout_ns), wait_, &unused);
      if (!ok) {
        ++stats_.full_fails;
        return PublishResult::Full;
      }
    }
  }
  const std::uint64_t now = mono_ns();
  const std::uint64_t seq = next_seq_;
  std::size_t off = 0;
  for (std::uint32_t i = 0; i < frags; ++i) {
    SlotHeader* h = seg_->slot(pos_ + i);
    const std::size_t n = std::min<std::size_t>(c.slot_payload, len - off);
    h->msg_seq.store(seq, std::memory_order_relaxed);
    h->t_pub_ns.store(now, std::memory_order_relaxed);
    h->msg_len.store(static_cast<std::uint32_t>(len), std::memory_order_relaxed);
    h->frag_len.store(static_cast<std::uint32_t>(n), std::memory_order_relaxed);
    h->frag_index.store(i, std::memory_order_relaxed);
    h->frag_count.store(frags, std::memory_order_relaxed);
    if (n != 0) std::memcpy(Segment::data(h), p + off, n);
    off += n;
  }
  pos_ += frags;
  next_seq_ = seq + 1;
  c.next_seq.store(next_seq_, std::memory_order_relaxed);
  c.heartbeat_ns.store(now, std::memory_order_relaxed);
  // Commit: everything above becomes visible to a subscriber that loads this value.
  c.write_pos.store(pos_, std::memory_order_seq_cst);
  return PublishResult::Ok;
}

void ShmPublisher::publish_broadcast(const std::uint8_t* p, std::size_t len, std::uint32_t frags) {
  Control& c = seg_->ctl();
  const std::uint64_t now = mono_ns();
  const std::uint64_t seq = next_seq_;
  std::size_t off = 0;
  for (std::uint32_t i = 0; i < frags; ++i) {
    const std::uint64_t pos = pos_ + i;
    SlotHeader* h = seg_->slot(pos);
    const std::size_t n = std::min<std::size_t>(c.slot_payload, len - off);
    h->stamp.store(2 * pos + 1, std::memory_order_relaxed);  // odd: being written
    h->msg_seq.store(seq, std::memory_order_release);
    h->t_pub_ns.store(now, std::memory_order_release);
    h->msg_len.store(static_cast<std::uint32_t>(len), std::memory_order_release);
    h->frag_len.store(static_cast<std::uint32_t>(n), std::memory_order_release);
    h->frag_index.store(i, std::memory_order_release);
    h->frag_count.store(frags, std::memory_order_release);
    store_words(Segment::data(h), p + off, n);
    h->stamp.store(2 * pos + 2, std::memory_order_release);  // even: complete
    off += n;
  }
  pos_ += frags;
  next_seq_ = seq + 1;
  c.next_seq.store(next_seq_, std::memory_order_relaxed);
  c.heartbeat_ns.store(now, std::memory_order_relaxed);
  c.write_pos.store(pos_, std::memory_order_seq_cst);
}

void ShmPublisher::notify() {
  Control& c = seg_->ctl();
  wake_if_waiting(c.data_futex, c.data_waiting, &stats_.wakes);
}

// --------------------------------------------------------------- Subscriber

ShmSubscriber::ShmSubscriber(const std::string& topic, WaitConfig wait, int open_timeout_ms)
    : name_(shm_name(topic)), wait_(wait) {
  seg_ = open_existing(name_, open_timeout_ms);
  Control& c = seg_->ctl();
  const pid_t self = ::getpid();
  bool got = false;
  for (std::uint32_t i = 0; i < c.max_subs && !got; ++i) {
    SubEntry& e = seg_->sub(i);
    pid_t cur = e.pid.load(std::memory_order_acquire);
    // Reclaim entries left behind by dead processes.
    while (!got && (cur == 0 || (cur != self && !pid_alive(cur)))) {
      got = e.pid.compare_exchange_weak(cur, self, std::memory_order_acq_rel);
      if (got) entry_ = i;
    }
  }
  if (!got) throw std::runtime_error(name_ + ": no free subscriber slot");
  if (c.kind == static_cast<std::uint32_t>(RingKind::Spsc)) {
    pos_ = c.read_pos.load(std::memory_order_acquire);
  } else {
    // write_pos first, then next_seq: the publisher stores next_seq before it
    // commits write_pos, so the expected sequence is never behind the slot we
    // start at (no false loss for a message we were never going to see).
    pos_ = c.write_pos.load(std::memory_order_acquire);
    expected_seq_ = c.next_seq.load(std::memory_order_acquire);
    have_seq_ = true;
  }
  SubEntry& e = seg_->sub(entry_);
  e.cursor.store(pos_, std::memory_order_relaxed);
  e.received.store(0, std::memory_order_relaxed);
  e.lost.store(0, std::memory_order_relaxed);
  last_gen_ = c.generation.load(std::memory_order_acquire);
}

ShmSubscriber::~ShmSubscriber() {
  if (seg_) seg_->sub(entry_).pid.store(0, std::memory_order_release);
}

RingKind ShmSubscriber::kind() const {
  return static_cast<RingKind>(seg_->ctl().kind);
}

std::uint64_t ShmSubscriber::generation() const {
  return seg_->ctl().generation.load(std::memory_order_acquire);
}

std::uint64_t ShmSubscriber::backlog() const {
  const std::uint64_t w = seg_->ctl().write_pos.load(std::memory_order_acquire);
  return w > pos_ ? w - pos_ : 0;
}

PublisherState ShmSubscriber::publisher_state(std::uint64_t stale_after_ns) const {
  return state_of(seg_->ctl(), stale_after_ns);
}

bool ShmSubscriber::available() const {
  return seg_->ctl().write_pos.load(std::memory_order_seq_cst) > pos_;
}

RecvStatus ShmSubscriber::receive(std::vector<std::uint8_t>& out, MessageInfo& info,
                                  std::int64_t timeout_ns) {
  const bool spsc = seg_->ctl().kind == static_cast<std::uint32_t>(RingKind::Spsc);
  std::uint64_t deadline = 0;
  bool have_deadline = false;
  for (;;) {
    if (spsc ? try_read_spsc(out, info) : try_read_broadcast(out, info)) return RecvStatus::Message;
    if (timeout_ns == 0) return RecvStatus::Timeout;
    if (!have_deadline) {
      deadline = deadline_from(timeout_ns);
      have_deadline = true;
    }
    Control& c = seg_->ctl();
    if (!wait_until([this] { return available(); }, c.data_futex, c.data_waiting, deadline, wait_,
                    &stats_.sleeps)) {
      return RecvStatus::Timeout;
    }
  }
}

void ShmSubscriber::finish(MessageInfo& info, std::uint64_t seq, std::uint64_t t_pub, std::size_t bytes) {
  const std::uint64_t gen = seg_->ctl().generation.load(std::memory_order_relaxed);
  if (gen != last_gen_) {
    ++stats_.generation_changes;
    last_gen_ = gen;
  }
  info.seq = seq;
  info.t_pub_ns = t_pub;
  info.generation = gen;
  info.lost_before = (have_seq_ && seq > expected_seq_) ? seq - expected_seq_ : 0;
  stats_.lost += info.lost_before;
  expected_seq_ = seq + 1;
  have_seq_ = true;
  ++stats_.received;
  stats_.bytes += bytes;
  SubEntry& e = seg_->sub(entry_);
  e.cursor.store(pos_, std::memory_order_relaxed);
  e.received.store(stats_.received, std::memory_order_relaxed);
  e.lost.store(stats_.lost, std::memory_order_relaxed);
}

bool ShmSubscriber::try_read_spsc(std::vector<std::uint8_t>& out, MessageInfo& info) {
  Control& c = seg_->ctl();
  const std::uint64_t w = c.write_pos.load(std::memory_order_acquire);
  if (w == pos_) return false;
  SlotHeader* h0 = seg_->slot(pos_);
  const std::uint64_t seq = h0->msg_seq.load(std::memory_order_relaxed);
  const std::uint64_t t_pub = h0->t_pub_ns.load(std::memory_order_relaxed);
  const std::uint32_t len = h0->msg_len.load(std::memory_order_relaxed);
  std::uint32_t frags = h0->frag_count.load(std::memory_order_relaxed);
  if (frags == 0 || pos_ + frags > w) frags = 1;  // corrupt header: consume one slot, never spin
  out.resize(len);
  std::size_t off = 0;
  for (std::uint32_t i = 0; i < frags; ++i) {
    SlotHeader* h = seg_->slot(pos_ + i);
    std::uint32_t n = h->frag_len.load(std::memory_order_relaxed);
    if (n > c.slot_payload || off + n > len) n = 0;  // never trust lengths to index memory
    if (n != 0) std::memcpy(out.data() + off, Segment::data(h), n);
    off += n;
  }
  pos_ += frags;
  // Release the slots to the publisher, then wake it if it waits for space.
  c.read_pos.store(pos_, std::memory_order_seq_cst);
  wake_if_waiting(c.space_futex, c.space_waiting, nullptr);
  finish(info, seq, t_pub, len);
  return true;
}

bool ShmSubscriber::try_read_broadcast(std::vector<std::uint8_t>& out, MessageInfo& info) {
  Control& c = seg_->ctl();
  const std::uint64_t cap = c.slot_count;
  const std::size_t max_len = (cap / 2) * c.slot_payload;
  for (;;) {
    const std::uint64_t w = c.write_pos.load(std::memory_order_acquire);
    if (pos_ >= w) return false;
    if (w - pos_ > cap) {  // lapped: the oldest slots we wanted are gone
      pos_ = w - cap;
      ++stats_.overruns;
    }
    SlotHeader* h0 = seg_->slot(pos_);
    const std::uint64_t want0 = 2 * pos_ + 2;
    if (h0->stamp.load(std::memory_order_acquire) != want0) {
      // Overwritten (or abandoned mid-write by a dead publisher): skip it.
      ++stats_.retries;
      ++pos_;
      continue;
    }
    const std::uint64_t seq = h0->msg_seq.load(std::memory_order_acquire);
    const std::uint64_t t_pub = h0->t_pub_ns.load(std::memory_order_acquire);
    const std::uint32_t len = h0->msg_len.load(std::memory_order_acquire);
    const std::uint32_t frags = h0->frag_count.load(std::memory_order_acquire);
    const std::uint32_t idx0 = h0->frag_index.load(std::memory_order_acquire);
    const bool sane = idx0 == 0 && frags >= 1 && frags <= cap / 2 && len <= max_len && pos_ + frags <= w;
    if (h0->stamp.load(std::memory_order_relaxed) != want0) {
      ++stats_.retries;
      ++pos_;
      continue;
    }
    if (!sane) {  // a continuation fragment (we jumped into a message): skip
      ++pos_;
      continue;
    }
    out.resize(len);
    std::size_t off = 0;
    bool ok = true;
    for (std::uint32_t i = 0; i < frags && ok; ++i) {
      const std::uint64_t pos = pos_ + i;
      SlotHeader* h = seg_->slot(pos);
      const std::uint64_t want = 2 * pos + 2;
      if (h->stamp.load(std::memory_order_acquire) != want) {
        ok = false;
        break;
      }
      const std::uint32_t n = h->frag_len.load(std::memory_order_acquire);
      const bool frag_ok = h->frag_index.load(std::memory_order_acquire) == i &&
                           h->msg_seq.load(std::memory_order_acquire) == seq && n <= c.slot_payload &&
                           off + n <= len;
      if (frag_ok) load_words(out.data() + off, Segment::data(h), n);
      // Second stamp check: if the slot changed while we copied, discard.
      if (!frag_ok || h->stamp.load(std::memory_order_relaxed) != want) ok = false;
      off += n;
    }
    if (!ok || off != len) {
      ++stats_.retries;
      ++pos_;
      continue;
    }
    pos_ += frags;
    finish(info, seq, t_pub, len);
    return true;
  }
}

// ---------------------------------------------------------------- Utilities

std::vector<TopicInfo> list_topics() {
  std::vector<TopicInfo> out;
  DIR* d = ::opendir("/dev/shm");
  if (d == nullptr) return out;
  const std::string prefix = std::string(kNamePrefix).substr(1);
  std::vector<std::string> names;
  while (const dirent* ent = ::readdir(d)) {  // NOLINT(concurrency-mt-unsafe): private DIR stream
    const std::string n = ent->d_name;
    if (n.rfind(prefix, 0) == 0) names.push_back(n);
  }
  ::closedir(d);
  std::sort(names.begin(), names.end());
  for (const std::string& n : names) {
    TopicInfo ti;
    ti.topic = n.substr(prefix.size());
    const int fd = ::shm_open(("/" + n).c_str(), O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) continue;
    struct stat st {};
    if (::fstat(fd, &st) == 0 && static_cast<std::size_t>(st.st_size) >= sizeof(Control)) {
      ti.size_bytes = static_cast<std::uint64_t>(st.st_size);
      void* p = ::mmap(nullptr, static_cast<std::size_t>(st.st_size), PROT_READ, MAP_SHARED, fd, 0);
      if (p != MAP_FAILED) {
        const auto* c = static_cast<const Control*>(p);
        if (c->magic.load(std::memory_order_acquire) == kMagic && c->version == kLayoutVersion &&
            c->total_size == ti.size_bytes) {
          ti.valid = true;
          ti.kind = static_cast<RingKind>(c->kind);
          ti.slot_count = c->slot_count;
          ti.slot_payload = c->slot_payload;
          ti.max_subscribers = c->max_subs;
          ti.publisher_pid = c->publisher_pid.load(std::memory_order_acquire);
          ti.state = state_of(*c, std::uint64_t{1'000'000'000});
          ti.generation = c->generation.load(std::memory_order_relaxed);
          ti.published = c->next_seq.load(std::memory_order_relaxed);
          const auto* subs =
              reinterpret_cast<const SubEntry*>(static_cast<const std::uint8_t*>(p) + c->subs_offset);
          for (std::uint32_t i = 0; i < c->max_subs; ++i) {
            if (pid_alive(subs[i].pid.load(std::memory_order_relaxed))) ++ti.subscribers;
          }
        }
        ::munmap(p, static_cast<std::size_t>(st.st_size));
      }
    }
    ::close(fd);
    out.push_back(ti);
  }
  return out;
}

bool unlink_topic(const std::string& topic) {
  return ::shm_unlink(shm_name(topic).c_str()) == 0;
}

std::vector<std::string> remove_stale_topics() {
  std::vector<std::string> removed;
  for (const TopicInfo& t : list_topics()) {
    const bool publisher_gone = t.state == PublisherState::Dead || t.state == PublisherState::Closed;
    if (!t.valid || (publisher_gone && t.subscribers == 0)) {
      if (::shm_unlink((std::string(kNamePrefix) + t.topic).c_str()) == 0) removed.push_back(t.topic);
    }
  }
  return removed;
}

}  // namespace rtn::shm
