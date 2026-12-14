// Recorder crash safety: a forked recorder process records a shared-memory
// topic and gets SIGKILL mid-write. The reader must recover every complete
// chunk (exact sequence prefix, intact payloads) and lose at most what was
// still in memory. Also: UDP telemetry capture end to end.
// RTN_CRASH_ITERS overrides the number of kills.
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "rtn/logfile.hpp"
#include "rtn/pattern.hpp"
#include "rtn/recorder.hpp"
#include "rtn/shm.hpp"
#include "rtn/socket.hpp"
#include "rtn/stats.hpp"
#include "rtn/telemetry.hpp"

using namespace rtn;

namespace {

std::string make_dir(const char* what, int i) {
  const char* base = std::getenv("TMPDIR");  // NOLINT(concurrency-mt-unsafe)
  std::string d = std::string(base != nullptr ? base : "/tmp") + "/rtn_" + what + "_" +
                  std::to_string(::getpid()) + "_" + std::to_string(i);
  ::mkdir(d.c_str(), 0755);
  return d;
}

void remove_dir(const std::string& d) {
  for (const auto& f : logf::list_log_files(d)) ::unlink(f.c_str());
  ::rmdir(d.c_str());
}

bool has_subscriber(const std::string& t) {
  for (const auto& ti : shm::list_topics()) {
    if (ti.topic == t && ti.subscribers > 0) return true;
  }
  return false;
}

[[noreturn]] void run_recorder_child(const std::string& dir, const std::string& topic) {
  try {
    logf::RecorderConfig rc;
    rc.writer.dir = dir;
    rc.writer.prefix = "crash";
    rc.writer.rotate_bytes = 512 * 1024;  // several files per run
    rc.writer.fsync = logf::FsyncPolicy::None;
    rc.chunk_bytes = 16 * 1024;
    rc.chunk_max_age_ns = 20'000'000;
    logf::Recorder rec(rc);
    logf::ShmCapture cap(rec, topic, shm::WaitConfig{shm::WaitMode::Hybrid, 10'000}, 5000);
    rec.start();
    cap.start();
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));  // until SIGKILL
  } catch (...) {
    ::_exit(2);
  }
}

}  // namespace

TEST(RecorderCrash, Kill9RecoversEveryCompleteChunk) {
  const char* e = std::getenv("RTN_CRASH_ITERS");  // NOLINT(concurrency-mt-unsafe)
  const int iters = e != nullptr ? std::atoi(e) : 5;
  constexpr std::size_t kSize = 100;
  const std::uint64_t per_chunk =
      (16 * 1024 + kSize + logf::kRecordHeaderSize - 1) / (kSize + logf::kRecordHeaderSize);
  std::mt19937 rng(99);
  std::uniform_int_distribution<int> run_ms(50, 400);
  for (int it = 0; it < iters; ++it) {
    const std::string topic = "rc_" + std::to_string(::getpid()) + "_" + std::to_string(it);
    const std::string dir = make_dir("crash", it);
    shm::TopicConfig cfg;
    cfg.kind = shm::RingKind::Spsc;
    cfg.slot_count = 4096;
    cfg.slot_payload = kSize;
    shm::ShmPublisher pub(topic, cfg);
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) run_recorder_child(dir, topic);
    for (int i = 0; i < 2500 && !has_subscriber(topic); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ASSERT_TRUE(has_subscriber(topic));
    // About 20,000 msgs/s until the kill.
    std::vector<std::uint8_t> buf(kSize);
    const std::uint64_t end = mono_ns() + static_cast<std::uint64_t>(run_ms(rng)) * 1'000'000U;
    while (mono_ns() < end) {
      for (int k = 0; k < 20; ++k) {
        fill_pattern(buf.data(), buf.size(), pub.next_seq());
        pub.publish(buf, 0);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);
    ASSERT_TRUE(WIFSIGNALED(status));
    const std::uint64_t consumed = pub.next_seq() - pub.backlog();

    std::uint64_t recovered = 0, gaps = 0, bad = 0, expect = 0;
    std::uint32_t chunks_bad = 0;
    for (const auto& f : logf::list_log_files(dir)) {
      logf::LogReader r(f);
      const logf::ScanReport s = r.scan([&](const logf::TopicDef&, const logf::Record& rec) {
        if (rec.seq != expect) ++gaps;
        expect = rec.seq + 1;
        if (!check_pattern(rec.data, rec.len, rec.seq)) ++bad;
        ++recovered;
      });
      chunks_bad += s.chunks_bad;
      EXPECT_TRUE(s.header_ok) << f;
    }
    EXPECT_EQ(gaps, 0U) << "iteration " << it;
    EXPECT_EQ(bad, 0U) << "iteration " << it;
    EXPECT_EQ(chunks_bad, 0U) << "iteration " << it;
    EXPECT_LE(recovered, consumed);
    // Lost: the open chunk plus at most one chunk being written at the kill.
    EXPECT_LE(consumed - recovered, 2 * per_chunk + 1) << "iteration " << it;
    remove_dir(dir);
  }
}

TEST(RecorderCapture, UdpTelemetryEndToEnd) {
  const std::string dir = make_dir("udp", 0);
  logf::RecorderConfig rc;
  rc.writer.dir = dir;
  rc.writer.fsync = logf::FsyncPolicy::None;
  rc.chunk_bytes = 4096;
  rc.chunk_max_age_ns = 5'000'000;
  std::vector<std::string> files;
  {
    logf::Recorder rec(rc);
    logf::UdpCapture cap(rec, "127.0.0.1", 0);
    rec.start();
    cap.start();
    Fd tx(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    const sockaddr_in to = resolve_ipv4("127.0.0.1", cap.port());
    for (std::uint32_t i = 0; i < 500; ++i) {
      TelemetrySample s;
      s.seq = i;
      s.t_send_ns = mono_ns();
      s.x = static_cast<float>(i);
      const Packet p = encode_telemetry(s);
      ::sendto(tx.get(), p.data(), p.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
      if (i % 50 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for (int i = 0; i < 500 && cap.datagrams() < 500; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    cap.stop();
    rec.stop();
    files = rec.files();
    EXPECT_EQ(cap.datagrams(), 500U);
  }
  std::uint64_t n = 0;
  for (const auto& f : files) {
    logf::LogReader r(f);
    r.scan([&](const logf::TopicDef& t, const logf::Record& rec) {
      EXPECT_EQ(t.kind, logf::SourceKind::Udp);
      auto s = decode_telemetry(rec.data, rec.len);
      ASSERT_TRUE(s);
      EXPECT_EQ(rec.seq, s->seq);
      EXPECT_EQ(rec.t_pub_ns, s->t_send_ns);
      EXPECT_EQ(s->x, static_cast<float>(rec.seq));
      ++n;
    });
  }
  EXPECT_EQ(n, 500U);
  remove_dir(dir);
}
