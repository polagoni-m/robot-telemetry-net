// On-robot log file format ("rtnlog"): chunked, CRC-protected, crash-recoverable.
//
// This is this project's own format (not MCAP or rosbag). A file is
//
//   FileHeader (64 B) | Chunk | Chunk | ... | Footer | Trailer (32 B)
//
// and only the header and complete chunks are needed to read it: the footer
// (an index of every chunk plus per-topic totals) is written on clean close
// and is just a shortcut. Each chunk is self-describing: its own small index
// names every topic that has records in it, so a reader can start at any chunk
// and recover data without the footer and without any earlier chunk.
//
// A writer killed at any point leaves a valid prefix of complete chunks, at
// most one partially written chunk (detected by its length and CRC and
// reported as truncation), and no footer. A corrupt chunk is skipped by its
// length if its header is intact, otherwise the reader searches for the next
// chunk magic whose header CRC checks out.
//
// All integers are big-endian (rtn/byte_order.hpp); CRCs are CRC-32 (IEEE).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace rtn::logf {

constexpr std::size_t kFileHeaderSize = 64;
constexpr std::size_t kChunkHeaderSize = 48;
constexpr std::size_t kRecordHeaderSize = 32;
constexpr std::size_t kIndexEntrySize = 32;  // plus the topic name
constexpr std::size_t kTrailerSize = 32;
constexpr std::uint32_t kChunkMagic = 0x43484E4B;   // "CHNK"
constexpr std::uint32_t kFooterMagic = 0x46494458;  // "FIDX"
constexpr std::uint16_t kFormatVersion = 1;
constexpr std::uint32_t kMaxRecordLen = 64U << 20;

enum class SourceKind : std::uint8_t { Shm = 1, Udp = 2, Other = 3 };
const char* to_string(SourceKind k);

enum class FsyncPolicy : std::uint32_t {
  None = 0,        // never fsync; the kernel writes back on its own schedule
  OnClose = 1,     // fdatasync when a file is closed (rotation, shutdown)
  EveryChunk = 2,  // fdatasync after every chunk
  Interval = 3,    // fdatasync when the last one is older than fsync_interval
};
const char* to_string(FsyncPolicy p);
std::optional<FsyncPolicy> parse_fsync_policy(const std::string& s);

struct FileHeader {
  std::uint32_t file_index = 0;  // rotation counter within a session
  std::uint64_t session_id = 0;  // same for every file of one recorder run
  std::uint64_t created_unix_ns = 0;
  std::uint64_t created_mono_ns = 0;  // with created_unix_ns: maps record times to wall time
  std::uint32_t chunk_target = 0;     // configured chunk size (informational)
  FsyncPolicy fsync = FsyncPolicy::None;
};
std::array<std::uint8_t, kFileHeaderSize> encode_file_header(const FileHeader& h);
std::optional<FileHeader> decode_file_header(const std::uint8_t* p, std::size_t n);

struct TopicDef {
  std::uint16_t id = 0;
  SourceKind kind = SourceKind::Other;
  std::string name;
};

struct Record {
  std::uint16_t topic_id = 0;
  std::uint64_t t_recv_ns = 0;  // recorder CLOCK_MONOTONIC_RAW when captured
  std::uint64_t t_pub_ns = 0;   // source timestamp (shm publish time, UDP t_send), 0 if unknown
  std::uint64_t seq = 0;        // source sequence number
  const std::uint8_t* data = nullptr;
  std::uint32_t len = 0;
};

/// Accumulates records for one chunk. Not thread-safe.
class ChunkBuilder {
 public:
  void clear();
  void add(const TopicDef& topic, std::uint64_t t_recv_ns, std::uint64_t t_pub_ns, std::uint64_t seq,
           const std::uint8_t* data, std::uint32_t len);
  bool empty() const { return count_ == 0; }
  std::uint32_t count() const { return count_; }
  std::size_t records_bytes() const { return records_.size(); }
  std::uint64_t t_first() const { return t_first_; }
  std::uint64_t t_last() const { return t_last_; }

  /// Encode the chunk header (into `header`) and the chunk index (into
  /// `index`); the chunk on disk is header | records() | index.
  void seal(std::uint32_t chunk_index, std::array<std::uint8_t, kChunkHeaderSize>& header,
            std::vector<std::uint8_t>& index) const;
  const std::vector<std::uint8_t>& records() const { return records_; }

  struct TopicStat {
    TopicDef def;
    std::uint32_t count = 0;
    std::uint64_t t_first = 0, t_last = 0;
    std::uint32_t first_offset = 0;
  };
  const std::vector<TopicStat>& topics() const { return topics_; }

 private:
  std::vector<std::uint8_t> records_;
  std::vector<TopicStat> topics_;
  std::uint32_t count_ = 0;
  std::uint64_t t_first_ = 0, t_last_ = 0;
};

struct WriterConfig {
  std::string dir = ".";
  std::string prefix = "rec";
  std::uint64_t rotate_bytes = 256ULL << 20;  // 0 = no size rotation
  std::uint64_t rotate_ns = 0;                // 0 = no time rotation
  FsyncPolicy fsync = FsyncPolicy::OnClose;
  std::uint64_t fsync_interval_ns = 1'000'000'000ULL;
  std::size_t max_files = 0;  // keep only the newest N files of this session (0 = keep all)
  std::uint32_t chunk_target = 1U << 20;
};

struct WriterStats {
  std::uint64_t files = 0, chunks = 0, records = 0, bytes = 0, fsyncs = 0, files_deleted = 0;
  std::uint64_t fsync_ns_total = 0, fsync_ns_max = 0;
  std::uint64_t write_ns_max = 0;
};

/// Writes chunks into rotating files. Single-threaded (the recorder's writer
/// thread owns it). Files are named <prefix>_<session hex>_<index 6 digits>.rtnlog.
class LogWriter {
 public:
  LogWriter(WriterConfig cfg, std::uint64_t session_id);
  ~LogWriter();
  LogWriter(const LogWriter&) = delete;
  LogWriter& operator=(const LogWriter&) = delete;

  /// Append a chunk (rotating first if needed). Throws std::system_error on I/O errors.
  void write_chunk(const ChunkBuilder& chunk);
  /// Interval fsync policy: call periodically; syncs if due.
  void maybe_fsync(std::uint64_t now_ns);
  /// Write the footer and trailer and close the current file (if any).
  void close();

  const WriterStats& stats() const { return stats_; }
  const std::vector<std::string>& files() const { return files_; }
  const std::string& current_path() const { return path_; }

 private:
  void open_next();
  void close_current();
  void do_fsync();
  void write_all(const void* p, std::size_t n);

  struct ChunkEntry {
    std::uint64_t offset;
    std::uint32_t size, records;
    std::uint64_t t_first, t_last;
  };
  struct TopicTotal {
    TopicDef def;
    std::uint64_t count = 0, t_first = 0, t_last = 0;
  };

  WriterConfig cfg_;
  std::uint64_t session_id_;
  int fd_ = -1;
  std::string path_;
  std::uint32_t file_index_ = 0;
  std::uint64_t file_bytes_ = 0;
  std::uint64_t file_opened_ns_ = 0;
  std::uint64_t last_fsync_ns_ = 0;
  bool dirty_ = false;
  std::vector<ChunkEntry> chunks_;
  std::map<std::uint16_t, TopicTotal> topics_;
  std::vector<std::uint8_t> index_buf_;
  std::vector<std::string> files_;
  WriterStats stats_;
};

/// Footer contents (present only in cleanly closed files).
struct FooterIndex {
  struct Chunk {
    std::uint64_t offset = 0;
    std::uint32_t size = 0, records = 0;
    std::uint64_t t_first = 0, t_last = 0;
  };
  struct Topic {
    TopicDef def;
    std::uint64_t count = 0, t_first = 0, t_last = 0;
  };
  std::vector<Chunk> chunks;
  std::vector<Topic> topics;
  std::uint64_t records = 0, t_first = 0, t_last = 0;
};

struct TopicSummary {
  TopicDef def;
  std::uint64_t count = 0, bytes = 0, t_first = 0, t_last = 0;
};

struct ScanReport {
  bool header_ok = false;
  bool footer_ok = false;       // clean close: valid footer + trailer found
  bool footer_matches = false;  // footer agrees with the chunks actually found
  std::uint64_t file_size = 0;
  std::uint64_t valid_bytes = 0;  // end of the last complete chunk
  std::uint32_t chunks_ok = 0;
  std::uint32_t chunks_bad = 0;       // CRC or structure errors (skipped)
  std::uint64_t skipped_bytes = 0;    // bytes passed over while resynchronising
  std::uint64_t truncated_bytes = 0;  // trailing bytes of an incomplete last chunk
  bool truncated = false;
  std::uint64_t records = 0;
  std::uint64_t t_first = 0, t_last = 0;
  std::map<std::uint16_t, TopicSummary> topics;
  std::string error;  // why the header could not be read, if it could not
};

/// Reads one log file (memory-mapped, read-only).
class LogReader {
 public:
  explicit LogReader(const std::string& path);  // throws std::system_error if it cannot be opened
  ~LogReader();
  LogReader(const LogReader&) = delete;
  LogReader& operator=(const LogReader&) = delete;

  std::optional<FileHeader> header() const;
  /// Footer fast path: present only after a clean close.
  std::optional<FooterIndex> footer() const;

  using RecordFn = std::function<void(const TopicDef&, const Record&)>;
  /// Walk every chunk, validating CRCs, and call fn for each record of each
  /// valid chunk in file order. Never throws on bad data; reports it instead.
  ScanReport scan(const RecordFn& fn = {}) const;

 private:
  const std::uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
};

/// Files of a directory that look like rtnlog files, sorted by name.
std::vector<std::string> list_log_files(const std::string& dir, const std::string& prefix = "");

}  // namespace rtn::logf
