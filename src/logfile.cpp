#include "rtn/logfile.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <system_error>

#include "rtn/byte_order.hpp"
#include "rtn/crc32.hpp"
#include "rtn/stats.hpp"

namespace rtn::logf {

namespace {

constexpr std::array<std::uint8_t, 8> kFileMagic = {'R', 'T', 'N', 'L', 'O', 'G', 0x00, 0x01};
constexpr std::array<std::uint8_t, 8> kTrailerMagic = {'R', 'T', 'N', 'L', 'E', 'N', 'D', '1'};
constexpr std::size_t kFooterFixed = 40;
constexpr std::size_t kFooterChunkEntry = 32;
constexpr std::size_t kFooterTopicEntry = 32;

[[noreturn]] void throw_errno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

std::uint64_t realtime_ns() {
  timespec ts{};
  ::clock_gettime(CLOCK_REALTIME, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * std::uint64_t{1'000'000'000} +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

void fsync_dir(const std::string& dir) {
  const int d = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (d >= 0) {
    ::fsync(d);
    ::close(d);
  }
}

// mkdir -p: create every missing component of dir.
void make_dirs(const std::string& dir) {
  for (std::size_t i = 1; i <= dir.size(); ++i) {
    if (i != dir.size() && dir[i] != '/') continue;
    const std::string part = dir.substr(0, i);
    if (::mkdir(part.c_str(), 0755) != 0 && errno != EEXIST) throw_errno("mkdir " + part);
  }
}

void put_index_entry(std::vector<std::uint8_t>& out, const TopicDef& def, std::uint32_t count,
                     std::uint32_t first_offset, std::uint64_t t_first, std::uint64_t t_last) {
  const std::size_t at = out.size();
  const auto name_len = static_cast<std::uint16_t>(std::min<std::size_t>(def.name.size(), 0xFFFF));
  out.resize(at + kIndexEntrySize + name_len);
  std::uint8_t* p = out.data() + at;
  put_u16(p + 0, def.id);
  put_u8(p + 2, static_cast<std::uint8_t>(def.kind));
  put_u8(p + 3, 0);
  put_u16(p + 4, name_len);
  put_u16(p + 6, 0);
  put_u32(p + 8, count);
  put_u32(p + 12, first_offset);
  put_u64(p + 16, t_first);
  put_u64(p + 24, t_last);
  std::memcpy(p + kIndexEntrySize, def.name.data(), name_len);
}

SourceKind to_kind(std::uint8_t v) {
  return (v >= 1 && v <= 3) ? static_cast<SourceKind>(v) : SourceKind::Other;
}

}  // namespace

const char* to_string(SourceKind k) {
  switch (k) {
    case SourceKind::Shm:
      return "shm";
    case SourceKind::Udp:
      return "udp";
    case SourceKind::Other:
      return "other";
  }
  return "?";
}

const char* to_string(FsyncPolicy p) {
  switch (p) {
    case FsyncPolicy::None:
      return "none";
    case FsyncPolicy::OnClose:
      return "close";
    case FsyncPolicy::EveryChunk:
      return "chunk";
    case FsyncPolicy::Interval:
      return "interval";
  }
  return "?";
}

std::optional<FsyncPolicy> parse_fsync_policy(const std::string& s) {
  if (s == "none") return FsyncPolicy::None;
  if (s == "close") return FsyncPolicy::OnClose;
  if (s == "chunk") return FsyncPolicy::EveryChunk;
  if (s == "interval") return FsyncPolicy::Interval;
  return std::nullopt;
}

// ------------------------------------------------------------- file header

std::array<std::uint8_t, kFileHeaderSize> encode_file_header(const FileHeader& h) {
  std::array<std::uint8_t, kFileHeaderSize> b{};
  std::memcpy(b.data(), kFileMagic.data(), kFileMagic.size());
  put_u16(b.data() + 8, kFormatVersion);
  put_u16(b.data() + 10, static_cast<std::uint16_t>(kFileHeaderSize));
  put_u32(b.data() + 12, h.file_index);
  put_u64(b.data() + 16, h.session_id);
  put_u64(b.data() + 24, h.created_unix_ns);
  put_u64(b.data() + 32, h.created_mono_ns);
  put_u32(b.data() + 40, h.chunk_target);
  put_u32(b.data() + 44, static_cast<std::uint32_t>(h.fsync));
  put_u32(b.data() + 60, crc32(b.data(), 60));
  return b;
}

std::optional<FileHeader> decode_file_header(const std::uint8_t* p, std::size_t n) {
  if (n < kFileHeaderSize) return std::nullopt;
  if (std::memcmp(p, kFileMagic.data(), kFileMagic.size()) != 0) return std::nullopt;
  if (get_u16(p + 8) != kFormatVersion || get_u16(p + 10) != kFileHeaderSize) return std::nullopt;
  if (get_u32(p + 60) != crc32(p, 60)) return std::nullopt;
  FileHeader h;
  h.file_index = get_u32(p + 12);
  h.session_id = get_u64(p + 16);
  h.created_unix_ns = get_u64(p + 24);
  h.created_mono_ns = get_u64(p + 32);
  h.chunk_target = get_u32(p + 40);
  const std::uint32_t f = get_u32(p + 44);
  h.fsync = f <= 3 ? static_cast<FsyncPolicy>(f) : FsyncPolicy::None;
  return h;
}

// ------------------------------------------------------------ ChunkBuilder

void ChunkBuilder::clear() {
  records_.clear();
  topics_.clear();
  count_ = 0;
  t_first_ = t_last_ = 0;
}

void ChunkBuilder::add(const TopicDef& topic, std::uint64_t t_recv_ns, std::uint64_t t_pub_ns,
                       std::uint64_t seq, const std::uint8_t* data, std::uint32_t len) {
  const auto off = static_cast<std::uint32_t>(records_.size());
  records_.resize(records_.size() + kRecordHeaderSize + len);
  std::uint8_t* p = records_.data() + off;
  put_u16(p + 0, topic.id);
  put_u16(p + 2, 0);
  put_u32(p + 4, len);
  put_u64(p + 8, t_recv_ns);
  put_u64(p + 16, t_pub_ns);
  put_u64(p + 24, seq);
  if (len != 0) std::memcpy(p + kRecordHeaderSize, data, len);
  if (count_ == 0) t_first_ = t_recv_ns;
  t_first_ = std::min(t_first_, t_recv_ns);
  t_last_ = std::max(t_last_, t_recv_ns);
  ++count_;
  auto it =
      std::find_if(topics_.begin(), topics_.end(), [&](const TopicStat& s) { return s.def.id == topic.id; });
  if (it == topics_.end()) {
    TopicStat s;
    s.def = topic;
    s.first_offset = off;
    s.t_first = t_recv_ns;
    topics_.push_back(s);
    it = topics_.end() - 1;
  }
  ++it->count;
  it->t_last = std::max(it->t_last, t_recv_ns);
}

void ChunkBuilder::seal(std::uint32_t chunk_index, std::array<std::uint8_t, kChunkHeaderSize>& header,
                        std::vector<std::uint8_t>& index) const {
  index.clear();
  for (const TopicStat& s : topics_)
    put_index_entry(index, s.def, s.count, s.first_offset, s.t_first, s.t_last);
  std::uint32_t body_crc = crc32_update(0, records_.data(), records_.size());
  body_crc = crc32_update(body_crc, index.data(), index.size());
  std::uint8_t* h = header.data();
  put_u32(h + 0, kChunkMagic);
  put_u32(h + 4, chunk_index);
  put_u32(h + 8, static_cast<std::uint32_t>(records_.size()));
  put_u32(h + 12, static_cast<std::uint32_t>(index.size()));
  put_u32(h + 16, count_);
  put_u32(h + 20, static_cast<std::uint32_t>(topics_.size()));
  put_u64(h + 24, t_first_);
  put_u64(h + 32, t_last_);
  put_u32(h + 40, body_crc);
  put_u32(h + 44, crc32(h, 44));
}

// --------------------------------------------------------------- LogWriter

LogWriter::LogWriter(WriterConfig cfg, std::uint64_t session_id)
    : cfg_(std::move(cfg)), session_id_(session_id) {}

LogWriter::~LogWriter() {
  try {
    close();
  } catch (...) {  // NOLINT(bugprone-empty-catch): destructors must not throw
  }
}

void LogWriter::write_all(const void* p, std::size_t n) {
  const auto* b = static_cast<const std::uint8_t*>(p);
  while (n > 0) {
    const ssize_t w = ::write(fd_, b, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      throw_errno("write " + path_);
    }
    b += w;
    n -= static_cast<std::size_t>(w);
  }
}

void LogWriter::open_next() {
  char name[96];
  std::snprintf(name, sizeof name, "_%016llx_%06u.rtnlog", static_cast<unsigned long long>(session_id_),
                file_index_);
  if (file_index_ == 0) make_dirs(cfg_.dir);
  path_ = cfg_.dir + "/" + cfg_.prefix + name;
  fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd_ < 0) throw_errno("open " + path_);
  FileHeader h;
  h.file_index = file_index_;
  h.session_id = session_id_;
  h.created_unix_ns = realtime_ns();
  h.created_mono_ns = mono_ns();
  h.chunk_target = cfg_.chunk_target;
  h.fsync = cfg_.fsync;
  const auto hb = encode_file_header(h);
  write_all(hb.data(), hb.size());
  file_bytes_ = hb.size();
  file_opened_ns_ = h.created_mono_ns;
  last_fsync_ns_ = file_opened_ns_;
  chunks_.clear();
  topics_.clear();
  ++file_index_;
  ++stats_.files;
  stats_.bytes += hb.size();
  // Make the new directory entry durable too, or a power cut could lose the whole file.
  if (cfg_.fsync != FsyncPolicy::None) fsync_dir(cfg_.dir);
  files_.push_back(path_);
  if (cfg_.max_files != 0) {
    while (files_.size() > cfg_.max_files) {
      ::unlink(files_.front().c_str());
      files_.erase(files_.begin());
      ++stats_.files_deleted;
    }
  }
}

void LogWriter::do_fsync() {
  if (fd_ < 0 || !dirty_) return;
  const std::uint64_t t0 = mono_ns();
  if (::fdatasync(fd_) != 0) throw_errno("fdatasync " + path_);
  const std::uint64_t dt = mono_ns() - t0;
  ++stats_.fsyncs;
  stats_.fsync_ns_total += dt;
  stats_.fsync_ns_max = std::max(stats_.fsync_ns_max, dt);
  last_fsync_ns_ = t0 + dt;
  dirty_ = false;
}

void LogWriter::write_chunk(const ChunkBuilder& chunk) {
  if (chunk.empty()) return;
  const std::uint64_t now = mono_ns();
  const std::size_t chunk_size = kChunkHeaderSize + chunk.records_bytes() + 64 * chunk.topics().size();
  if (fd_ >= 0) {
    const bool by_size = cfg_.rotate_bytes != 0 && !chunks_.empty() &&
                         file_bytes_ + chunk_size + kTrailerSize > cfg_.rotate_bytes;
    const bool by_time = cfg_.rotate_ns != 0 && now - file_opened_ns_ >= cfg_.rotate_ns;
    if (by_size || by_time) close_current();
  }
  if (fd_ < 0) open_next();

  std::array<std::uint8_t, kChunkHeaderSize> header{};
  chunk.seal(static_cast<std::uint32_t>(chunks_.size()), header, index_buf_);
  // One writev per chunk: header | records | index.
  iovec iov[3] = {{header.data(), header.size()},
                  {const_cast<std::uint8_t*>(chunk.records().data()), chunk.records().size()},
                  {index_buf_.data(), index_buf_.size()}};
  const std::size_t total = header.size() + chunk.records().size() + index_buf_.size();
  std::size_t done = 0;
  const std::uint64_t t0 = mono_ns();
  while (done < total) {
    // Rebuild the iovec view after a partial write.
    iovec cur[3];
    int cnt = 0;
    std::size_t skip = done;
    for (const iovec& v : iov) {
      if (skip >= v.iov_len) {
        skip -= v.iov_len;
        continue;
      }
      cur[cnt++] = iovec{static_cast<std::uint8_t*>(v.iov_base) + skip, v.iov_len - skip};
      skip = 0;
    }
    const ssize_t w = ::writev(fd_, cur, cnt);
    if (w < 0) {
      if (errno == EINTR) continue;
      throw_errno("writev " + path_);
    }
    done += static_cast<std::size_t>(w);
  }
  stats_.write_ns_max = std::max(stats_.write_ns_max, mono_ns() - t0);
  chunks_.push_back(ChunkEntry{file_bytes_, static_cast<std::uint32_t>(total), chunk.count(), chunk.t_first(),
                               chunk.t_last()});
  for (const auto& s : chunk.topics()) {
    TopicTotal& t = topics_[s.def.id];
    if (t.count == 0) {
      t.def = s.def;
      t.t_first = s.t_first;
    }
    t.count += s.count;
    t.t_first = std::min(t.t_first, s.t_first);
    t.t_last = std::max(t.t_last, s.t_last);
  }
  file_bytes_ += total;
  dirty_ = true;
  ++stats_.chunks;
  stats_.records += chunk.count();
  stats_.bytes += total;
  if (cfg_.fsync == FsyncPolicy::EveryChunk) do_fsync();
  if (cfg_.fsync == FsyncPolicy::Interval) maybe_fsync(mono_ns());
}

void LogWriter::maybe_fsync(std::uint64_t now_ns) {
  if (cfg_.fsync != FsyncPolicy::Interval || fd_ < 0 || !dirty_) return;
  if (now_ns - last_fsync_ns_ >= cfg_.fsync_interval_ns) do_fsync();
}

void LogWriter::close_current() {
  if (fd_ < 0) return;
  // Footer: chunk table + topic totals, then a fixed trailer pointing at it.
  std::vector<std::uint8_t> f(kFooterFixed + chunks_.size() * kFooterChunkEntry);
  std::uint64_t records = 0, t_first = UINT64_MAX, t_last = 0;
  for (std::size_t i = 0; i < chunks_.size(); ++i) {
    const ChunkEntry& c = chunks_[i];
    std::uint8_t* p = f.data() + kFooterFixed + i * kFooterChunkEntry;
    put_u64(p + 0, c.offset);
    put_u32(p + 8, c.size);
    put_u32(p + 12, c.records);
    put_u64(p + 16, c.t_first);
    put_u64(p + 24, c.t_last);
    records += c.records;
    t_first = std::min(t_first, c.t_first);
    t_last = std::max(t_last, c.t_last);
  }
  if (chunks_.empty()) t_first = 0;
  for (const auto& kv : topics_) {
    const TopicTotal& t = kv.second;
    const std::size_t at = f.size();
    const auto name_len = static_cast<std::uint16_t>(std::min<std::size_t>(t.def.name.size(), 0xFFFF));
    f.resize(at + kFooterTopicEntry + name_len);
    std::uint8_t* p = f.data() + at;
    put_u16(p + 0, t.def.id);
    put_u8(p + 2, static_cast<std::uint8_t>(t.def.kind));
    put_u8(p + 3, 0);
    put_u16(p + 4, name_len);
    put_u16(p + 6, 0);
    put_u64(p + 8, t.count);
    put_u64(p + 16, t.t_first);
    put_u64(p + 24, t.t_last);
    std::memcpy(p + kFooterTopicEntry, t.def.name.data(), name_len);
  }
  put_u32(f.data() + 0, kFooterMagic);
  put_u32(f.data() + 4, static_cast<std::uint32_t>(chunks_.size()));
  put_u32(f.data() + 8, static_cast<std::uint32_t>(topics_.size()));
  put_u32(f.data() + 12, 0);
  put_u64(f.data() + 16, records);
  put_u64(f.data() + 24, t_first);
  put_u64(f.data() + 32, t_last);
  std::array<std::uint8_t, kTrailerSize> tr{};
  put_u64(tr.data() + 0, file_bytes_);
  put_u32(tr.data() + 8, static_cast<std::uint32_t>(f.size()));
  put_u32(tr.data() + 12, crc32(f.data(), f.size()));
  std::memcpy(tr.data() + 24, kTrailerMagic.data(), kTrailerMagic.size());
  f.insert(f.end(), tr.begin(), tr.end());
  write_all(f.data(), f.size());
  stats_.bytes += f.size();
  dirty_ = true;
  if (cfg_.fsync != FsyncPolicy::None) do_fsync();
  ::close(fd_);
  fd_ = -1;
  dirty_ = false;
}

void LogWriter::close() {
  close_current();
}

// --------------------------------------------------------------- LogReader

LogReader::LogReader(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) throw_errno("open " + path);
  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    const int e = errno;
    ::close(fd);
    errno = e;
    throw_errno("fstat " + path);
  }
  size_ = static_cast<std::size_t>(st.st_size);
  if (size_ > 0) {
    void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) {
      const int e = errno;
      ::close(fd);
      errno = e;
      throw_errno("mmap " + path);
    }
    data_ = static_cast<const std::uint8_t*>(p);
  }
  ::close(fd);
}

LogReader::~LogReader() {
  if (data_ != nullptr) ::munmap(const_cast<std::uint8_t*>(data_), size_);
}

std::optional<FileHeader> LogReader::header() const {
  return decode_file_header(data_, size_);
}

std::optional<FooterIndex> LogReader::footer() const {
  if (size_ < kFileHeaderSize + kTrailerSize) return std::nullopt;
  const std::uint8_t* tr = data_ + size_ - kTrailerSize;
  if (std::memcmp(tr + 24, kTrailerMagic.data(), kTrailerMagic.size()) != 0) return std::nullopt;
  const std::uint64_t off = get_u64(tr);
  const std::uint32_t len = get_u32(tr + 8);
  // Compare without adding untrusted values: off + len could wrap around 2^64.
  const std::size_t body = size_ - kTrailerSize;
  if (off < kFileHeaderSize || off > body || len < kFooterFixed || len != body - off) return std::nullopt;
  const std::uint8_t* f = data_ + off;
  if (get_u32(tr + 12) != crc32(f, len) || get_u32(f) != kFooterMagic) return std::nullopt;
  FooterIndex idx;
  const std::uint32_t nchunks = get_u32(f + 4);
  const std::uint32_t ntopics = get_u32(f + 8);
  idx.records = get_u64(f + 16);
  idx.t_first = get_u64(f + 24);
  idx.t_last = get_u64(f + 32);
  std::size_t at = kFooterFixed;
  if (static_cast<std::uint64_t>(nchunks) * kFooterChunkEntry > len - at) return std::nullopt;
  for (std::uint32_t i = 0; i < nchunks; ++i, at += kFooterChunkEntry) {
    FooterIndex::Chunk c;
    c.offset = get_u64(f + at);
    c.size = get_u32(f + at + 8);
    c.records = get_u32(f + at + 12);
    c.t_first = get_u64(f + at + 16);
    c.t_last = get_u64(f + at + 24);
    idx.chunks.push_back(c);
  }
  for (std::uint32_t i = 0; i < ntopics; ++i) {
    if (len - at < kFooterTopicEntry) return std::nullopt;
    FooterIndex::Topic t;
    t.def.id = get_u16(f + at);
    t.def.kind = to_kind(get_u8(f + at + 2));
    const std::uint16_t nl = get_u16(f + at + 4);
    t.count = get_u64(f + at + 8);
    t.t_first = get_u64(f + at + 16);
    t.t_last = get_u64(f + at + 24);
    at += kFooterTopicEntry;
    if (len - at < nl) return std::nullopt;
    t.def.name.assign(reinterpret_cast<const char*>(f + at), nl);
    at += nl;
    idx.topics.push_back(t);
  }
  return idx;
}

namespace {

bool chunk_header_ok(const std::uint8_t* p, std::size_t avail) {
  return avail >= kChunkHeaderSize && get_u32(p) == kChunkMagic && get_u32(p + 44) == crc32(p, 44);
}

}  // namespace

ScanReport LogReader::scan(const RecordFn& fn) const {
  ScanReport r;
  r.file_size = size_;
  if (!header()) {
    r.error = size_ < kFileHeaderSize ? "file shorter than the header" : "bad file header";
    r.truncated = size_ < kFileHeaderSize;
    r.truncated_bytes = size_;
    return r;
  }
  r.header_ok = true;
  const std::optional<FooterIndex> foot = footer();
  r.footer_ok = foot.has_value();
  const std::size_t end =
      r.footer_ok ? size_ - kTrailerSize - get_u32(data_ + size_ - kTrailerSize + 8) : size_;
  std::size_t pos = kFileHeaderSize;
  r.valid_bytes = pos;
  std::map<std::uint16_t, TopicDef> defs;
  std::uint64_t t_first = UINT64_MAX;
  while (pos < end) {
    const std::size_t avail = end - pos;
    const std::uint8_t* p = data_ + pos;
    if (avail >= 4 && get_u32(p) == kFooterMagic && !r.footer_ok) {
      // A footer whose write was cut short.
      r.truncated = true;
      r.truncated_bytes = avail;
      break;
    }
    if (!chunk_header_ok(p, avail)) {
      if (avail < kChunkHeaderSize) {  // incomplete header at the end
        r.truncated = true;
        r.truncated_bytes = avail;
        break;
      }
      // Corrupt header: look for the next chunk whose header verifies.
      std::size_t q = pos + 1;
      for (; q + kChunkHeaderSize <= end; ++q) {
        if (data_[q] == 'C' && chunk_header_ok(data_ + q, end - q)) break;
      }
      if (q + kChunkHeaderSize > end) {  // nothing valid after it: treat as a torn tail
        r.truncated = true;
        r.truncated_bytes = avail;
        break;
      }
      ++r.chunks_bad;
      r.skipped_bytes += q - pos;
      pos = q;
      continue;
    }
    const std::uint32_t rlen = get_u32(p + 8);
    const std::uint32_t ilen = get_u32(p + 12);
    const std::uint32_t count = get_u32(p + 16);
    const std::uint64_t total = kChunkHeaderSize + static_cast<std::uint64_t>(rlen) + ilen;
    if (total > avail) {  // header written, body incomplete: the torn last chunk
      r.truncated = true;
      r.truncated_bytes = avail;
      break;
    }
    const std::uint8_t* body = p + kChunkHeaderSize;
    std::uint32_t crc = crc32_update(0, body, rlen);
    crc = crc32_update(crc, body + rlen, ilen);
    if (crc != get_u32(p + 40)) {
      ++r.chunks_bad;
      r.skipped_bytes += total;
      pos += total;
      continue;
    }
    // Chunk index first: it names the topics used in this chunk.
    bool structure_ok = true;
    std::map<std::uint16_t, TopicDef> local;
    for (std::size_t at = 0; at < ilen;) {
      if (ilen - at < kIndexEntrySize) {
        structure_ok = false;
        break;
      }
      const std::uint8_t* e = body + rlen + at;
      TopicDef d;
      d.id = get_u16(e);
      d.kind = to_kind(get_u8(e + 2));
      const std::uint16_t nl = get_u16(e + 4);
      at += kIndexEntrySize;
      if (ilen - at < nl) {
        structure_ok = false;
        break;
      }
      d.name.assign(reinterpret_cast<const char*>(body + rlen + at), nl);
      at += nl;
      local[d.id] = d;
    }
    std::vector<Record> recs;
    recs.reserve(count);
    for (std::size_t at = 0; structure_ok && at < rlen;) {
      if (rlen - at < kRecordHeaderSize) {
        structure_ok = false;
        break;
      }
      const std::uint8_t* rp = body + at;
      Record rec;
      rec.topic_id = get_u16(rp);
      rec.len = get_u32(rp + 4);
      rec.t_recv_ns = get_u64(rp + 8);
      rec.t_pub_ns = get_u64(rp + 16);
      rec.seq = get_u64(rp + 24);
      at += kRecordHeaderSize;
      if (rec.len > rlen - at || local.count(rec.topic_id) == 0) {
        structure_ok = false;
        break;
      }
      rec.data = body + at;
      at += rec.len;
      recs.push_back(rec);
    }
    if (!structure_ok || recs.size() != count) {
      ++r.chunks_bad;
      r.skipped_bytes += total;
      pos += total;
      continue;
    }
    ++r.chunks_ok;
    for (const auto& kv : local) defs[kv.first] = kv.second;
    for (const Record& rec : recs) {
      const TopicDef& d = local[rec.topic_id];
      TopicSummary& ts = r.topics[rec.topic_id];
      if (ts.count == 0) {
        ts.def = d;
        ts.t_first = rec.t_recv_ns;
      }
      ++ts.count;
      ts.bytes += rec.len;
      ts.t_first = std::min(ts.t_first, rec.t_recv_ns);
      ts.t_last = std::max(ts.t_last, rec.t_recv_ns);
      t_first = std::min(t_first, rec.t_recv_ns);
      r.t_last = std::max(r.t_last, rec.t_recv_ns);
      ++r.records;
      if (fn) fn(d, rec);
    }
    pos += total;
    r.valid_bytes = pos;
  }
  r.t_first = r.records == 0 ? 0 : t_first;
  if (r.footer_ok) {
    std::uint64_t frecs = foot->records;
    r.footer_matches = foot->chunks.size() == r.chunks_ok && frecs == r.records && r.chunks_bad == 0;
  }
  return r;
}

std::vector<std::string> list_log_files(const std::string& dir, const std::string& prefix) {
  std::vector<std::string> out;
  DIR* d = ::opendir(dir.c_str());
  if (d == nullptr) return out;
  while (const dirent* e = ::readdir(d)) {  // NOLINT(concurrency-mt-unsafe): private DIR stream
    const std::string n = e->d_name;
    const std::string ext = ".rtnlog";
    if (n.size() > ext.size() && n.compare(n.size() - ext.size(), ext.size(), ext) == 0 &&
        n.rfind(prefix, 0) == 0) {
      std::string path = dir;
      path += "/";
      path += n;
      out.push_back(std::move(path));
    }
  }
  ::closedir(d);
  std::sort(out.begin(), out.end());
  return out;
}

}  // namespace rtn::logf
