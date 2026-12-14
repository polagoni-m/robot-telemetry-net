// rtnlog format: round trip, footer, truncation at every byte, corruption,
// rotation, and the threaded Recorder.
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "rtn/byte_order.hpp"
#include "rtn/logfile.hpp"
#include "rtn/pattern.hpp"
#include "rtn/recorder.hpp"
#include "rtn/stats.hpp"

using namespace rtn;
using namespace rtn::logf;

namespace {

class TempDir {
 public:
  TempDir() {
    static std::atomic<int> n{0};
    const char* base = std::getenv("TMPDIR");  // NOLINT(concurrency-mt-unsafe)
    path_ = std::string(base != nullptr ? base : "/tmp") + "/rtnlog_test_" + std::to_string(::getpid()) +
            "_" + std::to_string(n++);
    ::mkdir(path_.c_str(), 0755);
  }
  ~TempDir() {
    for (const auto& f : list_log_files(path_)) ::unlink(f.c_str());
    ::unlink((path_ + "/cut.rtnlog").c_str());
    ::rmdir(path_.c_str());
  }
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

std::vector<std::uint8_t> read_file(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

void write_file(const std::string& p, const std::uint8_t* d, std::size_t n) {
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  f.write(reinterpret_cast<const char*>(d), static_cast<std::streamsize>(n));
}

const TopicDef kImu{1, SourceKind::Shm, "shm:imu"};
const TopicDef kTel{2, SourceKind::Udp, "udp:47500"};

/// Writes `chunks` chunks of `per_chunk` records alternating between two topics.
std::string write_sample(const std::string& dir, int chunks, int per_chunk, std::size_t payload = 40,
                         std::vector<std::uint64_t>* chunk_ends = nullptr) {
  WriterConfig wc;
  wc.dir = dir;
  wc.prefix = "t";
  wc.fsync = FsyncPolicy::None;
  LogWriter w(wc, 0xABCDEF);
  ChunkBuilder cb;
  std::uint64_t seq = 0;
  std::vector<std::uint8_t> buf(payload);
  for (int c = 0; c < chunks; ++c) {
    cb.clear();
    for (int r = 0; r < per_chunk; ++r, ++seq) {
      fill_pattern(buf.data(), buf.size(), seq);
      cb.add(seq % 2 ? kTel : kImu, 1000 + seq, 500 + seq, seq, buf.data(),
             static_cast<std::uint32_t>(buf.size()));
    }
    w.write_chunk(cb);
    if (chunk_ends) chunk_ends->push_back(w.stats().bytes);
  }
  w.close();
  return w.files().at(0);
}

}  // namespace

TEST(LogFormat, FileHeaderRoundTripAndCrc) {
  FileHeader h;
  h.file_index = 7;
  h.session_id = 0x1122334455667788ULL;
  h.created_unix_ns = 1'700'000'000'000'000'000ULL;
  h.created_mono_ns = 42;
  h.chunk_target = 65536;
  h.fsync = FsyncPolicy::Interval;
  auto b = encode_file_header(h);
  auto d = decode_file_header(b.data(), b.size());
  ASSERT_TRUE(d);
  EXPECT_EQ(d->file_index, 7U);
  EXPECT_EQ(d->session_id, h.session_id);
  EXPECT_EQ(d->created_unix_ns, h.created_unix_ns);
  EXPECT_EQ(d->fsync, FsyncPolicy::Interval);
  for (std::size_t i = 0; i < b.size(); ++i) {
    auto c = b;
    c[i] ^= 0x10;
    EXPECT_FALSE(decode_file_header(c.data(), c.size())) << "flip at byte " << i;
  }
  EXPECT_FALSE(decode_file_header(b.data(), b.size() - 1));
}

TEST(LogFormat, RoundTripWithFooter) {
  TempDir d;
  const std::string f = write_sample(d.path(), 5, 20);
  LogReader r(f);
  ASSERT_TRUE(r.header());
  EXPECT_EQ(r.header()->session_id, 0xABCDEFU);
  const auto foot = r.footer();
  ASSERT_TRUE(foot);
  EXPECT_EQ(foot->chunks.size(), 5U);
  EXPECT_EQ(foot->records, 100U);
  ASSERT_EQ(foot->topics.size(), 2U);
  std::uint64_t expect = 0;
  const ScanReport s = r.scan([&](const TopicDef& t, const Record& rec) {
    EXPECT_EQ(rec.seq, expect);
    EXPECT_EQ(t.name, expect % 2 ? "udp:47500" : "shm:imu");
    EXPECT_EQ(rec.t_recv_ns, 1000 + expect);
    EXPECT_EQ(rec.t_pub_ns, 500 + expect);
    EXPECT_TRUE(check_pattern(rec.data, rec.len, rec.seq));
    ++expect;
  });
  EXPECT_EQ(expect, 100U);
  EXPECT_TRUE(s.header_ok);
  EXPECT_TRUE(s.footer_ok);
  EXPECT_TRUE(s.footer_matches);
  EXPECT_FALSE(s.truncated);
  EXPECT_EQ(s.chunks_ok, 5U);
  EXPECT_EQ(s.chunks_bad, 0U);
  EXPECT_EQ(s.topics.at(1).count, 50U);
  EXPECT_EQ(s.t_first, 1000U);
  EXPECT_EQ(s.t_last, 1099U);
}

TEST(LogFormat, TruncationAtEveryByteRecoversCompleteChunks) {
  TempDir d;
  std::vector<std::uint64_t> ends;  // file size after each chunk
  const std::string f = write_sample(d.path(), 4, 3, 24, &ends);
  const auto full = read_file(f);
  const std::string cut = d.path() + "/cut.rtnlog";
  for (std::size_t len = 0; len <= full.size(); ++len) {
    write_file(cut, full.data(), len);
    LogReader r(cut);
    const ScanReport s = r.scan();
    if (len < kFileHeaderSize) {
      EXPECT_FALSE(s.header_ok) << len;
      continue;
    }
    // Complete chunks fully inside the prefix are recovered, nothing else.
    std::uint32_t complete = 0;
    for (std::uint64_t e : ends) complete += (e <= len) ? 1 : 0;
    EXPECT_EQ(s.chunks_ok, complete) << len;
    EXPECT_EQ(s.records, complete * 3ULL) << len;
    EXPECT_EQ(s.chunks_bad, 0U) << len;
    const bool at_boundary = len == kFileHeaderSize || std::find(ends.begin(), ends.end(), len) != ends.end();
    if (len == full.size()) {
      EXPECT_TRUE(s.footer_ok);
      EXPECT_FALSE(s.truncated);
    } else {
      EXPECT_FALSE(s.footer_ok) << len;
      EXPECT_EQ(s.truncated, !at_boundary) << len;
      if (s.truncated) {
        EXPECT_EQ(s.valid_bytes + s.truncated_bytes, len) << len;
      }
    }
  }
}

TEST(LogFormat, CorruptBodyIsSkippedOthersRecovered) {
  TempDir d;
  std::vector<std::uint64_t> ends;
  const std::string f = write_sample(d.path(), 3, 10, 40, &ends);
  auto bytes = read_file(f);
  bytes[ends[0] + kChunkHeaderSize + 5] ^= 0xFF;  // inside chunk 2's records
  write_file(f, bytes.data(), bytes.size());
  LogReader r(f);
  std::vector<std::uint64_t> seqs;
  const ScanReport s = r.scan([&](const TopicDef&, const Record& rec) { seqs.push_back(rec.seq); });
  EXPECT_EQ(s.chunks_ok, 2U);
  EXPECT_EQ(s.chunks_bad, 1U);
  ASSERT_EQ(seqs.size(), 20U);
  EXPECT_EQ(seqs[9], 9U);
  EXPECT_EQ(seqs[10], 20U);  // chunk 2 (seq 10..19) dropped, chunk 3 intact
  EXPECT_FALSE(s.footer_matches);
}

TEST(LogFormat, CorruptChunkHeaderResynchronises) {
  TempDir d;
  std::vector<std::uint64_t> ends;
  const std::string f = write_sample(d.path(), 3, 10, 40, &ends);
  auto bytes = read_file(f);
  bytes[ends[0] + 9] ^= 0x01;  // chunk 2's records_len: header CRC fails
  write_file(f, bytes.data(), bytes.size());
  LogReader r(f);
  const ScanReport s = r.scan();
  EXPECT_EQ(s.chunks_ok, 2U);
  EXPECT_EQ(s.chunks_bad, 1U);
  EXPECT_EQ(s.records, 20U);
  EXPECT_EQ(s.skipped_bytes, ends[1] - ends[0]);
}

TEST(LogFormat, GarbageAfterLastChunkIsReportedAsTruncation) {
  TempDir d;
  std::vector<std::uint64_t> ends;
  const std::string f = write_sample(d.path(), 2, 5, 40, &ends);
  auto bytes = read_file(f);
  bytes.resize(ends.back());
  for (int i = 0; i < 100; ++i) bytes.push_back(static_cast<std::uint8_t>(i * 37));
  write_file(f, bytes.data(), bytes.size());
  LogReader r(f);
  const ScanReport s = r.scan();
  EXPECT_EQ(s.chunks_ok, 2U);
  EXPECT_TRUE(s.truncated);
  EXPECT_EQ(s.truncated_bytes, 100U);

  // A trailer whose footer offset + length wraps around 2^64 to the file
  // size must be rejected, not used to read outside the file.
  bytes.resize(ends.back());
  std::uint8_t tr[kTrailerSize] = {};
  const std::uint64_t flen = 0x10000000;  // larger than the file
  const std::uint64_t size = bytes.size() + kTrailerSize;
  put_u64(tr, size - flen - kTrailerSize);  // off + flen + 32 == size (mod 2^64)
  put_u32(tr + 8, static_cast<std::uint32_t>(flen));
  std::memcpy(tr + 24, "RTNLEND1", 8);
  bytes.insert(bytes.end(), tr, tr + kTrailerSize);
  write_file(f, bytes.data(), bytes.size());
  LogReader r2(f);
  EXPECT_FALSE(r2.footer().has_value());
  const ScanReport s2 = r2.scan();
  EXPECT_FALSE(s2.footer_ok);
  EXPECT_EQ(s2.chunks_ok, 2U);
  EXPECT_TRUE(s2.truncated);
}

TEST(LogWriter, RotatesBySizeAndKeepsEveryFileValid) {
  TempDir d;
  WriterConfig wc;
  wc.dir = d.path();
  wc.prefix = "rot";
  wc.rotate_bytes = 4096;
  wc.fsync = FsyncPolicy::OnClose;
  LogWriter w(wc, 1);
  ChunkBuilder cb;
  std::vector<std::uint8_t> buf(100);
  std::uint64_t seq = 0;
  for (int c = 0; c < 20; ++c) {
    cb.clear();
    for (int r = 0; r < 10; ++r, ++seq) cb.add(kImu, seq, 0, seq, buf.data(), 100);
    w.write_chunk(cb);
  }
  w.close();
  ASSERT_GE(w.files().size(), 5U);
  std::uint64_t total = 0, expect = 0;
  std::uint32_t idx = 0;
  for (const auto& f : w.files()) {
    LogReader r(f);
    ASSERT_TRUE(r.header());
    EXPECT_EQ(r.header()->file_index, idx++);
    struct stat st {};
    ::stat(f.c_str(), &st);
    EXPECT_LE(static_cast<std::uint64_t>(st.st_size), 4096U + 1200U);  // at most one chunk over
    const ScanReport s = r.scan([&](const TopicDef&, const Record& rec) { EXPECT_EQ(rec.seq, expect++); });
    EXPECT_TRUE(s.footer_ok);
    EXPECT_TRUE(s.footer_matches);
    total += s.records;
  }
  EXPECT_EQ(total, 200U);
  EXPECT_GE(w.stats().fsyncs, w.files().size());
}

TEST(LogWriter, RotatesByTimeAndLimitsFileCount) {
  TempDir d;
  WriterConfig wc;
  wc.dir = d.path();
  wc.prefix = "time";
  wc.rotate_bytes = 0;
  wc.rotate_ns = 5'000'000;  // 5 ms
  wc.max_files = 2;
  wc.fsync = FsyncPolicy::None;
  LogWriter w(wc, 2);
  ChunkBuilder cb;
  std::uint8_t b[8] = {};
  for (int c = 0; c < 4; ++c) {
    cb.clear();
    cb.add(kImu, static_cast<std::uint64_t>(c), 0, static_cast<std::uint64_t>(c), b, 8);
    w.write_chunk(cb);
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
  }
  w.close();
  EXPECT_EQ(w.stats().files, 4U);
  EXPECT_EQ(w.stats().files_deleted, 2U);
  EXPECT_EQ(list_log_files(d.path(), "time").size(), 2U);
}

TEST(LogWriter, FsyncEveryChunk) {
  TempDir d;
  WriterConfig wc;
  wc.dir = d.path();
  wc.fsync = FsyncPolicy::EveryChunk;
  LogWriter w(wc, 3);
  ChunkBuilder cb;
  std::uint8_t b[8] = {};
  for (int c = 0; c < 3; ++c) {
    cb.clear();
    cb.add(kImu, 1, 0, 0, b, 8);
    w.write_chunk(cb);
  }
  EXPECT_EQ(w.stats().fsyncs, 3U);
  w.close();
  EXPECT_EQ(w.stats().fsyncs, 4U);  // + footer
}

TEST(LogWriter, CreatesMissingDirectories) {
  TempDir d;
  const std::string sub = d.path() + "/a/b";
  {
    WriterConfig wc;
    wc.dir = sub;
    wc.fsync = FsyncPolicy::None;
    LogWriter w(wc, 4);
    ChunkBuilder cb;
    std::uint8_t b[8] = {};
    cb.add(kImu, 1, 0, 0, b, 8);
    w.write_chunk(cb);
    w.close();
  }
  const auto files = list_log_files(sub);
  ASSERT_EQ(files.size(), 1U);
  LogReader r(files[0]);
  EXPECT_EQ(r.scan().records, 1U);
  ::unlink(files[0].c_str());
  ::rmdir(sub.c_str());
  ::rmdir((d.path() + "/a").c_str());
}

TEST(Recorder, ThreadsRecordEverythingInOrderPerTopic) {
  TempDir d;
  RecorderConfig rc;
  rc.writer.dir = d.path();
  rc.writer.prefix = "rec";
  rc.writer.rotate_bytes = 64 * 1024;
  rc.writer.fsync = FsyncPolicy::None;
  rc.chunk_bytes = 4096;
  rc.chunk_max_age_ns = 2'000'000;
  rc.max_pending_chunks = 1024;
  Recorder rec(rc);
  constexpr int kThreads = 4;
  constexpr std::uint64_t kPer = 5000;
  std::vector<std::uint16_t> ids;
  for (int t = 0; t < kThreads; ++t)
    ids.push_back(rec.add_topic("topic" + std::to_string(t), SourceKind::Other));
  EXPECT_EQ(rec.add_topic("topic0", SourceKind::Other), ids[0]);
  rec.start();
  std::vector<std::thread> th;
  for (int t = 0; t < kThreads; ++t) {
    th.emplace_back([&, t] {
      std::vector<std::uint8_t> buf(64);
      for (std::uint64_t s = 0; s < kPer; ++s) {
        fill_pattern(buf.data(), buf.size(), s);
        rec.record(ids[static_cast<std::size_t>(t)], mono_ns(), 0, s, buf.data(), 64);
      }
    });
  }
  for (auto& x : th) x.join();
  rec.stop();
  const RecorderStats st = rec.stats();
  EXPECT_FALSE(st.failed);
  EXPECT_EQ(st.dropped, 0U);
  EXPECT_EQ(st.records, kThreads * kPer);
  std::vector<std::uint64_t> next(kThreads + 1, 0);
  std::uint64_t total = 0;
  for (const auto& f : rec.files()) {
    LogReader r(f);
    const ScanReport s = r.scan([&](const TopicDef& t, const Record& recd) {
      EXPECT_EQ(recd.seq, next[t.id]) << t.name;
      next[t.id] = recd.seq + 1;
      EXPECT_TRUE(check_pattern(recd.data, recd.len, recd.seq));
    });
    EXPECT_TRUE(s.footer_ok);
    total += s.records;
  }
  EXPECT_EQ(total, kThreads * kPer);
  EXPECT_GE(rec.files().size(), 2U);
}

TEST(Recorder, AgeSealsSmallChunks) {
  TempDir d;
  RecorderConfig rc;
  rc.writer.dir = d.path();
  rc.writer.fsync = FsyncPolicy::None;
  rc.chunk_bytes = 1 << 20;
  rc.chunk_max_age_ns = 5'000'000;
  Recorder rec(rc);
  const auto id = rec.add_topic("slow", SourceKind::Other);
  rec.start();
  std::uint8_t b[16] = {};
  rec.record(id, mono_ns(), 0, 0, b, 16);
  // Without stop(), the aged chunk must reach the file within a few ticks.
  bool written = false;
  for (int i = 0; i < 200 && !written; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    written = rec.stats().writer.chunks >= 1;
  }
  EXPECT_TRUE(written);
  rec.stop();
}

TEST(Recorder, BackpressureWaitsInsteadOfDropping) {
  for (const bool bp : {false, true}) {
    TempDir d;
    RecorderConfig rc;
    rc.writer.dir = d.path();
    rc.writer.fsync = FsyncPolicy::EveryChunk;  // a slow writer
    rc.chunk_bytes = 1024;
    rc.max_pending_chunks = 1;
    rc.backpressure = bp;
    Recorder rec(rc);
    const auto id = rec.add_topic("fast", SourceKind::Other);
    rec.start();
    std::vector<std::uint8_t> buf(200);
    for (std::uint64_t s = 0; s < 3000; ++s) rec.record(id, mono_ns(), 0, s, buf.data(), 200);
    rec.stop();
    const RecorderStats st = rec.stats();
    EXPECT_EQ(st.records + st.dropped, 3000U);
    if (bp) {
      EXPECT_EQ(st.dropped, 0U);
      EXPECT_EQ(st.writer.records, 3000U);
    }
  }
}
